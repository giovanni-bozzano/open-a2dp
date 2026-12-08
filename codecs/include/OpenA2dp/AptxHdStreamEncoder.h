#pragma once

// Paces, encodes and frames aptX HD for OpenA2dpSvc.exe.
//
// The service owns the media clock for service-encoded codecs: on every WAIT_EVENT tick it
// tells this object how much time has elapsed, and the object encodes whole 10 ms records
// whenever the clock has made one due. Each record carries many 6-byte frames, because an
// aptX HD frame covers only four samples per channel; the driver puts one record into one
// RTP packet. A 44.1 kHz span is not a whole number of frames, so the samples a record
// cannot encode carry into the next one and the packet sizes average out exactly. PCM comes
// from the shared ring packed, three bytes a sample (the endpoint's 24-bit format), or as
// 16-bit; both are widened exactly to the 24-in-32 words the encoder takes.
//
// No OS calls, no threads: the service supplies the encoder, the clock and the rings.

#include <OpenA2dp/AptxHd.h>
#include <OpenA2dp/IA2dpCodec.h>
#include <OpenA2dp/Ioctl.h>
#include <OpenA2dp/PcmBacklog.h>
#include <OpenA2dp/RingBuffer.h>

#include <memory>
#include <stdint.h>
#include <vector>

namespace OpenA2dp {

struct AptxHdStreamParams {
	uint32_t sampleRate = 48000;
	uint16_t channels = 2;
	// Real time the pacing sends ahead of the clock, from the stored preference; 0 keeps the
	// default. A shorter lead lowers latency by spending the sink's jitter margin.
	uint32_t prerollMs = 0;
	// Depth of the PCM in the ring: 16, or 24 for packed three-byte samples. The encoder
	// itself always takes 24-in-32; either ring depth is widened by placing its bytes in the
	// high three bytes of the word.
	uint16_t bitsPerSample = AptxHd::kBitsPerSample;
};

struct AptxHdStreamStats {
	uint64_t records = 0;        // records written to the frame ring
	uint64_t samples = 0;        // PCM samples per channel covered by those records
	uint64_t pcmBytes = 0;       // PCM pulled from the ring
	uint64_t silenceSamples = 0; // samples zero-filled because the ring was short
	uint64_t droppedRecords = 0; // records the frame ring could not take
	uint64_t encodeErrors = 0;   // Encode/BuildMediaPayload failures
};

class AptxHdStreamEncoder {
public:
	AptxHdStreamEncoder() noexcept = default;
	~AptxHdStreamEncoder();

	AptxHdStreamEncoder(const AptxHdStreamEncoder&) = delete;
	AptxHdStreamEncoder& operator=(const AptxHdStreamEncoder&) = delete;

	// Starts a stream. `encoder` must take 24-in-32 PCM for `params` and is owned by this
	// object; `params.bitsPerSample` says whether the ring holds packed 24-bit or 16-bit PCM.
	// PCM already buffered in the ring is the beginning of playback, kept by the driver; the
	// first pump sends the preroll as silence in front of it.
	bool Start(std::unique_ptr<IA2dpEncoder> encoder, const AptxHdStreamParams& params,
			   uint64_t startTimeUs) noexcept;

	void Stop() noexcept;

	bool Active() const noexcept { return active_; }

	// Whether Windows runs the endpoint (AacStreamEncoder::SetEndpointRunning): records padded
	// while it is paused keep the stream's place, and a run restarts the lead.
	void SetEndpointRunning(bool running) noexcept
	{
		if (running && !endpointRunning_) {
			leadKnown_ = false;
		}
		endpointRunning_ = running;
	}

	// Total PCM samples (per channel) that must have been encoded by `nowUs`, including the
	// preroll the kernel paces SBC with.
	uint64_t TargetSamples(uint64_t nowUs) const noexcept;

	// Encodes everything the clock says is due whose PCM is in the ring, writing at most
	// `maxRecords` records; a record waits for its PCM until it is overdue
	// (LatencyBudget::UnitReady). Returns false on a fatal encoder error; the caller then stops
	// the stream.
	bool Pump(uint64_t nowUs, RingBufferView& pcm, RingBufferView& frames, size_t maxRecords) noexcept;

	const AptxHdStreamParams& Params() const noexcept { return params_; }
	const AptxHdStreamStats& Stats() const noexcept { return stats_; }

private:
	// Encodes one 10 ms record of framesInRecord frames: lead silence still owed first, then
	// PCM, zero-filling only what the ring does not hold.
	bool EncodeRecord(RingBufferView& pcm, RingBufferView& frames) noexcept;

	std::unique_ptr<IA2dpEncoder> encoder_;
	AptxHdStreamParams params_;
	AptxHdStreamStats stats_;
	uint64_t startTimeUs_ = 0;
	uint64_t producedSamples_ = 0;
	// Silence still owed in front of the first audio, set when the stream (re)starts its lead.
	uint64_t leadSilence_ = 0;
	bool leadKnown_ = false;
	bool endpointRunning_ = true;
	// Clock skipped at a (re)start that the next record carries for the RTP timestamp.
	uint32_t pendingSkip_ = 0;
	PcmBacklog::TrimWatch pcmTrim_;
	bool active_ = false;
	bool discontinuity_ = false;

	uint32_t sampleBytes_ = 0;     // encoded interleaved 24-in-32 bytes for all channels
	uint32_t ringSampleBytes_ = 0; // bytes one ring frame occupies: packed 24-bit, or 16-bit
	uint32_t samplesPerFrame_ = 0;
	uint32_t spanSamples_ = 0;   // one 10 ms record's worth of clock
	uint32_t carrySamples_ = 0;  // samples the previous record left for this one
	// Silence zero-filled for the samples the record that follows will carry, so the count
	// reaches the driver with that record instead of staying in the service's statistics.
	uint32_t pendingSilence_ = 0;
	size_t maxFrames_ = 0;
	std::vector<uint8_t> pcmRecord_;  // (spanSamples_ + samplesPerFrame_ - 1) * ringSampleBytes_
	std::vector<uint8_t> wideRecord_; // pcmRecord_ widened to the 24-in-32 words the encoder reads
	std::vector<uint8_t> frameData_;  // maxFrames_ * AptxHd::kFrameBytes
	std::vector<size_t> frameSizes_;
	std::vector<uint8_t> payload_;    // Ioctl::kMaxFramePayload
	std::vector<uint8_t> carryPcm_;   // (samplesPerFrame_ - 1) * ringSampleBytes_
};

} // namespace OpenA2dp
