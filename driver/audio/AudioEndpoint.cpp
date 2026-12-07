#include "AudioInternal.h"

using namespace OpenA2dpDriver::Audio;

void AudioNotifyLinkState(_In_ DEVICE_CONTEXT* ctx)
{
	if (ctx->SinkJack != nullptr)
	{
		AcxJackChangeStateNotification(ctx->SinkJack);
	}
}

void AudioRestartRenderStream(_In_ DEVICE_CONTEXT* ctx)
{
	if (ctx->SinkJack == nullptr || ctx->JackFlapTimer == nullptr || ctx->JackFlapWorkItem == nullptr)
	{
		return;
	}
	// A change inside a window that is already open extends it, so the plug-in that ends the
	// window follows the last change and Windows rebuilds the endpoint from that one.
	if (InterlockedExchange(&ctx->JackFlap, 1) != 0)
	{
		WdfTimerStart(ctx->JackFlapTimer, WDF_REL_TIMEOUT_IN_MS(AudioJackFlapMs));
		return;
	}
	// Presence is read from JackFlap, so this notification goes out as unplugged and the
	// one-shot timer plugs it back in once Windows has closed the stream.
	InterlockedIncrement(&ctx->JackFlaps);
	WdfTimerStart(ctx->JackFlapTimer, WDF_REL_TIMEOUT_IN_MS(AudioJackFlapMs));
	OA2DP_INFO(ctx, "Audio", "jack unplugged for %u ms so Windows rebuilds the endpoint", AudioJackFlapMs);
	AcxJackChangeStateNotification(ctx->SinkJack);
}

namespace OpenA2dpDriver::Audio
{
// Timers run at DISPATCH_LEVEL, while reporting the jack and rebuilding the format list are
// passive-level operations, so the timer only hands over to the work item.
void OnJackFlapTimer(_In_ WDFTIMER timer)
{
	WdfWorkItemEnqueue(GetDeviceContext(WdfTimerGetParentObject(timer))->JackFlapWorkItem);
}

void OnJackFlapWorkItem(_In_ WDFWORKITEM workItem)
{
	DEVICE_CONTEXT* ctx = GetDeviceContext(WdfWorkItemGetParentObject(workItem));
	InterlockedExchange(&ctx->JackFlap, 0);
	if (ctx->SinkJack != nullptr)
	{
		AcxJackChangeStateNotification(ctx->SinkJack);
	}
	// Windows closed the stream it had at the old format, so the pin takes the new default
	// now and the stream is renegotiated even when no application reopens audio at once
	// (AudioApplyEndpointFormats commits the pin and asks for the renegotiation).
	const ULONG listedBefore = ctx->FormatsListed;
	const ULONG firstBefore = ctx->FirstListedIndex;
	(void)AudioApplyEndpointFormats(ctx);
	// The format-change event went out before the unplug, and Windows ended that rebuild when
	// the endpoint went away. Plugging the jack back in only re-adds the endpoint, so the
	// engine keeps the paused stream it had and no stream runs at the new format - no START
	// follows and the A2DP stream stays suspended. Ask it to re-read the formats again now
	// that the endpoint is back; a list that moved here already did.
	if (ctx->StreamingPin != nullptr && ctx->FormatsListed == listedBefore &&
		ctx->FirstListedIndex == firstBefore)
	{
		const NTSTATUS notifyStatus = AcxPinNotifyDataFormatChange(ctx->StreamingPin);
		if (!NT_SUCCESS(notifyStatus))
		{
			OA2DP_WARN(ctx, "Audio", "the endpoint format change notification failed 0x%08X", notifyStatus);
		}
	}
}
} // namespace OpenA2dpDriver::Audio

NTSTATUS AudioInitialize(_In_ DEVICE_CONTEXT* ctx)
{
	KeInitializeSpinLock(&ctx->AudioLock);
	ctx->PinSampleRate = AudioSampleRate;
	ctx->PinChannels = AudioChannels;
	ctx->PinValidBits = 16;
	ctx->PinBytesPerFrame = static_cast<USHORT>(ctx->PinChannels * sizeof(INT16));
	// Until a stream starts and reads the stored preference: the default lead, so a status
	// report or a position query before then still describes the pacing that will be used.
	ctx->PacingLeadMs = Ioctl::kPrerollMs;
	// RenderFormats was filled once in DriverEntry; the table is shared by every endpoint and
	// must not be rewritten here, or two device adds could expose a half-built format.
	// The PCM ring lives in the service block and is initialized by ServiceInitialize.

	WDF_OBJECT_ATTRIBUTES attrs;
	WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
	attrs.ParentObject = ctx->Device;
	// One shot, armed for the end of the packet being played (ArmAudioTimerLocked). High
	// resolution, because a packet lasts a few milliseconds and a completion one clock tick late
	// starves an engine buffer that short.
	WDF_TIMER_CONFIG audioConfig;
	WDF_TIMER_CONFIG_INIT(&audioConfig, OnAudioTimer);
	audioConfig.UseHighResolutionTimer = WdfTrue;
	NTSTATUS status = WdfTimerCreate(&audioConfig, &attrs, &ctx->AudioTimer);
	if (!NT_SUCCESS(status))
	{
		return status;
	}
	// One-shot: ends the unplug window that makes Windows rebuild the endpoint after an
	// endpoint format change (AudioRestartRenderStream).
	WDF_TIMER_CONFIG flapConfig;
	WDF_TIMER_CONFIG_INIT(&flapConfig, OnJackFlapTimer);
	status = WdfTimerCreate(&flapConfig, &attrs, &ctx->JackFlapTimer);
	if (!NT_SUCCESS(status))
	{
		return status;
	}
	WDF_WORKITEM_CONFIG flapWorkConfig;
	WDF_WORKITEM_CONFIG_INIT(&flapWorkConfig, OnJackFlapWorkItem);
	status = WdfWorkItemCreate(&flapWorkConfig, &attrs, &ctx->JackFlapWorkItem);
	if (!NT_SUCCESS(status))
	{
		return status;
	}
	PACXCIRCUIT_INIT circuitInit = AcxCircuitInitAllocate(ctx->Device);
	if (circuitInit == nullptr)
	{
		return STATUS_INSUFFICIENT_RESOURCES;
	}
	// {5A1E3C2B-8F4D-4B6A-9C1E-0A2D0B5E7F31}
	static const GUID RenderComponentId = {0x5a1e3c2b, 0x8f4d, 0x4b6a, {0x9c, 0x1e, 0x0a, 0x2d, 0x0b, 0x5e, 0x7f, 0x31}};
	AcxCircuitInitSetComponentId(circuitInit, &RenderComponentId);
	AcxCircuitInitSetCircuitType(circuitInit, AcxCircuitTypeRender);

	ACXCIRCUIT circuit = nullptr;
	status = AcxCircuitInitAssignName(circuitInit, &RenderCircuitName);
	if (!NT_SUCCESS(status))
	{
		OA2DP_ERROR(ctx, "Audio", "AcxCircuitInitAssignName failed 0x%08X", status);
	}
	if (NT_SUCCESS(status))
	{
		status = AcxCircuitInitAssignAcxCreateStreamCallback(circuitInit, OnCreateStream);
		if (!NT_SUCCESS(status))
		{
			OA2DP_ERROR(ctx, "Audio", "AcxCircuitInitAssignAcxCreateStreamCallback failed 0x%08X", status);
		}
	}
	if (NT_SUCCESS(status))
	{
		// Clears circuitInit on success.
		WDF_OBJECT_ATTRIBUTES circuitAttrs;
		WDF_OBJECT_ATTRIBUTES_INIT(&circuitAttrs);
		circuitAttrs.ParentObject = ctx->Device;
		status = AcxCircuitCreate(ctx->Device, &circuitAttrs, &circuitInit, &circuit);
		if (!NT_SUCCESS(status))
		{
			OA2DP_ERROR(ctx, "Audio", "AcxCircuitCreate failed 0x%08X", status);
		}
	}
	if (circuitInit != nullptr)
	{
		AcxCircuitInitFree(circuitInit);
	}
	if (!NT_SUCCESS(status))
	{
		OA2DP_ERROR(ctx, "Audio", "circuit creation failed 0x%08X", status);
		return status;
	}

	ACX_PIN_CONFIG pinConfig;
	ACX_PIN_CONFIG_INIT_ID(&pinConfig, StreamingPinId);
	pinConfig.Type = AcxPinTypeSink;
	pinConfig.Communication = AcxPinCommunicationSink;
	pinConfig.Category = &KSCATEGORY_AUDIO;
	pinConfig.MaxStreams = 1;
	WDF_OBJECT_ATTRIBUTES pinAttrs;
	WDF_OBJECT_ATTRIBUTES_INIT(&pinAttrs);
	pinAttrs.ParentObject = circuit;
	ACXPIN pins[2];
	status = AcxPinCreate(circuit, &pinAttrs, &pinConfig, &pins[0]);
	if (!NT_SUCCESS(status))
	{
		OA2DP_ERROR(ctx, "Audio", "creating the streaming pin failed 0x%08X", status);
		return status;
	}
	// Discovery replaces the provisional list with the sink-supported formats.
	WDF_OBJECT_ATTRIBUTES formatAttrs;
	WDF_OBJECT_ATTRIBUTES_INIT(&formatAttrs);
	formatAttrs.ParentObject = ctx->Device;
	status = WdfWaitLockCreate(&formatAttrs, &ctx->FormatLock);
	if (!NT_SUCCESS(status))
	{
		OA2DP_ERROR(ctx, "Audio", "WdfWaitLockCreate failed 0x%08X", status);
		return status;
	}
	ctx->StreamingPin = pins[0];
	status = CreateRenderFormats(ctx, pins[0]);
	if (!NT_SUCCESS(status))
	{
		return status;
	}
	status = AudioApplyEndpointFormats(ctx);
	if (!NT_SUCCESS(status))
	{
		return status;
	}

	ACX_PIN_CONFIG_INIT_ID(&pinConfig, BridgePinId);
	pinConfig.Type = AcxPinTypeSource;
	pinConfig.Communication = AcxPinCommunicationNone;
	pinConfig.Category = EndpointCategory(ctx->RemoteClass);
	WDF_OBJECT_ATTRIBUTES bridgeAttrs;
	WDF_OBJECT_ATTRIBUTES_INIT(&bridgeAttrs);
	bridgeAttrs.ParentObject = circuit;
	status = AcxPinCreate(circuit, &bridgeAttrs, &pinConfig, &pins[1]);
	if (!NT_SUCCESS(status))
	{
		OA2DP_ERROR(ctx, "Audio", "creating the bridge pin failed 0x%08X", status);
		return status;
	}

	status = AcxCircuitAddPins(circuit, pins, ARRAYSIZE(pins));
	if (!NT_SUCCESS(status))
	{
		OA2DP_ERROR(ctx, "Audio", "AcxCircuitAddPins failed 0x%08X", status);
		return status;
	}

	status = AddSinkJack(ctx, pins[1]);
	if (!NT_SUCCESS(status))
	{
		return status;
	}

	status = AcxDeviceAddCircuit(ctx->Device, circuit);
	if (!NT_SUCCESS(status))
	{
		OA2DP_ERROR(ctx, "Audio", "AcxDeviceAddCircuit failed 0x%08X", status);
	}
	return status;
}
