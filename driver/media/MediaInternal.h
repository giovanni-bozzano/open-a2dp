#pragma once

#include "../Driver.h"
#include "../Service.h"

#include <OpenA2dp/AacConfig.h>
#include <OpenA2dp/LatencyBudget.h>
#include <OpenA2dp/Rtp.h>

using namespace OpenA2dp;

// Subsystem-private declarations; not a public driver interface.
namespace OpenA2dpDriver::Media
{
// Fallback wake of the one-shot media timer, and how often a service-encoded stream is
// drained. A pacing stream is driven by send completions, so this is not a stream clock.
constexpr ULONG MediaPeriodMs = 10;
// Service-encoded: no encoded frame for this long while the endpoint runs counts as an
// underrun (logged once per second).
// Diagnostic only: encoder loss is handled by its own events (file cleanup, ring fault).
constexpr ULONGLONG UnderrunTimeout = 200ull * 10000ull;
constexpr ULONGLONG UnderrunLogInterval = 10000000ull;
// How long a media send may stay pending in the transport before it is logged
// (diagnostic only; link loss arrives as a transport completion or disconnect
// indication). Measured in real time, because the watchdog wakes on demand.
constexpr ULONG MediaBusyLimitMs = 3000;
constexpr ULONGLONG MediaBusyLimit = MediaBusyLimitMs * 10000ull;
// A send half this long on either side is logged: the transport and the wait for the media work
// item are the two halves a hold-off can come from, and only the first is the Bluetooth link.
constexpr ULONG MediaSplitLogMs = 40;
// How long a stop waits for the media work item's lock before going ahead without it. A run is
// bounded, so this only elapses when the run itself is stuck, and waiting forever would hang the
// session that asked for the stop.
constexpr ULONG MediaStopLockLimitMs = 2000;
constexpr ULONGLONG MediaStopLockLimit = MediaStopLockLimitMs * 10000ull;
// A service-encoded stream that has produced no frame for this long cannot be kept: the sink
// would buffer silence behind a session that claims to play. Suspending leaves an Open session
// the endpoint edge starts again instead.
constexpr ULONGLONG ServiceSilenceLimit = 1000ull * 10000ull;

// Bytes one SBC packet carries after the RTP header, or 0 before a channel MTU is known. Without
// the guard the subtraction wraps and the packet is sized for a link that is not there. SBC stays
// at the packet the assumed MTU gives even on a link that grants more: its bitrate is the
// bitpool's, so a longer packet buys nothing, while it lengthens the unit the pacer waits for and
// eats the PCM ring's slack until ordinary send jitter trims audio.
inline size_t SbcPayloadCapacity(const DEVICE_CONTEXT* ctx) noexcept
{
	const USHORT mtu = ctx->MediaOutMtu < MediaAssumedMtu ? ctx->MediaOutMtu : MediaAssumedMtu;
	return mtu > Rtp::kHeaderSize ? static_cast<size_t>(mtu) - Rtp::kHeaderSize : 0;
}

// MediaActive gates runs from the timer, the audio copy and the send completions, all of which
// read it without a lock. Every write goes through one atomic so a stop is seen whole.
inline void SetMediaActive(DEVICE_CONTEXT* ctx, bool active) noexcept
{
	InterlockedExchange8(reinterpret_cast<volatile CHAR*>(&ctx->MediaActive), active ? 1 : 0);
}

// The endpoint format a stream has to match. The pin fields are written under AudioLock from the
// audio side while a start runs on the signaling path, so a start reads them once, as one set,
// instead of comparing against a format that changed underneath it.
struct PinFormat
{
	ULONG sampleRate;
	USHORT channels;
	USHORT validBits;
	USHORT bytesPerFrame;
};

inline PinFormat SnapshotPinFormat(DEVICE_CONTEXT* ctx) noexcept
{
	KIRQL irql;
	KeAcquireSpinLock(&ctx->AudioLock, &irql);
	const PinFormat format{ctx->PinSampleRate, ctx->PinChannels, ctx->PinValidBits, ctx->PinBytesPerFrame};
	KeReleaseSpinLock(&ctx->AudioLock, irql);
	return format;
}

// Ends a stream the media path could not start. Without this the sink stays in Streaming with
// silence while the session claims to play; the suspend returns it to Open, where the endpoint
// edge starts it again (a bounded number of times) or leaves it suspended.
inline void AbandonStream(DEVICE_CONTEXT* ctx) noexcept
{
	SignalingRequestSuspend(ctx);
}

EVT_WDF_TIMER OnMediaTimer;
EVT_WDF_WORKITEM OnMediaWorkItem;

void OnMediaTimer(_In_ WDFTIMER timer);
bool MediaSendReady(DEVICE_CONTEXT* ctx, bool tick);
bool SubmitPacket(DEVICE_CONTEXT* ctx, ULONG length);
ULONG BuildSbcPacket(DEVICE_CONTEXT* ctx, uint32_t dueSamples, uint32_t& samples);
ULONG BuildServicePacket(DEVICE_CONTEXT* ctx, uint32_t& samples);
void TickSbc(DEVICE_CONTEXT* ctx, bool tick);
void TickService(DEVICE_CONTEXT* ctx, bool tick);
// Per-run bookkeeping starts over with the stream: the consecutive-over-limit count, the send
// state and the timestamp a gap is measured from. The counter peaks do not: they accumulate
// across streams and only RESET_COUNTERS clears them. Caller holds MediaLock; the audio side
// resets its own timestamp and strike count under AudioLock.
inline void MediaStatsReset(DEVICE_CONTEXT* ctx)
{
	ctx->FrameTrimStrikes = 0;
	ctx->SkipLogTime = 0;
	ctx->LastRecordTime = 0;
	ctx->MediaSendLogTime = 0;
	for (ULONG i = 0; i < MediaSendSlots; ++i)
	{
		// A send the previous stream's stop cancelled completes with that status; it ended that
		// stream, not this one.
		ctx->MediaSendUnchecked[i] = FALSE;
		ctx->MediaSendPending[i] = FALSE;
		ctx->MediaSend[i].CompletedAt = 0;
	}
}

// The slot the next packet goes out on: the one submitted longest ago. While it is busy every
// slot is, so no packet can be handed to the transport. Caller holds MediaLock.
inline SEND_SLOT* NextMediaSlot(DEVICE_CONTEXT* ctx) noexcept
{
	return &ctx->MediaSend[ctx->MediaSendNext];
}

// PCM samples (per channel) one SBC packet of this stream carries. Caller holds MediaLock.
uint32_t SbcPacketSamples(DEVICE_CONTEXT* ctx);
// Holds the pacing lead at one access unit of the negotiated codec plus the copy slack, so the
// pacer never asks for a packet the producer has not had the interval to fill. Caller holds
// MediaLock, and must call it before the service is told the stream started.
void ApplyLeadFloor(DEVICE_CONTEXT* ctx, uint32_t unitSamples);
// Bounds the PCM the copy kept for a stream that is about to start to the lead that stream really
// runs. Caller holds MediaLock.
void TrimPcmToLead(DEVICE_CONTEXT* ctx);
void OnMediaWorkItem(_In_ WDFWORKITEM workItem);
void StartAac(DEVICE_CONTEXT* ctx, const UCHAR* ie, SIZE_T ieLength);
void StartAptx(DEVICE_CONTEXT* ctx, const UCHAR* ie, SIZE_T ieLength, uint32_t codecValue);
void StartAptxHd(DEVICE_CONTEXT* ctx, const UCHAR* ie, SIZE_T ieLength);
void StartLdac(DEVICE_CONTEXT* ctx, const UCHAR* ie, SIZE_T ieLength);
} // namespace OpenA2dpDriver::Media
