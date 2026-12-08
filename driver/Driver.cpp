#include "Driver.h"
#include "OpenA2dpVersion.h"
#include "Service.h"
#include <devpkey.h>
#include <ntstrsafe.h>

extern "C" DRIVER_INITIALIZE DriverEntry;

namespace
{

EVT_WDF_DRIVER_DEVICE_ADD OnDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE OnPrepareHardware;
EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT OnSelfManagedIoStart;
EVT_WDF_DEVICE_SELF_MANAGED_IO_RESTART OnSelfManagedIoRestart;
EVT_WDF_DEVICE_SELF_MANAGED_IO_SUSPEND OnSelfManagedIoSuspend;
EVT_WDF_OBJECT_CONTEXT_CLEANUP OnDeviceCleanup;
EVT_WDF_WORKITEM OnDisconnectWorkItem;

// Names the device after the sink: "<name> (OpenA2DP)".
void AssignFriendlyName(_In_ DEVICE_CONTEXT* ctx)
{
	WCHAR friendlyName[BTH_MAX_NAME_SIZE + 32];
	NTSTATUS status = ctx->RemoteName[0] != L'\0'
		? RtlStringCchPrintfW(friendlyName, ARRAYSIZE(friendlyName), L"%ws (OpenA2DP)", ctx->RemoteName)
		: RtlStringCchPrintfW(friendlyName, ARRAYSIZE(friendlyName), L"%012I64X (OpenA2DP)", ctx->RemoteAddress);
	if (!NT_SUCCESS(status))
	{
		return;
	}

	WDF_DEVICE_PROPERTY_DATA property;
	WDF_DEVICE_PROPERTY_DATA_INIT(&property, &DEVPKEY_Device_FriendlyName);
	const ULONG bytes = static_cast<ULONG>((wcslen(friendlyName) + 1) * sizeof(WCHAR));
	status = WdfDeviceAssignProperty(ctx->Device, &property, DEVPROP_TYPE_STRING, bytes, friendlyName);
	OA2DP_INFO(ctx, "Device", "friendly name '%ws' 0x%08X", friendlyName, status);
}

NTSTATUS OnPrepareHardware(_In_ WDFDEVICE device, _In_ WDFCMRESLIST, _In_ WDFCMRESLIST)
{
	DEVICE_CONTEXT* ctx = GetDeviceContext(device);
	// A sink that is asleep or out of range can fail the query here. Failing this callback fails
	// the device, which takes the endpoint with it until Windows enumerates it again; the query
	// runs again when self-managed IO starts, so the endpoint stays present either way.
	if (NT_SUCCESS(L2capRetrieveRemoteAddress(ctx)))
	{
		AssignFriendlyName(ctx);
	}
	else
	{
		OA2DP_WARN(ctx, "Device", "the sink could not be queried yet; retrying when IO starts");
	}
	return STATUS_SUCCESS;
}

NTSTATUS OnSelfManagedIoStart(_In_ WDFDEVICE device)
{
	// Failing to register or reach the sink is not fatal; the device stays started.
	DEVICE_CONTEXT* ctx = GetDeviceContext(device);
	KeClearEvent(&ctx->StopEvent);
	// A recovery budget belongs to the connection that armed it.
	ctx->CodecSwitchRecover = FALSE;
	ctx->CodecSwitchReconnects = 0;
	// PrepareHardware tolerates a sink that could not be queried; without its address nothing
	// below can reach it, so the query is retried once here. Still unknown means the endpoint
	// stays idle instead of failing the device, and the next start tries again.
	if (ctx->RemoteAddress == 0 && NT_SUCCESS(L2capRetrieveRemoteAddress(ctx)))
	{
		AssignFriendlyName(ctx);
	}
	if (ctx->RemoteAddress == 0)
	{
		OA2DP_WARN(ctx, "Device", "no sink address; leaving the endpoint idle until the next start");
		return STATUS_SUCCESS;
	}
	OA2DP_INFO(ctx, "Device", "starting: registering the AVDTP server and connecting to the sink");
	ServiceStart(ctx);
	(void)L2capRegisterServer(ctx);
	(void)L2capOpenSignalingChannel(ctx);
	return STATUS_SUCCESS;
}

NTSTATUS OnSelfManagedIoRestart(_In_ WDFDEVICE device)
{
	return OnSelfManagedIoStart(device);
}

NTSTATUS OnSelfManagedIoSuspend(_In_ WDFDEVICE device)
{
	DEVICE_CONTEXT* ctx = GetDeviceContext(device);
	OA2DP_INFO(ctx, "Device", "stopping: closing the AVDTP session, then the channels");
	if (!SignalingAbortSession(ctx))
	{
		// The signaling work item is busy, typically waiting for the encoder service.
		// Cut its waits short so the CLOSE can still go out, then retry once.
		KeSetEvent(&ctx->StopEvent, IO_NO_INCREMENT, FALSE);
		(void)SignalingAbortSession(ctx);
	}
	KeSetEvent(&ctx->StopEvent, IO_NO_INCREMENT, FALSE);
	MediaStop(ctx);
	// The control device stays: OnSelfManagedIoStart re-enables it, and a create here would race
	// the copy it is replacing while the service still holds the link.
	ServiceQuiesce(ctx);
	L2capUnregisterServer(ctx);
	WdfWorkItemFlush(ctx->DisconnectWorkItem);
	L2capCloseSignalingChannel(ctx);
	// Completions that arrived during the close (a late accept, a remote disconnect)
	// may have queued work; let it run out now, against a closed session, so nothing
	// of ours runs after suspend returns. Neither work item waits on this thread.
	WdfWorkItemFlush(ctx->SignalingWorkItem);
	WdfWorkItemFlush(ctx->DisconnectWorkItem);
	// Channels and servers abandoned by a wait that gave up are released at PASSIVE_LEVEL;
	// a completion that lands after this flush only closes a channel of the dead connection.
	WdfWorkItemFlush(ctx->OrphanWorkItem);
	MediaStop(ctx);
	OA2DP_INFO(ctx, "Device", "stopped");
	return STATUS_SUCCESS;
}

void OnDisconnectWorkItem(_In_ WDFWORKITEM workItem)
{
	DEVICE_CONTEXT* ctx = GetDeviceContext(WdfWorkItemGetParentObject(workItem));
	const LONG generation = InterlockedCompareExchange(&ctx->SignalingGeneration, 0, 0);
	const LONG disconnect = InterlockedCompareExchange(&ctx->DisconnectGeneration, 0, 0);
	// An open that is still in flight, or one that already replaced the attempt this disconnect
	// belongs to, owns the channel and the link: closing either here is what left a reconnected
	// sink with no control link. A failed new attempt queues the work again for its generation.
	if (ctx->SignalingState == ChannelOpening || (disconnect != 0 && disconnect != generation))
	{
		OA2DP_INFO(ctx, "Service",
			"stale disconnect for signaling generation %ld ignored (state %ld, now %ld)",
			static_cast<long>(disconnect), static_cast<long>(ctx->SignalingState),
			static_cast<long>(generation));
		return;
	}
	L2capCloseSignalingChannel(ctx);
	// A paired sink keeps its PnP node and control device when the Bluetooth link drops, so
	// the link the tools enumerate is withdrawn here and put back when the channel reopens.
	// SessionLock orders this against that publish, which the signaling work item does under
	// the same lock: a reopened channel keeps its link rather than losing it to this close.
	// The generation check after the close covers one that started while the old one closed.
	WdfWaitLockAcquire(ctx->SessionLock, nullptr);
	if (ctx->SignalingState != ChannelOpen &&
		generation == InterlockedCompareExchange(&ctx->SignalingGeneration, 0, 0))
	{
		ServicePublishLink(ctx, false);
	}
	WdfWaitLockRelease(ctx->SessionLock);
}

void OnDeviceCleanup(_In_ WDFOBJECT object)
{
	DEVICE_CONTEXT* ctx = GetDeviceContext(object);
	if (ctx->JackFlapTimer != nullptr)
	{
		WdfTimerStop(ctx->JackFlapTimer, TRUE);
	}
	// The timer may already have handed over to its work item, which rebuilds the format lists.
	if (ctx->JackFlapWorkItem != nullptr)
	{
		WdfWorkItemFlush(ctx->JackFlapWorkItem);
	}
	if (ctx->OrphanWorkItem != nullptr)
	{
		WdfWorkItemFlush(ctx->OrphanWorkItem);
	}
	ServiceCleanup(ctx);
	if (ctx->ProfileValid)
	{
		ctx->Profile.Interface.InterfaceDereference(ctx->Profile.Interface.Context);
		ctx->ProfileValid = FALSE;
	}
}

NTSTATUS OnDeviceAdd(_In_ WDFDRIVER, _Inout_ PWDFDEVICE_INIT deviceInit)
{
	WDF_PNPPOWER_EVENT_CALLBACKS pnp;
	WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
	pnp.EvtDevicePrepareHardware = OnPrepareHardware;
	pnp.EvtDeviceSelfManagedIoInit = OnSelfManagedIoStart;
	pnp.EvtDeviceSelfManagedIoRestart = OnSelfManagedIoRestart;
	pnp.EvtDeviceSelfManagedIoSuspend = OnSelfManagedIoSuspend;
	WdfDeviceInitSetPnpPowerEventCallbacks(deviceInit, &pnp);

	ACX_DEVICEINIT_CONFIG acxInitConfig;
	ACX_DEVICEINIT_CONFIG_INIT(&acxInitConfig);
	NTSTATUS status = AcxDeviceInitInitialize(deviceInit, &acxInitConfig);
	if (!NT_SUCCESS(status))
	{
		return status;
	}

	WDF_OBJECT_ATTRIBUTES attrs;
	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DEVICE_CONTEXT);
	attrs.EvtCleanupCallback = OnDeviceCleanup;

	WDFDEVICE device;
	status = WdfDeviceCreate(&deviceInit, &attrs, &device);
	if (!NT_SUCCESS(status))
	{
		return status;
	}

	ACX_DEVICE_CONFIG acxConfig;
	ACX_DEVICE_CONFIG_INIT(&acxConfig);
	status = AcxDeviceInitialize(device, &acxConfig);
	if (!NT_SUCCESS(status))
	{
		return status;
	}

	DEVICE_CONTEXT* ctx = GetDeviceContext(device);
	ctx->Device = device;

	// Arrival signal for the encoder service; ServiceStart/ServiceStop toggle it, so
	// the framework must not enable it on its own at start.
	status = WdfDeviceCreateDeviceInterface(device, &OpenA2dp::Ioctl::kControlArrivalInterface, nullptr);
	if (!NT_SUCCESS(status))
	{
		return status;
	}
	WdfDeviceSetDeviceInterfaceStateEx(device, &OpenA2dp::Ioctl::kControlArrivalInterface, nullptr, FALSE);

	WDF_WORKITEM_CONFIG workConfig;
	WDF_WORKITEM_CONFIG_INIT(&workConfig, OnDisconnectWorkItem);
	WDF_OBJECT_ATTRIBUTES workAttrs;
	WDF_OBJECT_ATTRIBUTES_INIT(&workAttrs);
	workAttrs.ParentObject = device;
	status = WdfWorkItemCreate(&workConfig, &workAttrs, &ctx->DisconnectWorkItem);
	if (!NT_SUCCESS(status))
	{
		return status;
	}

	status = L2capInitialize(ctx);
	if (!NT_SUCCESS(status))
	{
		return status;
	}

	status = MediaInitialize(ctx);
	if (!NT_SUCCESS(status))
	{
		return status;
	}

	// Allocates the shared PCM/frame block; must precede AudioInitialize.
	status = ServiceInitialize(ctx);
	if (!NT_SUCCESS(status))
	{
		return status;
	}

	// The endpoint type depends on the sink's Class of Device; fall back to speakers if unavailable.
	// The stored preference keys off the sink address, so the address is read first; a failed
	// query leaves only the parameters default.
	(void)L2capRetrieveRemoteAddress(ctx);
	ConfigLoadSettings(ctx);

	status = AudioInitialize(ctx);
	if (!NT_SUCCESS(status))
	{
		OA2DP_ERROR(ctx, "Device", "audio endpoint creation failed 0x%08X", status);
		return status;
	}

	return SignalingInitialize(ctx);
}

} // namespace

extern "C" NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT driverObject, _In_ PUNICODE_STRING registryPath)
{
	// Once, before any device can be added: the table is shared by every endpoint.
	BuildRenderFormats();

	WDF_DRIVER_CONFIG config;
	WDF_DRIVER_CONFIG_INIT(&config, OnDeviceAdd);
	config.DriverPoolTag = OpenA2dpPoolTag;

	WDFDRIVER driver;
	NTSTATUS status = WdfDriverCreate(driverObject, registryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, &driver);
	if (NT_SUCCESS(status))
	{
		ACX_DRIVER_CONFIG acxConfig;
		ACX_DRIVER_CONFIG_INIT(&acxConfig);
		status = AcxDriverInitialize(driver, &acxConfig);
	}
	OA2DP_INFO(nullptr, "Driver", "DriverEntry 0x%08X, version %s", status, OPENA2DP_IDENTITY);
	return status;
}
