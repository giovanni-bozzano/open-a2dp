#include "MediaInternal.h"

#include <OpenA2dp/FrameRecord.h>

namespace OpenA2dpDriver::Media
{
void OnMediaTimer(_In_ WDFTIMER timer)
{
	DEVICE_CONTEXT* ctx = GetDeviceContext(WdfTimerGetParentObject(timer));
	InterlockedExchange(&ctx->MediaTickPending, 1);
	WdfWorkItemEnqueue(ctx->MediaWorkItem);
}

// Ends the stream after a failed media send. Caller holds MediaLock.
static void MediaSendFailed(DEVICE_CONTEXT* ctx, NTSTATUS status)
{
	if (IsLinkLoss(ctx, status))
	{
		OA2DP_INFO(ctx, "Media", "stopped, sink link is down (0x%08X) after %I64u packets", status, ctx->PacketsSent);
	}
	else
	{
		OA2DP_ERROR(ctx, "Media", "send failed 0x%08X after %I64u packets", status, ctx->PacketsSent);
		InterlockedIncrement64(&ctx->SendFailures);
		InterlockedExchange(&ctx->LastMediaError, status);
	}
	SetMediaActive(ctx, false);
	SignalingRequestSuspend(ctx);
}

// Caller holds MediaLock. True when the next slot is free and its previous send succeeded.
// The send completion enqueues the media work item, so a busy slot needs no retry here.
bool MediaSendReady(DEVICE_CONTEXT* ctx, bool tick)
{
	SEND_SLOT* slot = NextMediaSlot(ctx);
	if (!L2capSendIdle(slot))
	{
		// Real time, not ticks: the watchdog wakes on demand, so a tick count would stretch
		// the diagnostic with whatever the wake interval happened to be.
		if (tick)
		{
			const ULONGLONG now = KeQueryInterruptTime();
			if (ctx->MediaBusySince == 0)
			{
				ctx->MediaBusySince = now;
			}
			else if (now - ctx->MediaBusySince >= MediaBusyLimit)
			{
				ctx->MediaBusySince = now;
				OA2DP_WARN(ctx, "Media",
					"the previous send is still pending in the transport after %u ms", MediaBusyLimitMs);
			}
		}
		return false;
	}
	ctx->MediaBusySince = 0;
	BOOLEAN& unchecked = ctx->MediaSendUnchecked[ctx->MediaSendNext];
	if (unchecked)
	{
		unchecked = FALSE;
		const NTSTATUS status = static_cast<NTSTATUS>(InterlockedCompareExchange(&slot->Status, 0, 0));
		if (!NT_SUCCESS(status))
		{
			MediaSendFailed(ctx, status);
			return false;
		}
	}
	return true;
}

// Submits the packet in MediaBuffer. Caller holds MediaLock and checked MediaSendReady.
bool SubmitPacket(DEVICE_CONTEXT* ctx, ULONG length)
{
	// A stop clears MediaActive before it waits for the lock, so this run can have built a packet
	// for a stream that was already ended. That packet belongs to no session the sink is in, so it
	// is dropped here rather than sent into a stream the stop has moved past.
	if (!ctx->MediaActive)
	{
		return false;
	}
	// Stamped before the submit: a completion that arrives inline must not predate the start, or
	// the split between transport time and the next run would be unmeasurable for that send.
	const ULONG index = ctx->MediaSendNext;
	ctx->MediaSendStarted[index] = KeQueryInterruptTime();
	const NTSTATUS status =
		L2capSendAsync(ctx, &ctx->MediaSend[index], ctx->MediaChannel, ctx->MediaBuffer, length);
	if (!NT_SUCCESS(status))
	{
		MediaSendFailed(ctx, status);
		return false;
	}
	ctx->MediaSendUnchecked[index] = TRUE;
	// The completion work item notices the send left and closes the interval, so a link that
	// buffers or retries becomes a number instead of only a trim the user cannot explain.
	ctx->MediaSendPending[index] = TRUE;
	// Sample the pending flags at a submit, where they are fullest. They are only cleared under
	// MediaLock, so a run that fills the lead counts every packet it submitted; a status read
	// between sends would otherwise see zero on a link that completes quickly.
	ULONG inFlight = 0;
	for (ULONG slot = 0; slot < MediaSendSlots; ++slot)
	{
		inFlight += ctx->MediaSendPending[slot] != FALSE ? 1u : 0u;
	}
	if (inFlight > static_cast<ULONG>(InterlockedCompareExchange(&ctx->MediaInFlightPeak, 0, 0)))
	{
		InterlockedExchange(&ctx->MediaInFlightPeak, static_cast<LONG>(inFlight));
	}
	ctx->MediaSendNext = (index + 1) % MediaSendSlots;
	return true;
}

// A frame a running stream's PCM ring cannot fill is padded with silence: the stream keeps its
// place on the timeline, but the listener hears a gap. Count it in status.underruns and log it at
// most once a second, so a pacing lead shorter than the sink needs is a number rather than only a
// sound.
// Caller holds MediaLock.
static void CountSbcUnderrun(DEVICE_CONTEXT* ctx, uint32_t silentSamples)
{
	InterlockedIncrement64(&ctx->Underruns);
	const ULONGLONG now = KeQueryInterruptTime();
	const ULONG packets = ++ctx->SbcUnderrunPackets;
	if (now - ctx->SbcUnderrunLogTime < UnderrunLogInterval)
	{
		return;
	}
	const uint32_t rate = ctx->Encoder.GetParams().sampleRate;
	const ULONG silentMs =
		rate == 0 ? 0 : static_cast<ULONG>(static_cast<uint64_t>(silentSamples) * 1000 / rate);
	OA2DP_WARN(ctx, "Media", "SBC underrun, %u ms of silence in this packet, %u since the last report",
		silentMs, packets);
	ctx->SbcUnderrunPackets = 0;
	ctx->SbcUnderrunLogTime = now;
}

// Builds one RTP + SBC media packet into MediaBuffer. `dueSamples` is how much of it the media
// clock has already asked for; anything beyond that is normally unavailable because the sink is
// meant to buffer it, so only a gap inside the due window counts as an underrun. Caller holds
// MediaLock.
ULONG BuildSbcPacket(DEVICE_CONTEXT* ctx, uint32_t dueSamples, uint32_t& samples)
{
	const SbcFixed::Params& p = ctx->Encoder.GetParams();
	// A stored cap shortens the packet: less audio buffered per packet, at the cost of more
	// packets per second. 0 keeps the MTU's fill.
	const size_t frameCount =
		SbcFixed::FramesPerPacket(p, SbcPayloadCapacity(ctx), ctx->SbcFramesPerPacket);
	if (frameCount == 0)
	{
		return 0;
	}

	Rtp::Header rtp = {};
	rtp.sequence = ctx->RtpSequence;
	rtp.timestamp = ctx->RtpTimestamp;
	rtp.ssrc = 1;
	rtp.payloadType = Rtp::kDynamicPayloadType;
	size_t offset = Rtp::Write(rtp, ctx->MediaBuffer, sizeof(ctx->MediaBuffer));
	ctx->MediaBuffer[offset++] = SbcFixed::MediaPayloadHeader(frameCount);

	const uint32_t spf = p.SamplesPerFrame();
	uint32_t silentSamples = 0;
	for (size_t i = 0; i < frameCount; ++i)
	{
		if (ctx->SbcLeadSilenceFrames != 0)
		{
			// The lead goes in front of the stream's first audio and is not a short read.
			--ctx->SbcLeadSilenceFrames;
			RtlZeroMemory(ctx->PcmBuffer, sizeof(ctx->PcmBuffer));
		}
		else
		{
			// AudioReadPcm returns frames, which is the same unit as SamplesPerFrame: both count
			// one sample per channel. The shortfall is already samples, so it is added as read.
			const ULONG read = AudioReadPcm(ctx, ctx->PcmBuffer, spf);
			ctx->SbcPcmTrim.NoteRead(read * ctx->PinBytesPerFrame);
			if (read < spf)
			{
				silentSamples += spf - read;
			}
		}
		const size_t written = ctx->Encoder.Encode(ctx->PcmBuffer, ctx->MediaBuffer + offset, sizeof(ctx->MediaBuffer) - offset);
		if (written == 0)
		{
			return 0;
		}
		offset += written;
	}
	// Only silence inside the pacing window is a gap the listener hears; LatencyBudget decides
	// what counts, because a packet's tail lies past the clock and is meant to be buffered.
	// A paused endpoint asks for nothing at all: the pacer still pads these packets so the
	// stream keeps its place, but Windows rendering nothing is a pause, not a starved ring.
	uint32_t missing = 0;
	if (AudioStreamRunning(ctx))
	{
		missing = LatencyBudget::UnderrunSamples(silentSamples, dueSamples);
	}
	if (missing != 0)
	{
		CountSbcUnderrun(ctx, missing);
	}

	samples = static_cast<uint32_t>(frameCount * spf);
	// The sequence, timestamp and count advance where the packet is accepted for submission, not
	// here: a packet the transport refuses was never sent and must not be reported as one.
	return static_cast<ULONG>(offset);
}

// Keeps the frame ring near live audio. A transport stall otherwise leaves a backlog that is
// then handed to the sink at link speed, which it cannot buffer; dropping the oldest records
// costs one gap instead. The record headers carry the sample count, so the backlog is measured
// exactly, and the RTP timestamp moves past the gap so the sink hears one jump, not old audio.
// Caller holds MediaLock.
static void TrimFrameBacklog(DEVICE_CONTEXT* ctx)
{
	if (ctx->FrameRingHeader == nullptr || ctx->ActiveSampleRate == 0)
	{
		return;
	}
	RingBufferView frames(ctx->FrameRingHeader, ctx->FrameRingData);
	// The lead is what the sink is meant to have queued, so only what the ring holds past it is
	// excess worth dropping. As on the PCM side that excess has to persist to be dropped, and it
	// is then dropped back to the lead itself so one trim buys an interval of headroom.
	const uint32_t limitMs =
		LatencyBudget::RingLimitMs(ctx->PacingLeadMs, LatencyBudget::kFrameSlackMs);
	const uint32_t limit = ctx->ActiveSampleRate * limitMs / 1000;
	const uint32_t targetMs =
		LatencyBudget::TrimTargetMs(ctx->PacingLeadMs, LatencyBudget::kFrameSlackMs);
	const uint32_t target = ctx->ActiveSampleRate * targetMs / 1000;
	if (!LatencyBudget::TrimNow(FrameRecord::Buffered(frames) > limit, ctx->FrameTrimStrikes))
	{
		return;
	}
	const FrameRecord::Trimmed trimmed = FrameRecord::Trim(frames, target);
	if (trimmed.samples == 0)
	{
		return;
	}
	// The dropped records are timeline the driver will never send, exactly like a skip a record
	// carries: the RTP timestamp moves past them, and so does the count the pacer measures the
	// service against, or every later wake would find a unit due that the service already made.
	ctx->RtpTimestamp += trimmed.samples;
	ctx->MediaSamplesSent += trimmed.samples;
	// Counted in records, which is what status reports: one trim can drop several, and a count of
	// trim events would understate the audio lost.
	InterlockedAdd64(&ctx->FramesTrimmed, static_cast<LONG64>(trimmed.records));
	const ULONGLONG now = KeQueryInterruptTime();
	if (now - ctx->FrameTrimLogTime >= UnderrunLogInterval)
	{
		ctx->FrameTrimLogTime = now;
		OA2DP_WARN(ctx, "Media", "dropped %I64u ms of buffered %s to stay live (%I64u records trimmed)",
			trimmed.samples * 1000 / ctx->ActiveSampleRate, CodecValueName(ctx->ActiveCodec),
			static_cast<ULONGLONG>(InterlockedCompareExchange64(&ctx->FramesTrimmed, 0, 0)));
	}
}

// The service says how big one access unit of its codec is by writing records: the sample
// count in each one. That is how much audio one wake has to be worth, so the driver stops
// waking it on every clock tick. Caller holds MediaLock.
static void NoteServiceRecord(DEVICE_CONTEXT* ctx, uint32_t samples)
{
	if (samples != 0)
	{
		// The interval between two records is how long the service had to produce one: the
		// driver-side lead has to cover that, or the ring empties between them.
		OA2dpNoteGapMs(ctx->LastRecordTime, ctx->WorstServiceGapMs, KeQueryInterruptTime());
		ctx->ServiceUnitSamples = samples;
	}
}

// Builds one media packet from the frame ring. Caller holds MediaLock. One record is one
// packet: the service already wrote the codec's media payload (a LATM AudioMuxElement, or
// the concatenated aptX frames) with the sample count it covers.
ULONG BuildServicePacket(DEVICE_CONTEXT* ctx, uint32_t& samples)
{
	TrimFrameBacklog(ctx);
	const UCHAR* payload = nullptr;
	uint32_t frameSamples = 0;
	uint32_t silenceSamples = 0;
	uint32_t skippedSamples = 0;
	uint32_t flags = 0;
	const ULONG length = ServiceReadFrame(ctx, &payload, &frameSamples, &silenceSamples, &skippedSamples, &flags);
	if (silenceSamples != 0 && AudioStreamRunning(ctx))
	{
		// The service could not fill this record from the ring: the gap is the listener's, so it
		// is counted with the other losses instead of living in the service's own statistics.
		// A paused endpoint renders nothing, and the stream that keeps its place through the pause
		// is padded on purpose: that is the pause, not a loss, as for the SBC underrun count.
		InterlockedAdd64(&ctx->ServiceSilenceSamples, silenceSamples);
	}
	// The service skipped its clock over audio the listener does not get - PCM the copy dropped
	// after a stall, or a frame too large for one packet: the timeline moves past the gap here,
	// at the record it precedes, whether or not this packet goes out.
	const bool streamStart = ctx->MediaSamplesSent == 0;
	ctx->RtpTimestamp += skippedSamples;
	ctx->MediaSamplesSent += skippedSamples;
	// The gap belongs in the log, or a stream that keeps skipping looks like a slow codec. The
	// first record of a stream only carries where it picked up its lead, which is not a gap.
	if (skippedSamples != 0 && !streamStart && ctx->ActiveSampleRate != 0)
	{
		const ULONGLONG now = KeQueryInterruptTime();
		if (now - ctx->SkipLogTime >= UnderrunLogInterval)
		{
			ctx->SkipLogTime = now;
			OA2DP_WARN(ctx, "Media", "%s skipped %u ms of its clock (a stall, or a frame too large for a packet)",
				CodecValueName(ctx->ActiveCodec), skippedSamples * 1000 / ctx->ActiveSampleRate);
		}
	}
	if (length == 0)
	{
		return 0;
	}
	// Classic aptX, and aptX LL which is classic aptX on the wire, travel with no RTP header: the
	// sink reads the payload straight as aptX frames (AOSP's A2DP_VendorUsesRtpHeaderAptx is false),
	// so a header in front would be decoded as audio. aptX HD, AAC and LDAC keep it.
	const bool rtpHeader = ctx->ActiveCodec != Ioctl::kCodecAptx && ctx->ActiveCodec != Ioctl::kCodecAptxLl;
	const size_t headerBytes = rtpHeader ? Rtp::kHeaderSize : 0;
	// The service frames for the largest MTU this driver accepts, and a sink can grant less. A
	// record its packet cannot carry would fail the send and end the stream, so it is dropped like
	// a frame the service could not fit: the timeline moves past its audio and the stream goes on.
	const size_t capacity = ctx->MediaOutMtu > headerBytes ? ctx->MediaOutMtu - headerBytes : 0;
	if (capacity != 0 && length > capacity)
	{
		ctx->RtpTimestamp += frameSamples;
		ctx->MediaSamplesSent += frameSamples;
		InterlockedIncrement64(&ctx->FramesDropped);
		const ULONGLONG now = KeQueryInterruptTime();
		if (now - ctx->SkipLogTime >= UnderrunLogInterval)
		{
			ctx->SkipLogTime = now;
			OA2DP_WARN(ctx, "Media", "dropped a %u-byte %s record the %u-byte media payload cannot carry",
				static_cast<unsigned>(length), CodecValueName(ctx->ActiveCodec), static_cast<unsigned>(capacity));
		}
		return 0;
	}

	size_t offset = 0;
	if (rtpHeader)
	{
		Rtp::Header rtp = {};
		rtp.sequence = ctx->RtpSequence;
		rtp.timestamp = ctx->RtpTimestamp;
		rtp.ssrc = 1;
		rtp.payloadType = Rtp::kDynamicPayloadType;
		offset = Rtp::Write(rtp, ctx->MediaBuffer, sizeof(ctx->MediaBuffer));
	}
	RtlCopyMemory(ctx->MediaBuffer + offset, payload, length);

	samples = frameSamples;
	NoteServiceRecord(ctx, frameSamples);
	// Advanced by the caller once the packet is submitted; a refused packet was not sent.
	return static_cast<ULONG>(offset + length);
}
} // namespace OpenA2dpDriver::Media
