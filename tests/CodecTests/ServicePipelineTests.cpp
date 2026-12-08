#include "TestFramework.h"

#include <OpenA2dp/AacCodec.h>
#include <OpenA2dp/AacStreamEncoder.h>
#include <OpenA2dp/Aptx.h>
#include <OpenA2dp/AptxCodec.h>
#include <OpenA2dp/AptxHd.h>
#include <OpenA2dp/AptxHdCodec.h>
#include <OpenA2dp/AptxHdStreamEncoder.h>
#include <OpenA2dp/AptxStreamEncoder.h>
#include <OpenA2dp/FrameRecord.h>
#include <OpenA2dp/LdacCodec.h>
#include <OpenA2dp/LdacStreamEncoder.h>
#include <OpenA2dp/Rtp.h>

#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

using namespace OpenA2dp;

// Simulated service -> driver path. The stream encoders run on a 10 ms media clock fed from a
// PCM ring, their records are consumed with the same timestamp accounting as
// BuildServicePacket, and the resulting RTP packets are checked as the sink's timeline: every
// packet starts where the previous one ended, plus the clock skip it carries.

namespace {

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

struct Packet {
	uint16_t sequence = 0;
	uint32_t timestamp = 0;
	uint32_t samples = 0;
	uint32_t skipped = 0;
	uint32_t silence = 0;
	uint32_t payloadBytes = 0;
	uint32_t flags = 0;
};

struct Timeline {
	std::vector<Packet> packets;
	uint16_t sequence = 0;
	uint32_t timestamp = 0; // where the next packet starts, after applying its skip
	uint64_t samples = 0;
	uint64_t skipped = 0;
	uint64_t silence = 0;
};

// Stereo tone, 16-bit or packed 24-bit, as the endpoint writes it.
void FeedPcm(TestRing& ring, uint32_t frames, uint32_t rate, bool wide, uint32_t& phase)
{
	std::vector<uint8_t> bytes(static_cast<size_t>(frames) * (wide ? 6u : 4u));
	uint8_t* out = bytes.data();
	for (uint32_t i = 0; i < frames; ++i) {
		const double angle = 2.0 * 3.14159265358979323846 * 440.0 * phase / rate;
		const int16_t left = static_cast<int16_t>(std::sin(angle) * 12000.0);
		const int16_t right = static_cast<int16_t>(std::cos(angle) * 9000.0);
		++phase;
		if (wide) {
			// The same 16-bit values left-justified in packed 24-bit samples: the low byte is
			// zero and the sample's high byte is the sign-extended eighth bit.
			for (const int16_t sample : {left, right}) {
				const uint32_t word = static_cast<uint32_t>(static_cast<uint16_t>(sample)) << 8;
				out[0] = static_cast<uint8_t>(word);
				out[1] = static_cast<uint8_t>(word >> 8);
				out[2] = static_cast<uint8_t>(word >> 16);
				out += 3;
			}
		} else {
			const int16_t samples[2] = {left, right};
			std::memcpy(out, samples, sizeof(samples));
			out += sizeof(samples);
		}
	}
	REQUIRE(ring.view.Write(bytes.data(), static_cast<uint32_t>(bytes.size())));
}

// Consumes every complete record like BuildServicePacket: the skip moves the clock before the
// header, the record's samples move it once the packet is accepted. A packet is one record.
void Drain(TestRing& frames, Timeline& timeline)
{
	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	uint8_t packet[Ioctl::kMediaMaxMtu];
	FrameRecord::Record record;
	while (FrameRecord::Read(frames.view, storage, sizeof(storage), record) ==
		   FrameRecord::ReadResult::Record) {
		CHECK(record.samples > 0);
		CHECK(record.samples <= 4096);
		CHECK(record.silenceSamples <= record.samples);
		CHECK(record.payloadLength > 0);
		CHECK(record.payloadLength <= Ioctl::kMaxFramePayload);

		timeline.timestamp += record.skippedSamples;

		Rtp::Header header = {};
		header.sequence = timeline.sequence;
		header.timestamp = timeline.timestamp;
		header.ssrc = 1;
		header.payloadType = Rtp::kDynamicPayloadType;
		const size_t headerBytes = Rtp::Write(header, packet, sizeof(packet));
		REQUIRE(headerBytes == Rtp::kHeaderSize);
		REQUIRE(headerBytes + record.payloadLength <= sizeof(packet));
		std::memcpy(packet + headerBytes, record.payload, record.payloadLength);
		CHECK(headerBytes + record.payloadLength <= Ioctl::kMediaMaxMtu);

		Packet info;
		info.sequence = header.sequence;
		info.timestamp = header.timestamp;
		info.samples = record.samples;
		info.skipped = record.skippedSamples;
		info.silence = record.silenceSamples;
		info.payloadBytes = record.payloadLength;
		info.flags = record.flags;
		timeline.packets.push_back(info);

		++timeline.sequence;
		timeline.timestamp += record.samples;
		timeline.samples += record.samples;
		timeline.skipped += record.skippedSamples;
		timeline.silence += record.silenceSamples;
	}
}

// Runs the service the way WAIT_EVENT does: one pump per 10 ms tick, with the audio copy feeding
// the same interval. The ring starts with the preroll plus two ticks, so a healthy stream never
// finds its PCM missing.
template <typename Stream>
void RunStream(Stream& stream, uint32_t rate, uint32_t ticks, bool wide, TestRing& pcm,
			   TestRing& frames, Timeline& timeline, uint32_t& phase, size_t maxRecords = 8)
{
	const uint32_t tickSamples = rate / 100;
	const uint32_t preroll = rate * Ioctl::EffectivePrerollMs(0) / 1000;
	FeedPcm(pcm, preroll + 2 * tickSamples, rate, wide, phase);
	CHECK(stream.Pump(0, pcm.view, frames.view, maxRecords));
	Drain(frames, timeline);
	for (uint32_t tick = 1; tick <= ticks; ++tick) {
		FeedPcm(pcm, tickSamples, rate, wide, phase);
		CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, maxRecords));
		Drain(frames, timeline);
	}
}

// The sink's view: packets tile the timeline without gaps or overlaps, and the encoded timeline
// stays within a codec delay of the service clock.
void CheckTimeline(const Timeline& timeline, uint64_t target, uint64_t tolerance)
{
	REQUIRE(!timeline.packets.empty());
	uint32_t expected = 0;
	for (size_t i = 0; i < timeline.packets.size(); ++i) {
		const Packet& packet = timeline.packets[i];
		expected += packet.skipped;
		CHECK_EQ(packet.timestamp, expected);
		expected += packet.samples;
		CHECK_EQ(packet.sequence, static_cast<uint16_t>(i));
		CHECK(packet.samples > 0);
		CHECK(packet.silence <= packet.samples);
		CHECK(packet.payloadBytes > 0);
		CHECK(packet.payloadBytes <= Ioctl::kMaxFramePayload);
		CHECK(packet.payloadBytes + Rtp::kHeaderSize <= Ioctl::kMediaMaxMtu);
		CHECK_EQ(packet.flags,
				 i == 0 ? static_cast<uint32_t>(Ioctl::kFrameFlagDiscontinuity) : 0u);
	}

	// The service encodes whole units, so it may run one unit past the clock; the encoder may
	// also still hold one or two units. Both ends have to stay inside that band.
	const uint64_t sent = timeline.samples + timeline.skipped;
	CHECK(sent <= target + tolerance);
	CHECK(sent + tolerance >= target);
}

std::unique_ptr<IA2dpEncoder> MakeAacEncoder(uint32_t rate = 44100)
{
	Aac::Params params;
	params.sampleRate = rate;
	params.channels = 2;
	params.bitrate = 192000;
	params.objectType = Aac::kObjectMpeg4Lc;

	uint8_t ie[Aac::kIeLength] = {};
	Aac::WriteIe(params, ie);

	A2dpCodecConfig config = {};
	config.codec = CodecType::Aac;
	config.ieLength = static_cast<uint8_t>(sizeof(ie));
	std::memcpy(config.ie, ie, sizeof(ie));

	AacCodec codec;
	std::unique_ptr<IA2dpEncoder> encoder;
	if (FAILED(codec.CreateEncoder(config, encoder))) {
		return nullptr;
	}
	return encoder;
}

std::unique_ptr<IA2dpEncoder> MakeAptxEncoder(uint8_t rate = Aptx::kSampleRate44100)
{
	uint8_t ie[Aptx::kIeLength] = {};
	Aptx::WriteIe(rate, ie);

	A2dpCodecConfig config = {};
	config.codec = CodecType::Vendor;
	config.ieLength = static_cast<uint8_t>(sizeof(ie));
	std::memcpy(config.ie, ie, sizeof(ie));

	AptxCodec codec;
	std::unique_ptr<IA2dpEncoder> encoder;
	if (FAILED(codec.CreateEncoder(config, encoder))) {
		return nullptr;
	}
	return encoder;
}

std::unique_ptr<IA2dpEncoder> MakeAptxHdEncoder()
{
	uint8_t ie[AptxHd::kIeLength] = {};
	AptxHd::WriteIe(AptxHd::kSampleRate44100, ie);

	A2dpCodecConfig config = {};
	config.codec = CodecType::Vendor;
	config.ieLength = static_cast<uint8_t>(sizeof(ie));
	std::memcpy(config.ie, ie, sizeof(ie));

	AptxHdCodec codec;
	std::unique_ptr<IA2dpEncoder> encoder;
	if (FAILED(codec.CreateEncoder(config, encoder))) {
		return nullptr;
	}
	return encoder;
}

std::unique_ptr<IA2dpEncoder> MakeLdacEncoder(uint8_t quality)
{
	uint8_t ie[Ldac::kIeLength] = {};
	Ldac::WriteIe(Ldac::kSampleRate44100, Ldac::kChannelStereo, ie);

	A2dpCodecConfig config = {};
	config.codec = CodecType::Vendor;
	config.ieLength = static_cast<uint8_t>(sizeof(ie));
	std::memcpy(config.ie, ie, sizeof(ie));

	LdacCodec codec(quality);
	std::unique_ptr<IA2dpEncoder> encoder;
	if (FAILED(codec.CreateEncoder(config, encoder))) {
		return nullptr;
	}
	return encoder;
}

} // namespace

TEST(ServicePipeline_AacTimelineIsContiguous)
{
	TestRing pcm(256 * 1024);
	TestRing frames(256 * 1024);
	uint32_t phase = 0;

	AacStreamParams params;
	params.bitrate = 192000;
	params.objectType = Aac::kObjectMpeg4Lc;
	AacStreamEncoder stream;
	REQUIRE(stream.Start(MakeAacEncoder(), params, 0));

	Timeline timeline;
	RunStream(stream, 44100, 100, false, pcm, frames, timeline, phase);
	// The encoder holds two access units, so the records trail the clock by that much.
	CheckTimeline(timeline, stream.TargetSamples(1000000), 3 * Ioctl::kAacSamplesPerFrame);

	for (const Packet& packet : timeline.packets) {
		CHECK_EQ(packet.samples, static_cast<uint32_t>(Ioctl::kAacSamplesPerFrame));
		CHECK_EQ(packet.silence, uint32_t{0});
	}
}

TEST(ServicePipeline_AptxTimelineIsContiguous)
{
	TestRing pcm(256 * 1024);
	TestRing frames(256 * 1024);
	uint32_t phase = 0;

	AptxStreamParams params;
	params.sampleRate = 44100;
	params.recordMs = Aptx::RecordMs(44100);
	AptxStreamEncoder stream;
	REQUIRE(stream.Start(MakeAptxEncoder(), params, 0));

	Timeline timeline;
	RunStream(stream, 44100, 100, false, pcm, frames, timeline, phase);
	CheckTimeline(timeline, stream.TargetSamples(1000000), 1024);

	// Fifteen-millisecond records at 44.1 kHz: 165 or 166 frames, with the remainder carried, and
	// every one fits a 2-DH5 packet, which carries aptX with no RTP header.
	for (const Packet& packet : timeline.packets) {
		CHECK(packet.samples >= 660 && packet.samples <= 664);
		CHECK_EQ(packet.samples % 4, uint32_t{0});
		CHECK_EQ(packet.payloadBytes, packet.samples); // four bytes per four samples
		CHECK(packet.payloadBytes <= 679u); // one 2-DH5 packet
		CHECK_EQ(packet.silence, uint32_t{0});
	}
}

TEST(ServicePipeline_AptxHdTimelineIsContiguous)
{
	TestRing pcm(256 * 1024);
	TestRing frames(256 * 1024);
	uint32_t phase = 0;

	AptxHdStreamParams params;
	params.sampleRate = 44100;
	AptxHdStreamEncoder stream;
	REQUIRE(stream.Start(MakeAptxHdEncoder(), params, 0));

	Timeline timeline;
	RunStream(stream, 44100, 100, true, pcm, frames, timeline, phase);
	CheckTimeline(timeline, stream.TargetSamples(1000000), 1024);

	for (const Packet& packet : timeline.packets) {
		CHECK(packet.samples >= 440 && packet.samples <= 444);
		CHECK_EQ(packet.samples % 4, uint32_t{0});
		CHECK_EQ(packet.payloadBytes, packet.samples * 6 / 4); // six bytes per four samples
		CHECK_EQ(packet.silence, uint32_t{0});
	}
}

TEST(ServicePipeline_LdacMobileTimelineIsContiguous)
{
	TestRing pcm(256 * 1024);
	TestRing frames(256 * 1024);
	uint32_t phase = 0;

	LdacStreamParams params;
	params.sampleRate = 44100;
	params.quality = Ldac::kQualityMobile;
	LdacStreamEncoder stream;
	REQUIRE(stream.Start(MakeLdacEncoder(Ldac::kQualityMobile), params, 0));

	Timeline timeline;
	RunStream(stream, 44100, 100, false, pcm, frames, timeline, phase);
	// Mobile quality packs six frames, leaving up to five 128-sample units pending.
	CheckTimeline(timeline, stream.TargetSamples(1000000), 768);

	// Six frames is what the mobile fix restores; high quality would produce 256-sample records.
	for (const Packet& packet : timeline.packets) {
		CHECK_EQ(packet.samples, uint32_t{768});
		// The frame-count header, then six 110-byte frames.
		CHECK_EQ(packet.payloadBytes, static_cast<uint32_t>(Ldac::kMediaHeaderBytes + 660));
		CHECK_EQ(packet.silence, uint32_t{0});
	}
}

// Standard quality packs three frames per packet instead of mobile's six, so a record covers
// 384 samples. The record's timestamp still advances by exactly those samples; a regression that
// reused mobile's count would drift the sink's clock by 50%.
TEST(ServicePipeline_LdacStandardTimelineIsContiguous)
{
	TestRing pcm(256 * 1024);
	TestRing frames(256 * 1024);
	uint32_t phase = 0;

	LdacStreamParams params;
	params.sampleRate = 44100;
	params.quality = Ldac::kQualityStandard;
	LdacStreamEncoder stream;
	REQUIRE(stream.Start(MakeLdacEncoder(Ldac::kQualityStandard), params, 0));

	Timeline timeline;
	RunStream(stream, 44100, 100, false, pcm, frames, timeline, phase);
	// Up to five 128-sample units may still be pending in the encoder.
	CheckTimeline(timeline, stream.TargetSamples(1000000), 768);

	for (const Packet& packet : timeline.packets) {
		CHECK_EQ(packet.samples, uint32_t{384});
		CHECK(packet.payloadBytes > Ldac::kMediaHeaderBytes);
		CHECK(packet.payloadBytes <= Ldac::kMinPayloadBytes);
		CHECK_EQ(packet.silence, uint64_t{0});
	}
}

// High quality packs two frames: 256 samples a record, the shortest LDAC record. The service must
// still keep up with the 10 ms clock, which is nearly two records a tick at 44.1 kHz.
TEST(ServicePipeline_LdacHighTimelineIsContiguous)
{
	TestRing pcm(256 * 1024);
	TestRing frames(256 * 1024);
	uint32_t phase = 0;

	LdacStreamParams params;
	params.sampleRate = 44100;
	params.quality = Ldac::kQualityHigh;
	LdacStreamEncoder stream;
	REQUIRE(stream.Start(MakeLdacEncoder(Ldac::kQualityHigh), params, 0));

	Timeline timeline;
	RunStream(stream, 44100, 100, false, pcm, frames, timeline, phase);
	CheckTimeline(timeline, stream.TargetSamples(1000000), 768);

	for (const Packet& packet : timeline.packets) {
		CHECK_EQ(packet.samples, uint32_t{256});
		CHECK(packet.payloadBytes > Ldac::kMediaHeaderBytes);
		CHECK(packet.payloadBytes <= Ldac::kMinPayloadBytes);
		CHECK_EQ(packet.silence, uint64_t{0});
	}
}

// Windows pauses the endpoint while the stream keeps its place, then runs it again. The pause
// renders nothing, so its padding is not a gap; on the run the stream restarts its lead in front
// of the new audio, so the first audio is not padded and a copy that is a tick late afterwards
// still finds the sink's margin whole.
template <typename Stream>
void PauseAndResume(Stream& stream, uint32_t rate, TestRing& pcm, TestRing& frames, Timeline& timeline)
{
	uint32_t phase = 0;
	const uint32_t tickSamples = rate / 100;
	const uint32_t preroll = rate * Ioctl::EffectivePrerollMs(0) / 1000;
	FeedPcm(pcm, preroll + 2 * tickSamples, rate, false, phase);
	CHECK(stream.Pump(0, pcm.view, frames.view, 8));
	Drain(frames, timeline);
	uint32_t tick = 1;
	for (; tick <= 30; ++tick) {
		FeedPcm(pcm, tickSamples, rate, false, phase);
		CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
		Drain(frames, timeline);
	}

	stream.SetEndpointRunning(false);
	for (; tick <= 130; ++tick) {
		CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
		Drain(frames, timeline);
	}

	// The run edge reaches the service before the first copy of the new run does.
	stream.SetEndpointRunning(true);
	CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
	Drain(frames, timeline);
	for (++tick; tick <= 230; ++tick) {
		// One copy lands a tick late and catches up on the next.
		if (tick != 180) {
			FeedPcm(pcm, tick == 181 ? 2 * tickSamples : tickSamples, rate, false, phase);
		}
		CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
		Drain(frames, timeline);
	}

	CHECK_EQ(timeline.silence, uint64_t{0});
	CHECK_EQ(stream.Stats().silenceSamples, uint64_t{0});
	// The ring holds no more than a unit and a tick: the resume did not leave a backlog either.
	CHECK(pcm.view.ReadableBytes() / 4 <= 1024 + tickSamples);
}

TEST(ServicePipeline_AacResumeRestartsTheLead)
{
	TestRing pcm(256 * 1024);
	TestRing frames(256 * 1024);
	AacStreamParams params;
	params.bitrate = 192000;
	params.objectType = Aac::kObjectMpeg4Lc;
	AacStreamEncoder stream;
	REQUIRE(stream.Start(MakeAacEncoder(), params, 0));
	Timeline timeline;
	PauseAndResume(stream, 44100, pcm, frames, timeline);
}

TEST(ServicePipeline_AptxResumeRestartsTheLead)
{
	TestRing pcm(256 * 1024);
	TestRing frames(256 * 1024);
	AptxStreamParams params;
	params.sampleRate = 44100;
	params.recordMs = Aptx::RecordMs(44100);
	AptxStreamEncoder stream;
	REQUIRE(stream.Start(MakeAptxEncoder(), params, 0));
	Timeline timeline;
	PauseAndResume(stream, 44100, pcm, frames, timeline);
}

// LDAC keeps the same pause/resume contract with its 128-sample unit: a paused stream pads
// without counting a gap, and the run edge restarts the lead in front of the new audio instead of
// spending the sink's margin on the first blocks after the pause.
TEST(ServicePipeline_LdacResumeRestartsTheLead)
{
	TestRing pcm(256 * 1024);
	TestRing frames(256 * 1024);
	LdacStreamParams params;
	params.sampleRate = 44100;
	params.quality = Ldac::kQualityHigh;
	LdacStreamEncoder stream;
	REQUIRE(stream.Start(MakeLdacEncoder(Ldac::kQualityHigh), params, 0));
	Timeline timeline;
	PauseAndResume(stream, 44100, pcm, frames, timeline);
}

// The service is held off while the driver keeps producing PCM, then the driver trims the ring
// to the lead it still needs. The service must resume at that lead and carry the skipped clock
// into a record, so the sink's timestamp jumps past the gap instead of the gap becoming a burst
// of silence.
TEST(ServicePipeline_AacStallSkipsTheGap)
{
	TestRing pcm(512 * 1024);
	TestRing frames(256 * 1024);
	uint32_t phase = 0;
	constexpr uint32_t kRate = 44100;
	const uint32_t tickSamples = kRate / 100;
	const uint32_t preroll = kRate * Ioctl::EffectivePrerollMs(0) / 1000;

	AacStreamParams params;
	params.bitrate = 192000;
	params.objectType = Aac::kObjectMpeg4Lc;
	AacStreamEncoder stream;
	REQUIRE(stream.Start(MakeAacEncoder(), params, 0));

	Timeline timeline;
	FeedPcm(pcm, preroll + 2 * tickSamples, kRate, false, phase);
	CHECK(stream.Pump(0, pcm.view, frames.view, 8));
	Drain(frames, timeline);
	for (uint32_t tick = 1; tick <= 30; ++tick) {
		FeedPcm(pcm, tickSamples, kRate, false, phase);
		CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
		Drain(frames, timeline);
	}

	// 300 ms without a service wake; the driver keeps writing the audio it hears. The AAC
	// encoder holds two access units, so the first two records after the freeze are pre-stall
	// audio and only the third belongs to the block fed after the restart.
	const size_t beforeStall = timeline.packets.size();
	for (uint32_t tick = 31; tick <= 60; ++tick) {
		FeedPcm(pcm, tickSamples, kRate, false, phase);
	}
	const uint32_t keep = preroll * 2 * sizeof(int16_t);
	const uint32_t readable = pcm.view.ReadableBytes();
	REQUIRE(readable > keep);
	REQUIRE(pcm.view.Discard(readable - keep) == readable - keep);

	for (uint32_t tick = 61; tick <= 100; ++tick) {
		FeedPcm(pcm, tickSamples, kRate, false, phase);
		CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
		Drain(frames, timeline);
	}

	CheckTimeline(timeline, stream.TargetSamples(1000000), 3 * Ioctl::kAacSamplesPerFrame);
	CHECK(timeline.skipped >= kRate * 200 / 1000);
	CHECK(timeline.skipped <= kRate * 300 / 1000);
	CHECK_EQ(timeline.silence, uint64_t{0});

	// The skip belongs to the first block fed after the restart, whose unit comes out two
	// records later. Attaching it to whatever unit happens to be released first would move the
	// RTP clock past the gap at the wrong point in the stream.
	REQUIRE(timeline.packets.size() >= beforeStall + 3);
	CHECK_EQ(timeline.packets[beforeStall].skipped, uint32_t{0});
	CHECK_EQ(timeline.packets[beforeStall + 1].skipped, uint32_t{0});
	CHECK(timeline.packets[beforeStall + 2].skipped > 0);
}

// A hold-off too short for the restart, and a trim of the PCM ring: the copy drops audio the
// service's clock still counted on. The service has to skip that part on its clock, as the trim's
// own gap; otherwise the clock runs ahead of the ring by it and a later record pads it back as
// silence - a second gap for the one backlog. The rest of the trim was audio the ring held beyond
// the clock, which only shortens the latency.
TEST(ServicePipeline_AptxTrimSkipsTheClock)
{
	TestRing pcm(256 * 1024);
	TestRing frames(256 * 1024);
	uint32_t phase = 0;
	constexpr uint32_t kRate = 44100;
	constexpr uint32_t kFrameBytes = 2 * sizeof(int16_t);
	const uint32_t tickSamples = kRate / 100;
	const uint32_t preroll = kRate * Ioctl::EffectivePrerollMs(0) / 1000;

	AptxStreamParams params;
	params.sampleRate = kRate;
	params.recordMs = Aptx::RecordMs(kRate);
	AptxStreamEncoder stream;
	REQUIRE(stream.Start(MakeAptxEncoder(), params, 0));

	Timeline timeline;
	FeedPcm(pcm, preroll + 2 * tickSamples, kRate, false, phase);
	CHECK(stream.Pump(0, pcm.view, frames.view, 8));
	Drain(frames, timeline);
	for (uint32_t tick = 1; tick <= 30; ++tick) {
		FeedPcm(pcm, tickSamples, kRate, false, phase);
		CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
		Drain(frames, timeline);
	}
	const uint64_t skippedBefore = timeline.skipped;

	// 60 ms without a service wake, then the copy trims 30 ms of the oldest audio.
	for (uint32_t tick = 31; tick <= 36; ++tick) {
		FeedPcm(pcm, tickSamples, kRate, false, phase);
	}
	const uint32_t trimBytes = kRate * 30 / 1000 * kFrameBytes;
	REQUIRE(pcm.view.ReadableBytes() > trimBytes);
	const uint32_t trimmed = pcm.view.Discard(trimBytes) / kFrameBytes;
	REQUIRE(trimmed == kRate * 30 / 1000);

	for (uint32_t tick = 37; tick <= 100; ++tick) {
		FeedPcm(pcm, tickSamples, kRate, false, phase);
		CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
		Drain(frames, timeline);
	}

	CheckTimeline(timeline, stream.TargetSamples(1000000), 1024);
	const uint64_t skipped = timeline.skipped - skippedBefore;
	CHECK(skipped > 0);
	CHECK(skipped < static_cast<uint64_t>(trimmed));
	CHECK_EQ(timeline.silence, uint64_t{0});
	CHECK_EQ(stream.Stats().silenceSamples, uint64_t{0});
}

// The ring holds more audio than the clock asks for - a stream restarted with a shorter lead than
// the one the copy kept PCM for - and the copy trims it back to the lead. The clock had not reached
// that audio, so it must not skip it: the trim is what returns the stream to its lead. Skipping it
// would hold the service off until the ring refilled to the same depth, and the copy would trim
// again on every pass.
TEST(ServicePipeline_AacTrimOfABacklogShortensIt)
{
	TestRing pcm(256 * 1024);
	TestRing frames(256 * 1024);
	uint32_t phase = 0;
	constexpr uint32_t kRate = 44100;
	constexpr uint32_t kFrameBytes = 2 * sizeof(int16_t);
	const uint32_t tickSamples = kRate / 100;
	const uint32_t preroll = kRate * Ioctl::EffectivePrerollMs(0) / 1000;
	const uint32_t backlog = kRate * 90 / 1000;

	AacStreamParams params;
	params.bitrate = 192000;
	params.objectType = Aac::kObjectMpeg4Lc;
	AacStreamEncoder stream;
	REQUIRE(stream.Start(MakeAacEncoder(), params, 0));

	Timeline timeline;
	FeedPcm(pcm, preroll + backlog, kRate, false, phase);
	CHECK(stream.Pump(0, pcm.view, frames.view, 8));
	Drain(frames, timeline);
	for (uint32_t tick = 1; tick <= 20; ++tick) {
		FeedPcm(pcm, tickSamples, kRate, false, phase);
		CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
		Drain(frames, timeline);
	}
	const uint32_t before = pcm.view.ReadableBytes() / kFrameBytes;
	const uint32_t trim = backlog / 2;
	REQUIRE(before >= trim + 2 * tickSamples);

	// The copy drops part of the backlog the clock never asked for.
	const uint32_t trimmed = pcm.view.Discard(trim * kFrameBytes) / kFrameBytes;
	REQUIRE(trimmed == trim);

	for (uint32_t tick = 21; tick <= 100; ++tick) {
		FeedPcm(pcm, tickSamples, kRate, false, phase);
		CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
		Drain(frames, timeline);
	}

	CHECK_EQ(timeline.skipped, uint64_t{0});
	CHECK_EQ(timeline.silence, uint64_t{0});
	CHECK(pcm.view.ReadableBytes() / kFrameBytes + trim / 2 <= before);
}

// 48 kHz AAC is the other rate Windows opens the endpoint at, and its clock is not the 44.1 kHz
// one: 1024 samples are 21.3 ms instead of 23.2, so the pacing lead covers a different number of
// blocks. The timeline still has to tile without a gap at either rate.
TEST(ServicePipeline_Aac48kTimelineIsContiguous)
{
	TestRing pcm(256 * 1024);
	TestRing frames(256 * 1024);
	uint32_t phase = 0;

	AacStreamParams params;
	params.sampleRate = 48000;
	params.bitrate = 192000;
	params.objectType = Aac::kObjectMpeg4Lc;
	AacStreamEncoder stream;
	REQUIRE(stream.Start(MakeAacEncoder(48000), params, 0));

	Timeline timeline;
	RunStream(stream, 48000, 100, false, pcm, frames, timeline, phase);
	CheckTimeline(timeline, stream.TargetSamples(1000000), 3 * Ioctl::kAacSamplesPerFrame);

	for (const Packet& packet : timeline.packets) {
		CHECK_EQ(packet.samples, static_cast<uint32_t>(Ioctl::kAacSamplesPerFrame));
		CHECK_EQ(packet.silence, uint32_t{0});
	}
}

// aptX LL runs the same encoder with a 2 ms record. The driver sends one record per packet, so a
// regression in the span or the carry would either overrun the sink's short buffer or make the
// stream drift against the clock. 48 kHz divides exactly into 96 samples per record.
TEST(ServicePipeline_AptxLlTimelineIsContiguous)
{
	TestRing pcm(256 * 1024);
	TestRing frames(512 * 1024);
	uint32_t phase = 0;

	AptxStreamParams params;
	params.sampleRate = 48000;
	params.recordMs = 2;
	AptxStreamEncoder stream;
	REQUIRE(stream.Start(MakeAptxEncoder(Aptx::kSampleRate48000), params, 0));

	Timeline timeline;
	RunStream(stream, 48000, 100, false, pcm, frames, timeline, phase, 64);
	CheckTimeline(timeline, stream.TargetSamples(1000000), 1024);

	// 1 s of 2 ms records plus the 60 ms lead: five hundred and more, not one per 10 ms tick.
	CHECK(timeline.packets.size() >= 500);
	for (const Packet& packet : timeline.packets) {
		CHECK_EQ(packet.samples, uint32_t{96});
		CHECK_EQ(packet.samples % 4, uint32_t{0});
		CHECK_EQ(packet.payloadBytes, packet.samples);
		CHECK_EQ(packet.silence, uint32_t{0});
	}
}

// The same low-latency record at 44.1 kHz is 88.2 samples, so the four-sample frame carry has to
// absorb the remainder without the encoded total drifting away from the media clock.
TEST(ServicePipeline_AptxLl44kCarriesTheRemainder)
{
	TestRing pcm(256 * 1024);
	TestRing frames(512 * 1024);
	uint32_t phase = 0;

	AptxStreamParams params;
	params.sampleRate = 44100;
	params.recordMs = 2;
	AptxStreamEncoder stream;
	REQUIRE(stream.Start(MakeAptxEncoder(Aptx::kSampleRate44100), params, 0));

	Timeline timeline;
	RunStream(stream, 44100, 200, false, pcm, frames, timeline, phase, 64);
	CheckTimeline(timeline, stream.TargetSamples(2000000), 1024);

	for (const Packet& packet : timeline.packets) {
		CHECK(packet.samples == 88 || packet.samples == 92);
		CHECK_EQ(packet.samples % 4, uint32_t{0});
		CHECK_EQ(packet.payloadBytes, packet.samples);
		CHECK_EQ(packet.silence, uint32_t{0});
	}
}

// A ring that runs dry while Windows still plays is an underrun: the service pads the block the
// clock already asked for and carries the silence with its record. The timeline stays whole - a
// pad is not a clock skip, and the RTP timestamp must not jump - and the padding stops once audio
// is available again, after the encoder has released the blocks it was still holding.
TEST(ServicePipeline_AacSilenceIsReportedAndStops)
{
	TestRing pcm(512 * 1024);
	TestRing frames(256 * 1024);
	uint32_t phase = 0;
	constexpr uint32_t kRate = 44100;
	const uint32_t tickSamples = kRate / 100;
	const uint32_t preroll = kRate * Ioctl::EffectivePrerollMs(0) / 1000;

	AacStreamParams params;
	params.bitrate = 192000;
	params.objectType = Aac::kObjectMpeg4Lc;
	AacStreamEncoder stream;
	REQUIRE(stream.Start(MakeAacEncoder(), params, 0));

	Timeline timeline;
	FeedPcm(pcm, preroll + 2 * tickSamples, kRate, false, phase);
	CHECK(stream.Pump(0, pcm.view, frames.view, 8));
	Drain(frames, timeline);
	for (uint32_t tick = 1; tick <= 20; ++tick) {
		FeedPcm(pcm, tickSamples, kRate, false, phase);
		CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
		Drain(frames, timeline);
	}
	CHECK_EQ(timeline.silence, uint64_t{0});

	// 200 ms without a PCM copy while the endpoint keeps playing.
	for (uint32_t tick = 21; tick <= 41; ++tick) {
		CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
		Drain(frames, timeline);
	}
	CHECK(timeline.silence > 0);
	CHECK_EQ(timeline.skipped, uint64_t{0});
	// What was buffered before the dry spell covered part of it, and the copy slack delays the
	// first padded block; the rest of the 200 ms is the gap.
	CHECK(timeline.silence <= static_cast<uint64_t>(kRate) * 250 / 1000);
	size_t silentPackets = 0;
	for (const Packet& packet : timeline.packets) {
		silentPackets += packet.silence != 0 ? 1 : 0;
	}
	CHECK(silentPackets > 0);

	// Audio returns in one copy. The AAC encoder still holds two blocks, so let those come out
	// before the count is expected to settle.
	FeedPcm(pcm, 3 * tickSamples, kRate, false, phase);
	CHECK(stream.Pump(420000, pcm.view, frames.view, 8));
	Drain(frames, timeline);
	for (uint32_t tick = 43; tick <= 46; ++tick) {
		FeedPcm(pcm, tickSamples, kRate, false, phase);
		CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
		Drain(frames, timeline);
	}
	const uint64_t settled = timeline.silence;
	for (uint32_t tick = 47; tick <= 120; ++tick) {
		FeedPcm(pcm, tickSamples, kRate, false, phase);
		CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
		Drain(frames, timeline);
	}
	CHECK_EQ(timeline.silence, settled);
	// A padded block is only built once it is a whole block plus the copy slack overdue, so the
	// stream may trail the clock by that slack on top of the encoder's two-block delay.
	CheckTimeline(timeline, stream.TargetSamples(1200000),
				  3 * Ioctl::kAacSamplesPerFrame + kRate / 50);
}

// A reconnect is a new stream on the same objects. A clock skip the previous stream computed but
// never sent belongs to that stream: carrying it into the new one would move the sink's timestamp
// past audio it is about to receive, and the first record must be flagged as a discontinuity.
TEST(ServicePipeline_RestartDropsThePreviousClocksSkip)
{
	TestRing pcm(512 * 1024);
	TestRing frames(256 * 1024);
	uint32_t phase = 0;
	constexpr uint32_t kRate = 44100;
	const uint32_t tickSamples = kRate / 100;
	const uint32_t preroll = kRate * Ioctl::EffectivePrerollMs(0) / 1000;
	const uint32_t keep = preroll * sizeof(int16_t) * 2; // 60 ms of stereo 16-bit

	AacStreamParams params;
	params.bitrate = 192000;
	params.objectType = Aac::kObjectMpeg4Lc;
	AacStreamEncoder stream;
	REQUIRE(stream.Start(MakeAacEncoder(), params, 0));

	Timeline first;
	FeedPcm(pcm, preroll + 2 * tickSamples, kRate, false, phase);
	CHECK(stream.Pump(0, pcm.view, frames.view, 8));
	Drain(frames, first);
	for (uint32_t tick = 1; tick <= 30; ++tick) {
		FeedPcm(pcm, tickSamples, kRate, false, phase);
		CHECK(stream.Pump(static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
		Drain(frames, first);
	}

	// 300 ms without a service wake, then the driver trims the ring back to the lead. One pump
	// releases one record from before the stall; the skip belongs to a unit the encoder still holds.
	for (uint32_t tick = 31; tick <= 60; ++tick) {
		FeedPcm(pcm, tickSamples, kRate, false, phase);
	}
	const uint32_t readable = pcm.view.ReadableBytes();
	REQUIRE(readable > keep);
	REQUIRE(pcm.view.Discard(readable - keep) == readable - keep);
	CHECK(stream.Pump(610000, pcm.view, frames.view, 1));
	Drain(frames, first);
	CHECK_EQ(first.skipped, uint64_t{0});

	// The session goes away before that skip reaches the sink, and comes back as a new stream.
	stream.Stop();
	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record leftover;
	while (FrameRecord::Read(frames.view, storage, sizeof(storage), leftover) ==
		   FrameRecord::ReadResult::Record) {
	}

	Timeline second;
	REQUIRE(stream.Start(MakeAacEncoder(), params, 1000000));
	FeedPcm(pcm, preroll + 2 * tickSamples, kRate, false, phase);
	CHECK(stream.Pump(1000000, pcm.view, frames.view, 8));
	Drain(frames, second);
	REQUIRE(!second.packets.empty());
	CHECK_EQ(second.packets[0].sequence, uint16_t{0});
	CHECK_EQ(second.packets[0].timestamp, uint32_t{0});
	CHECK_EQ(second.packets[0].skipped, uint32_t{0});
	CHECK_EQ(second.packets[0].silence, uint32_t{0});
	CHECK_EQ(second.packets[0].flags, static_cast<uint32_t>(Ioctl::kFrameFlagDiscontinuity));
	CHECK_EQ(second.skipped, uint64_t{0});

	for (uint32_t tick = 1; tick <= 30; ++tick) {
		FeedPcm(pcm, tickSamples, kRate, false, phase);
		CHECK(stream.Pump(1000000 + static_cast<uint64_t>(tick) * 10000, pcm.view, frames.view, 8));
		Drain(frames, second);
	}
	CheckTimeline(second, stream.TargetSamples(1300000), 3 * Ioctl::kAacSamplesPerFrame);
	CHECK_EQ(second.skipped, uint64_t{0});
}
