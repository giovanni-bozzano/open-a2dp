#include "MediaInternal.h"

namespace OpenA2dpDriver::Media
{
// Validates the configured aptX HD IE and hands the stream to the encoder service. The
// service reads the endpoint's PCM from the ring - packed 24-bit, or 16-bit which it expands
// exactly - and writes records whose payload is the concatenated 6-byte frames; the driver
// only adds the RTP header.
void StartAptxHd(DEVICE_CONTEXT* ctx, const UCHAR* ie, SIZE_T ieLength)
{
	uint8_t capabilities = 0;
	if (!AptxHd::ParseIe(ie, ieLength, capabilities))
	{
		OA2DP_WARN(ctx, "Media", "invalid aptX HD configuration");
		AbandonStream(ctx);
		return;
	}
	const uint32_t sampleRate = (capabilities & AptxHd::kSampleRate44100) != 0 ? 44100u : 48000u;
	// The encoder takes stereo 24-bit input; a 16-bit pin is expanded by the service, and a
	// narrower or wider one is not a format this path can feed.
	const PinFormat pin = SnapshotPinFormat(ctx);
	if (sampleRate != pin.sampleRate || pin.channels != 2 ||
		(pin.validBits != 16 && pin.validBits != AptxHd::kBitsPerSample))
	{
		OA2DP_WARN(ctx, "Media",
			"aptX HD %u Hz stereo 16- or 24-bit does not match the endpoint format %u Hz %u ch %u-bit",
			sampleRate, pin.sampleRate, static_cast<unsigned>(pin.channels),
			static_cast<unsigned>(pin.validBits));
		AbandonStream(ctx);
		return;
	}
	if (!ServiceCodecRegistered(ctx, Ioctl::kCodecAptxHd))
	{
		OA2DP_WARN(ctx, "Media", "aptX HD configured but no aptX HD encoder is registered");
		AbandonStream(ctx);
		return;
	}

	WdfWaitLockAcquire(ctx->MediaLock, nullptr);
	ctx->ActiveCodec = Ioctl::kCodecAptxHd;
	ctx->MediaBusySince = 0;
	ctx->ServiceUnitSamples = 0;
	ctx->ActiveSampleRate = sampleRate;
	ctx->ActiveChannels = 2;
	ctx->ActivePcmValidBits = pin.validBits;
	// Six bytes per frame of four samples per channel.
	ctx->ActiveBitrate = sampleRate * 12;
	ctx->ActiveObjectType = 0;
	ctx->RtpSequence = 0;
	ctx->RtpTimestamp = 0;
	ctx->MediaSamplesSent = 0;
	ctx->MediaStartTime = KeQueryInterruptTime();
	ctx->ServiceLastFrameTime = ctx->MediaStartTime;
	ctx->ServiceLastUnderrunLog = 0;
	MediaStatsReset(ctx);
	// A record covers one clock span of the codec, so the lead has to hold one plus the copy
	// tick that fills it.
	ApplyLeadFloor(ctx, sampleRate * Ioctl::kServiceRecordMs / 1000);
	TrimPcmToLead(ctx);
	InterlockedExchange(&ctx->StreamFault, 0);
	ServiceFlushRings(ctx);
	ServiceStreamStart(ctx);
	InterlockedExchange(&ctx->MediaMode, MediaModeService);
	SetMediaActive(ctx, true);
	WdfWaitLockRelease(ctx->MediaLock);

	OA2DP_INFO(ctx, "Media", "aptX HD %u Hz stereo, %u-bit input, %u bps, frames from service",
		sampleRate, static_cast<unsigned>(pin.validBits), ctx->ActiveBitrate);
	WdfTimerStart(ctx->MediaTimer, 0);
}
} // namespace OpenA2dpDriver::Media
