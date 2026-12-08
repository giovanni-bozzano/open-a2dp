#include "TestFramework.h"

#include <OpenA2dp/AacCodec.h>
#include <OpenA2dp/AacStreamEncoder.h>
#include <OpenA2dp/FrameRecord.h>

#include <cstring>
#include <deque>
#include <memory>
#include <vector>

using namespace OpenA2dp;

namespace {

// A ring with its own storage; the frame ring can be made deliberately small to
// exercise the "service is ahead of the driver" path.
struct TestRing {
	alignas(64) uint8_t header[sizeof(RingHeader)];
	std::vector<uint8_t> data;
	RingBufferView view;

	explicit TestRing(uint32_t capacity) : data(capacity)
	{
		RingBufferView::Initialize(reinterpret_cast<RingHeader*>(header), capacity);
		view = RingBufferView(reinterpret_cast<RingHeader*>(header), data.data());
	}
};

// Deterministic stand-in for AacEncoder: fixed-size access units, optional
// priming, optional failure, and it keeps every PCM block it was given.
class FakeEncoder final : public IA2dpEncoder {
public:
	uint32_t sampleRate = 44100;
	uint16_t channels = 2;
	uint32_t samplesPerFrame = Ioctl::kAacSamplesPerFrame;
	size_t maxFrameBytes = 100; // declared worst-case capacity
	size_t frameBytes = 100;    // bytes the encoder actually produces
	size_t latmOverhead = 3;
	int primingFrames = 0;
	int failOnCall = -1; // 0-based Encode call that fails
	bool failPayload = false;

	int calls = 0;
	// Encode calls a frame waits before it is returned; the real AAC MFT holds two access units.
	int outputDelay = 0;
	std::deque<size_t> delayed;
	std::vector<std::vector<int16_t>> blocks;

	PcmFormat InputFormat() const noexcept override { return PcmFormat{sampleRate, channels}; }
	uint32_t SamplesPerFrame() const noexcept override { return samplesPerFrame; }
	size_t MaxFrameBytes() const noexcept override { return maxFrameBytes; }
	size_t FramesPerPacket(size_t) const noexcept override { return 1; }

	HRESULT Encode(const uint8_t* pcm, uint8_t* out, size_t capacity, size_t& written) noexcept override
	{
		written = 0;
		const int call = calls++;
		const auto* samples = reinterpret_cast<const int16_t*>(pcm);
		blocks.emplace_back(samples, samples + static_cast<size_t>(samplesPerFrame) * channels);
		if (failOnCall >= 0 && call == failOnCall) {
			return E_FAIL;
		}
		if (primingFrames > 0) {
			--primingFrames;
			return S_OK;
		}
		if (capacity < frameBytes) {
			return E_FAIL;
		}
		if (outputDelay > 0) {
			delayed.push_back(frameBytes);
			if (delayed.size() <= static_cast<size_t>(outputDelay)) {
				return S_OK;
			}
		}
		const size_t bytes = outputDelay > 0 ? delayed.front() : frameBytes;
		if (outputDelay > 0) {
			delayed.pop_front();
		}
		for (size_t i = 0; i < bytes; ++i) {
			out[i] = static_cast<uint8_t>(0xA0 + (i & 0x1F));
		}
		written = bytes;
		return S_OK;
	}

	size_t BuildMediaPayload(const uint8_t* frames, const size_t* frameSizes, size_t frameCount, uint8_t* out,
							 size_t capacity) noexcept override
	{
		if (failPayload) {
			return 0;
		}
		size_t total = latmOverhead;
		for (size_t i = 0; i < frameCount; ++i) {
			total += frameSizes[i];
		}
		if (total > capacity) {
			return 0;
		}
		std::memset(out, 0x7F, latmOverhead);
		size_t offset = latmOverhead;
		for (size_t i = 0; i < frameCount; ++i) {
			std::memcpy(out + offset, frames, frameSizes[i]);
			frames += frameSizes[i];
			offset += frameSizes[i];
		}
		return total;
	}
};

constexpr uint32_t kStereoBytesPerSample = 4;
constexpr uint32_t kBlockBytes = Ioctl::kAacSamplesPerFrame * kStereoBytesPerSample;

std::unique_ptr<FakeEncoder> MakeEncoder()
{
	return std::make_unique<FakeEncoder>();
}

void WritePcm(TestRing& ring, int16_t firstSample, uint32_t samples)
{
	std::vector<int16_t> pcm(static_cast<size_t>(samples) * 2);
	for (size_t i = 0; i < pcm.size(); ++i) {
		pcm[i] = static_cast<int16_t>(firstSample + static_cast<int16_t>(i));
	}
	REQUIRE(ring.view.Write(pcm.data(), static_cast<uint32_t>(pcm.size() * sizeof(int16_t))));
}

} // namespace

TEST(AacStream_TargetIncludesPreroll)
{
	TestRing pcm(64 * 1024);
	auto encoder = MakeEncoder();
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 1000));

	// 60 ms of 44.1 kHz = 2646 samples.
	CHECK_EQ(stream.TargetSamples(1000), uint64_t{2646});
	CHECK_EQ(stream.TargetSamples(0), uint64_t{2646}); // clock behind start
	CHECK_EQ(stream.TargetSamples(101000), uint64_t{2646 + 4410});
	CHECK_EQ(stream.TargetSamples(1001000), uint64_t{2646 + 44100});
}

TEST(AacStream_PacingLeadComesFromParams)
{
	TestRing pcm(64 * 1024);
	auto encoder = MakeEncoder();
	AacStreamEncoder stream;
	AacStreamParams params;
	params.prerollMs = Ioctl::kMinPrerollMs; // 20 ms of 44.1 kHz = 882 samples
	REQUIRE(stream.Start(std::move(encoder), params, 1000));

	CHECK_EQ(stream.TargetSamples(1000), uint64_t{882});
	CHECK_EQ(stream.TargetSamples(1001000), uint64_t{882 + 44100});
}

TEST(AacStream_StartKeepsBufferedPcm)
{
	TestRing pcm(64 * 1024);
	WritePcm(pcm, 1, 512);
	const uint32_t buffered = pcm.view.ReadableBytes();
	REQUIRE(buffered > 0);

	// Which buffered PCM is still playback is the driver's call (it drops only what predates the
	// stream), so starting leaves the ring alone and the first records carry this audio.
	auto encoder = MakeEncoder();
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 0));
	CHECK_EQ(pcm.view.ReadableBytes(), buffered);
}

TEST(AacStream_StartRejectsUnusableEncoder)
{
	TestRing pcm(64 * 1024);
	AacStreamEncoder stream;

	CHECK(!stream.Start(nullptr, AacStreamParams{}, 0));

	auto wrongRate = MakeEncoder();
	wrongRate->sampleRate = 48000;
	CHECK(!stream.Start(std::move(wrongRate), AacStreamParams{}, 0));

	auto wrongChannels = MakeEncoder();
	wrongChannels->channels = 1;
	CHECK(!stream.Start(std::move(wrongChannels), AacStreamParams{}, 0));

	auto noCapacity = MakeEncoder();
	noCapacity->maxFrameBytes = 0;
	CHECK(!stream.Start(std::move(noCapacity), AacStreamParams{}, 0));
	CHECK(!stream.Active());
}

TEST(AacStream_StartAcceptsWorstCaseCapacity)
{
	TestRing pcm(64 * 1024);
	TestRing frames(64 * 1024);

	// A real stereo AAC encoder declares the ISO 14496-3 bound, which is larger
	// than one media payload; each frame it actually emits is smaller.
	auto encoder = MakeEncoder();
	encoder->maxFrameBytes = 768 * 2;
	encoder->frameBytes = 557;
	FakeEncoder* fake = encoder.get();

	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 0));
	WritePcm(pcm, 0, 4096);
	REQUIRE(stream.Pump(100000, pcm.view, frames.view, 8));

	// 7056 samples are due but the sink holds only what is buffered: the stream starts at the
	// 4096 buffered samples, four whole blocks, instead of sending the rest as silence first.
	CHECK_EQ(stream.Stats().records, uint64_t{4});
	CHECK_EQ(stream.Stats().encodeErrors, uint64_t{0});
	CHECK_EQ(fake->calls, 4);
}

TEST(AacStream_RealEncoderStartsAndProducesRecords)
{
	TestRing pcm(64 * 1024);
	TestRing frames(64 * 1024);

	Aac::Params config;
	config.sampleRate = 44100;
	config.channels = 2;
	config.bitrate = 192000;
	config.objectType = Aac::kObjectMpeg2Lc;

	uint8_t ie[Aac::kIeLength] = {};
	Aac::WriteIe(config, ie);

	A2dpCodecConfig codecConfig;
	codecConfig.codec = CodecType::Aac;
	codecConfig.ieLength = Aac::kIeLength;
	std::memcpy(codecConfig.ie, ie, sizeof(ie));

	AacCodec codec;
	std::unique_ptr<IA2dpEncoder> encoder;
	REQUIRE(SUCCEEDED(codec.CreateEncoder(codecConfig, encoder)));
	// The regression this test covers: the real stereo encoder declares the
	// ISO 14496-3 worst-case capacity, larger than the payload most sinks grant.
	CHECK(encoder->MaxFrameBytes() > Ioctl::kMediaAssumedMtu - Rtp::kHeaderSize);

	AacStreamParams params;
	params.sampleRate = config.sampleRate;
	params.channels = config.channels;
	params.bitrate = config.bitrate;
	params.objectType = config.objectType;

	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), params, 0));
	WritePcm(pcm, 0, 8192);
	REQUIRE(stream.Pump(100000, pcm.view, frames.view, 8));

	CHECK(stream.Stats().records > 0);
	CHECK_EQ(stream.Stats().encodeErrors, uint64_t{0});
}

TEST(AacStream_OversizeFrameIsDroppedAsASkip)
{
	TestRing pcm(64 * 1024);
	TestRing frames(64 * 1024);

	// A frame larger than the media payload is lost alone: the stream goes on, and the next
	// record skips the block it stood for. A real AAC frame cannot outgrow the largest payload,
	// so the fake declares a capacity beyond it.
	auto encoder = MakeEncoder();
	encoder->maxFrameBytes = Ioctl::kMaxFramePayload + 1;
	encoder->frameBytes = Ioctl::kMaxFramePayload + 1;
	encoder->latmOverhead = 0;
	FakeEncoder* const fake = encoder.get();

	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 0));
	WritePcm(pcm, 0, 4096);
	REQUIRE(stream.Pump(0, pcm.view, frames.view, 1));
	CHECK_EQ(stream.Stats().oversizeFrames, uint64_t{1});
	CHECK_EQ(stream.Stats().records, uint64_t{0});
	CHECK_EQ(stream.Stats().encodeErrors, uint64_t{0});

	// The default lead makes a second block due at the same instant, so no clock jump adds to
	// the skip.
	fake->frameBytes = 100;
	REQUIRE(stream.Pump(0, pcm.view, frames.view, 1));
	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	REQUIRE(FrameRecord::Read(frames.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	CHECK_EQ(record.skippedSamples, uint32_t{Ioctl::kAacSamplesPerFrame});
	CHECK_EQ(record.flags, Ioctl::kFrameFlagDiscontinuity);
}

// The preroll is silence in front of the PCM buffered at start, never padding behind it: the
// buffered audio has to run straight into the live audio that follows.
TEST(AacStream_PumpPutsThePrerollInFrontOfBufferedPcm)
{
	TestRing pcm(64 * 1024);
	TestRing frames(64 * 1024);

	auto encoder = MakeEncoder();
	FakeEncoder* fake = encoder.get();
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 5000));
	WritePcm(pcm, 1, 2048);

	// 2646 samples are due: 598 of lead, then the 2048 buffered. Two blocks are whole; the third
	// would be 598 samples of audio and the rest silence, so it waits for its PCM instead.
	REQUIRE(stream.Pump(5000, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().records, uint64_t{2});
	CHECK_EQ(stream.Stats().samples, uint64_t{2 * Ioctl::kAacSamplesPerFrame});
	CHECK_EQ(stream.Stats().silenceSamples, uint64_t{0});
	CHECK_EQ(stream.Stats().pcmBytes, uint64_t{(2048 - 598) * kStereoBytesPerSample});
	CHECK_EQ(fake->calls, 2);
	REQUIRE(fake->blocks.size() == size_t{2});
	CHECK_EQ(fake->blocks[0][0], int16_t{0});
	CHECK_EQ(fake->blocks[0][597 * 2 + 1], int16_t{0});
	CHECK_EQ(fake->blocks[0][598 * 2], int16_t{1});
	CHECK_EQ(fake->blocks[1][0], int16_t{1 + (1024 - 598) * 2});

	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	REQUIRE(FrameRecord::Read(frames.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	CHECK_EQ(record.samples, Ioctl::kAacSamplesPerFrame);
	CHECK_EQ(record.silenceSamples, uint32_t{0});
	CHECK_EQ(record.flags, Ioctl::kFrameFlagDiscontinuity);
	CHECK_EQ(record.payloadLength, static_cast<uint32_t>(fake->frameBytes + fake->latmOverhead));
	CHECK_EQ(record.payload[0], uint8_t{0x7F});
	REQUIRE(FrameRecord::Read(frames.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	CHECK_EQ(record.flags, uint32_t{0});
}

TEST(AacStream_DoesNotOutrunTheClock)
{
	TestRing pcm(64 * 1024);
	TestRing frames(64 * 1024);

	auto encoder = MakeEncoder();
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 0));
	WritePcm(pcm, 0, 4096);
	REQUIRE(stream.Pump(0, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().records, uint64_t{3});

	REQUIRE(stream.Pump(0, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().records, uint64_t{3});

	// 10 ms later one more frame is due.
	REQUIRE(stream.Pump(10000, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().records, uint64_t{4});
}

TEST(AacStream_PartialTickStillEncodesAWholeBlock)
{
	TestRing pcm(64 * 1024);
	TestRing frames(64 * 1024);

	auto encoder = MakeEncoder();
	FakeEncoder* fake = encoder.get();
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 0));
	WritePcm(pcm, 0, 8192);

	// Consume the preroll first, then let one 10 ms tick make 441 samples due. A record
	// still covers 1024 samples of real PCM: filling the other 583 with silence would
	// put a gap inside every block at the tick rate.
	REQUIRE(stream.Pump(0, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().records, uint64_t{3});
	REQUIRE(stream.Pump(10000, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().records, uint64_t{4});
	CHECK_EQ(stream.Stats().pcmBytes, uint64_t{4 * kBlockBytes});
	CHECK_EQ(stream.Stats().silenceSamples, uint64_t{0});
	REQUIRE(fake->blocks.size() == size_t{4});
	CHECK_EQ(fake->blocks[3][0], int16_t{3 * Ioctl::kAacSamplesPerFrame * 2});
	CHECK(fake->blocks[3][441] != int16_t{0});
}

TEST(AacStream_HonoursRecordLimit)
{
	TestRing pcm(64 * 1024);
	TestRing frames(64 * 1024);

	auto encoder = MakeEncoder();
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 0));
	WritePcm(pcm, 0, 8192);
	REQUIRE(stream.Pump(1000000, pcm.view, frames.view, 2));
	CHECK_EQ(stream.Stats().records, uint64_t{2});
	REQUIRE(stream.Pump(1000000, pcm.view, frames.view, 3));
	CHECK_EQ(stream.Stats().records, uint64_t{5});
}

// A block whose PCM is late waits for it; only once it is a block plus the copy slack overdue is
// its PCM missing, and then the shortfall is zero-filled and reported as the record's silence.
TEST(AacStream_PadsABlockOnlyOnceItsPcmIsMissing)
{
	TestRing pcm(64 * 1024);
	TestRing frames(64 * 1024);

	auto encoder = MakeEncoder();
	FakeEncoder* fake = encoder.get();
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 0));
	WritePcm(pcm, 1234, Ioctl::kAacSamplesPerFrame);

	// 2646 due: 1622 of lead and the 1024 buffered fill two blocks; 598 samples of PCM remain.
	REQUIRE(stream.Pump(0, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().records, uint64_t{2});
	// 20 ms later 1480 samples are due, still less than a block plus 20 ms of slack: wait.
	REQUIRE(stream.Pump(20000, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().records, uint64_t{2});
	CHECK_EQ(stream.Stats().silenceSamples, uint64_t{0});
	// At 30 ms 1921 are due: the PCM is missing, so the block is sent with a silent tail.
	REQUIRE(stream.Pump(30000, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().records, uint64_t{3});
	CHECK_EQ(stream.Stats().silenceSamples, uint64_t{1024 - 598});
	REQUIRE(fake->blocks.size() == size_t{3});
	CHECK(fake->blocks[2][0] != int16_t{0});
	CHECK_EQ(fake->blocks[2][598 * 2], int16_t{0});

	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	REQUIRE(FrameRecord::Read(frames.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	REQUIRE(FrameRecord::Read(frames.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	REQUIRE(FrameRecord::Read(frames.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	CHECK_EQ(record.silenceSamples, uint32_t{1024 - 598});
}

// After a service stall the driver keeps only the lead of the PCM it buffered. The stream picks up
// at that lead instead of encoding the gap as silence - which would reach the sink as a burst it
// then plays late for the rest of the stream - and the next record carries the skip so the
// driver moves the RTP timestamp past the gap.
TEST(AacStream_RestartsTheLeadAfterAStall)
{
	TestRing pcm(256 * 1024);
	TestRing frames(64 * 1024);

	auto encoder = MakeEncoder();
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 0));
	// The 60 ms lead is buffered: two whole blocks go out and 598 samples wait for the rest.
	WritePcm(pcm, 0, 2646);
	REQUIRE(stream.Pump(0, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().records, uint64_t{2});

	// 500 ms later: the endpoint rendered 22050 samples and the driver trimmed the ring to the lead.
	WritePcm(pcm, 0, 22050);
	constexpr uint32_t kDropped = 598 + 22050 - 2646;
	REQUIRE(pcm.view.Discard(kDropped * kStereoBytesPerSample) == kDropped * kStereoBytesPerSample);
	REQUIRE(stream.Pump(500000, pcm.view, frames.view, 8));

	// Only the lead that is left is encoded: no block of silence follows it.
	CHECK_EQ(stream.Stats().records, uint64_t{4});
	CHECK_EQ(stream.Stats().silenceSamples, uint64_t{0});

	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	REQUIRE(FrameRecord::Read(frames.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	REQUIRE(FrameRecord::Read(frames.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	CHECK_EQ(record.skippedSamples, uint32_t{0});
	REQUIRE(FrameRecord::Read(frames.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	CHECK_EQ(record.skippedSamples, kDropped);
	REQUIRE(FrameRecord::Read(frames.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	CHECK_EQ(record.skippedSamples, uint32_t{0});
}

// The encoder can take a while to come up after the stream starts. Its first pump then finds the
// clock past the lead: it starts at the lead like any restart, rather than sending the time it
// took as silence in front of the audio.
TEST(AacStream_SlowStartBeginsAtTheLead)
{
	TestRing pcm(256 * 1024);
	TestRing frames(64 * 1024);

	auto encoder = MakeEncoder();
	FakeEncoder* fake = encoder.get();
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 0));
	WritePcm(pcm, 1, 2646);
	REQUIRE(stream.Pump(300000, pcm.view, frames.view, 8));

	CHECK_EQ(stream.Stats().records, uint64_t{2});
	CHECK_EQ(stream.Stats().silenceSamples, uint64_t{0});
	REQUIRE(fake->blocks.size() == size_t{2});
	CHECK_EQ(fake->blocks[0][0], int16_t{1});
	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	REQUIRE(FrameRecord::Read(frames.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	CHECK_EQ(record.skippedSamples, uint32_t{13230});
}

TEST(AacStream_PrimingProducesNoRecords)
{
	TestRing pcm(64 * 1024);
	TestRing frames(64 * 1024);

	auto encoder = MakeEncoder();
	encoder->primingFrames = 2;
	FakeEncoder* fake = encoder.get();
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 0));
	WritePcm(pcm, 0, 4096);

	REQUIRE(stream.Pump(0, pcm.view, frames.view, 8));
	CHECK_EQ(fake->calls, 3);
	CHECK_EQ(stream.Stats().primed, uint64_t{2});
	CHECK_EQ(stream.Stats().records, uint64_t{1});
	// Primed blocks still consume PCM, so the clock stays satisfied.
	REQUIRE(stream.Pump(0, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().records, uint64_t{1});
}

TEST(AacStream_FullFrameRingDropsAndFlagsDiscontinuity)
{
	TestRing pcm(64 * 1024);
	TestRing frames(256); // holds two records of 12 + 103 bytes

	auto encoder = MakeEncoder();
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 0));
	WritePcm(pcm, 0, 8192);
	REQUIRE(stream.Pump(100000, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().records, uint64_t{2});
	CHECK_EQ(stream.Stats().droppedRecords, uint64_t{5});

	// Drain the ring and pump once more: the new record restarts the sequence.
	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	while (FrameRecord::Read(frames.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record) {
	}
	REQUIRE(stream.Pump(200000, pcm.view, frames.view, 1));
	REQUIRE(FrameRecord::Read(frames.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	CHECK_EQ(record.flags, Ioctl::kFrameFlagDiscontinuity);
}

TEST(AacStream_EncodeFailureIsFatal)
{
	TestRing pcm(64 * 1024);
	TestRing frames(64 * 1024);

	auto encoder = MakeEncoder();
	encoder->failOnCall = 0;
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 0));
	CHECK(!stream.Pump(0, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().encodeErrors, uint64_t{1});
	CHECK_EQ(stream.Stats().records, uint64_t{0});
}

TEST(AacStream_PayloadFailureIsFatal)
{
	TestRing pcm(64 * 1024);
	TestRing frames(64 * 1024);

	auto encoder = MakeEncoder();
	encoder->failPayload = true;
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 0));
	CHECK(!stream.Pump(0, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().encodeErrors, uint64_t{1});
}

TEST(AacStream_StopStopsEncoding)
{
	TestRing pcm(64 * 1024);
	TestRing frames(64 * 1024);

	auto encoder = MakeEncoder();
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 0));
	WritePcm(pcm, 0, 4096);
	REQUIRE(stream.Pump(0, pcm.view, frames.view, 8));
	const uint64_t records = stream.Stats().records;

	stream.Stop();
	CHECK(!stream.Active());
	REQUIRE(stream.Pump(1000000, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().records, records);
}

TEST(AacStream_ConvertsPacked24RingToEncoderInput)
{
	TestRing pcm(64 * 1024);
	TestRing frames(64 * 1024);

	auto encoder = MakeEncoder();
	FakeEncoder* fake = encoder.get();
	AacStreamParams params;
	params.bitsPerSample = 24;
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), params, 0));

	// Two blocks of packed 24-bit stereo: the top 16 bits are the AAC input, and the low byte
	// of Windows' left-justified word is not carried.
	for (uint32_t frame = 0; frame < 2 * Ioctl::kAacSamplesPerFrame; ++frame) {
		const uint8_t samples[6] = {0x56, 0x34, 0x12, 0x9A, 0x78, 0x56};
		REQUIRE(pcm.view.Write(samples, sizeof(samples)));
	}

	REQUIRE(stream.Pump(0, pcm.view, frames.view, 8));
	// 60 ms of preroll asks for 2646 samples: 598 of lead in front of the 2048 buffered make two
	// whole blocks, and the rest waits for the PCM that follows it.
	REQUIRE(fake->blocks.size() == size_t{2});
	CHECK_EQ(stream.Stats().pcmBytes, uint64_t{(2 * Ioctl::kAacSamplesPerFrame - 598) * 6});
	CHECK_EQ(stream.Stats().silenceSamples, uint64_t{0});
	CHECK_EQ(fake->blocks[0][598 * 2], int16_t{0x1234});     // 0x56 rounds down
	CHECK_EQ(fake->blocks[0][598 * 2 + 1], int16_t{0x5679}); // 0x9A rounds up
}

// The Media Foundation AAC encoder holds two access units: block 0's unit leaves only when
// block 2 is fed. The record that carries it must report block 0's timing, not the silent tail
// block 2 was padded with when it came out.
TEST(AacStream_RecordTimingFollowsTheDelayedAccessUnit)
{
	TestRing pcm(64 * 1024);
	TestRing frames(64 * 1024);

	auto encoder = MakeEncoder();
	encoder->outputDelay = 2;
	AacStreamEncoder stream;
	REQUIRE(stream.Start(std::move(encoder), AacStreamParams{}, 0));
	WritePcm(pcm, 1234, Ioctl::kAacSamplesPerFrame);

	// Two blocks of clock and its lead are due; both are encoded into the delay.
	REQUIRE(stream.Pump(0, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().records, uint64_t{0});
	// At 30 ms the third block is missing its PCM and is padded, which releases block 0's unit.
	REQUIRE(stream.Pump(30000, pcm.view, frames.view, 8));
	CHECK_EQ(stream.Stats().records, uint64_t{1});
	CHECK_EQ(stream.Stats().silenceSamples, uint64_t{426});

	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	REQUIRE(FrameRecord::Read(frames.view, storage, sizeof(storage), record) ==
			FrameRecord::ReadResult::Record);
	CHECK_EQ(record.samples, Ioctl::kAacSamplesPerFrame);
	CHECK_EQ(record.silenceSamples, uint32_t{0});
	CHECK_EQ(record.skippedSamples, uint32_t{0});
}
