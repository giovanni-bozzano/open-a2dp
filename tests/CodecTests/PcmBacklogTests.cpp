#include "TestFramework.h"

#include <OpenA2dp/LatencyBudget.h>
#include <OpenA2dp/PcmBacklog.h>

#include <cstring>
#include <vector>

using namespace OpenA2dp;

namespace {

// 16-bit stereo at 44.1 kHz: one frame is four bytes.
constexpr uint32_t kFrameBytes = 4;
constexpr uint32_t kSampleRate = 44100;

struct TestRing {
	alignas(64) uint8_t header[sizeof(RingHeader)];
	std::vector<uint8_t> data;
	RingBufferView view;

	explicit TestRing(uint32_t capacity) : data(capacity, 0)
	{
		RingBufferView::Initialize(reinterpret_cast<RingHeader*>(header), capacity);
		view = RingBufferView(reinterpret_cast<RingHeader*>(header), data.data());
	}
};

// Fills the ring with `frames` frames whose first byte counts up, so what survived a trim is
// identifiable. `frameBytes` is the depth the endpoint runs at: six for packed 24-bit, four
// for 16-bit.
void FillFrames(TestRing& ring, uint32_t frames, uint32_t frameBytes = kFrameBytes)
{
	std::vector<uint8_t> pcm(frames * frameBytes);
	for (uint32_t i = 0; i < pcm.size(); ++i)
	{
		pcm[i] = static_cast<uint8_t>(i / frameBytes);
	}
	REQUIRE(ring.view.Write(pcm.data(), static_cast<uint32_t>(pcm.size())));
}

uint32_t FirstFrameIndex(TestRing& ring)
{
	uint8_t first = 0;
	if (!ring.view.Peek(&first, 1))
	{
		return 0xFFFFFFFFu; // empty ring: never equal to a frame index a test expects
	}
	return first;
}

// The measurement a copy tick makes (CopyConsumedLocked): the limit and the target come from the
// pacing lead, a backlog has to persist for two observations, and only the bytes Trim actually
// drops are what status.pcmTrimmedBytes counts.
struct CopyTrimMeter
{
	uint64_t trimmedBytes = 0;
	uint32_t strikes = 0;

	uint32_t Observe(RingBufferView& ring, uint32_t rate, uint32_t frameBytes, uint32_t leadMs)
	{
		const uint32_t limit = PcmBacklog::LimitBytes(
			rate, frameBytes, LatencyBudget::RingLimitMs(leadMs, LatencyBudget::kPcmSlackMs));
		const uint32_t target = PcmBacklog::LimitBytes(
			rate, frameBytes, LatencyBudget::TrimTargetMs(leadMs, LatencyBudget::kPcmSlackMs));
		if (!LatencyBudget::TrimNow(PcmBacklog::OverLimit(ring, limit, frameBytes), strikes))
		{
			return 0;
		}
		const uint32_t dropped = PcmBacklog::Trim(ring, target, frameBytes);
		trimmedBytes += dropped;
		return dropped;
	}
};

} // namespace

// The over-limit test is what a caller uses to require the excess to persist before it trims;
// it has to agree with Trim's own margin, or a ring would be called over the limit while Trim
// would still decline to drop anything.
TEST(PcmBacklog_OverLimitMatchesTheTrimMargin)
{
	TestRing ring(4096);
	FillFrames(ring, 100); // 400 bytes

	CHECK(!PcmBacklog::OverLimit(ring.view, 800, kFrameBytes));
	// Exactly the allowance plus one frame: Trim leaves it alone, so this is not over.
	CHECK(!PcmBacklog::OverLimit(ring.view, 396, kFrameBytes));
	CHECK(PcmBacklog::OverLimit(ring.view, 392, kFrameBytes));
	// Without a frame size nothing can be measured or dropped.
	CHECK(!PcmBacklog::OverLimit(ring.view, 0, 0));
	// Over the limit by two frames, and Trim drops exactly that much.
	CHECK_EQ(PcmBacklog::Trim(ring.view, 392, kFrameBytes), uint32_t{8});
	CHECK_EQ(ring.view.ReadableBytes(), uint32_t{392});
}

TEST(PcmBacklog_LeavesAFittingRingAlone)
{
	TestRing ring(4096);
	FillFrames(ring, 100); // 400 bytes
	const uint32_t readable = ring.view.ReadableBytes();

	// The allowance covers what is buffered, so nothing is dropped.
	CHECK_EQ(PcmBacklog::Trim(ring.view, 800, kFrameBytes), uint32_t{0});
	CHECK_EQ(ring.view.ReadableBytes(), readable);
	CHECK_EQ(FirstFrameIndex(ring), uint32_t{0});
}

TEST(PcmBacklog_DropsTheOldestFrames)
{
	TestRing ring(4096);
	FillFrames(ring, 400); // 1600 bytes, frames 0..399
	const uint32_t limit = 800; // 200 frames

	// 1600 - 800 = 800 bytes over, already frame aligned.
	CHECK_EQ(PcmBacklog::Trim(ring.view, limit, kFrameBytes), uint32_t{800});
	CHECK_EQ(ring.view.ReadableBytes(), limit);
	CHECK_EQ(FirstFrameIndex(ring), uint32_t{200}); // the newest 200 frames survive
}

TEST(PcmBacklog_TrimsWholeFramesOnly)
{
	TestRing ring(4096);
	FillFrames(ring, 300); // 1200 bytes
	// A limit that is not frame aligned: the remainder must still be whole frames.
	CHECK_EQ(PcmBacklog::Trim(ring.view, 700, kFrameBytes), uint32_t{500});
	CHECK_EQ(ring.view.ReadableBytes(), uint32_t{700});
	CHECK_EQ(ring.view.ReadableBytes() % kFrameBytes, uint32_t{0});
}

TEST(PcmBacklog_IgnoresAFrameOfSlack)
{
	TestRing ring(4096);
	FillFrames(ring, 201); // 804 bytes, one frame over an 800-byte allowance

	// A single frame over is timing noise, not a backlog.
	CHECK_EQ(PcmBacklog::Trim(ring.view, 800, kFrameBytes), uint32_t{0});
	CHECK_EQ(ring.view.ReadableBytes(), uint32_t{804});
}

TEST(PcmBacklog_KeepsTheNewestFrame)
{
	TestRing ring(4096);
	FillFrames(ring, 10); // 40 bytes
	// A zero allowance would drop everything, so the newest frame is always kept.
	CHECK_EQ(PcmBacklog::Trim(ring.view, 0, kFrameBytes), uint32_t{36});
	CHECK_EQ(ring.view.ReadableBytes(), kFrameBytes);
	CHECK_EQ(FirstFrameIndex(ring), uint32_t{9});
}

TEST(PcmBacklog_RejectsAnEmptyFrame)
{
	TestRing ring(4096);
	FillFrames(ring, 10);
	const uint32_t readable = ring.view.ReadableBytes();

	CHECK_EQ(PcmBacklog::Trim(ring.view, 0, 0), uint32_t{0});
	CHECK_EQ(ring.view.ReadableBytes(), readable);
}

TEST(PcmBacklog_LimitFollowsTheFormat)
{
	// 80 ms of 16-bit stereo at 44.1 kHz is about 14 KB, and half again as much in packed
	// 24-bit.
	CHECK_EQ(PcmBacklog::LimitBytes(kSampleRate, 4, 80), static_cast<uint32_t>(44100 * 4 * 80 / 1000));
	CHECK_EQ(PcmBacklog::LimitBytes(kSampleRate, 6, 80), static_cast<uint32_t>(44100 * 6 * 80 / 1000));
	CHECK_EQ(PcmBacklog::LimitBytes(0, 4, 80), uint32_t{0});
}

TEST(PcmBacklog_TrimsAcrossTheRingWrap)
{
	TestRing ring(512);
	// Move the ring so the next writes wrap, then leave a backlog behind.
	uint8_t scratch[500] = {};
	REQUIRE(ring.view.Write(scratch, 400));
	ring.view.Skip(400);
	FillFrames(ring, 100); // 400 bytes starting at offset 400, so most of it wraps

	const uint32_t dropped = PcmBacklog::Trim(ring.view, 120, kFrameBytes);
	CHECK_EQ(dropped, uint32_t{280});
	CHECK_EQ(ring.view.ReadableBytes(), uint32_t{120});
	CHECK_EQ(FirstFrameIndex(ring), uint32_t{70});
}

// A stream that keeps its ring at the lead is never trimmed, so status.pcmTrimmedBytes stays zero
// at either depth. That is the number a clean session reports, and the reason a trim that does
// appear is a fault rather than the pacing itself.
TEST(PcmBacklog_HealthyRingIsNeverMeasured)
{
	const uint32_t depths[] = {4, 6}; // 16-bit, then packed 24-bit
	for (const uint32_t frameBytes : depths)
	{
		TestRing ring(256 * 1024);
		constexpr uint32_t kLeadMs = 60;
		const uint32_t lead = PcmBacklog::LimitBytes(kSampleRate, frameBytes, kLeadMs);
		REQUIRE(lead % frameBytes == 0);
		FillFrames(ring, lead / frameBytes, frameBytes);

		CopyTrimMeter meter;
		for (uint32_t tick = 0; tick < 100; ++tick)
		{
			CHECK_EQ(meter.Observe(ring.view, kSampleRate, frameBytes, kLeadMs), uint32_t{0});
		}
		CHECK_EQ(meter.trimmedBytes, uint64_t{0});
		CHECK_EQ(ring.view.ReadableBytes(), lead);
	}
}

// A backlog past the limit that persists is dropped back to the lead and measured in full, at
// both depths: the count is the bytes Trim removed, which is what status reports and what the
// listener heard as one gap. It accumulates across stalls, like the other lifetime counters.
TEST(PcmBacklog_APersistentStallIsMeasured)
{
	const uint32_t depths[] = {4, 6};
	for (const uint32_t frameBytes : depths)
	{
		TestRing ring(256 * 1024);
		constexpr uint32_t kLeadMs = 60;
		constexpr uint32_t kBacklogMs = 140;
		const uint32_t buffered =
			PcmBacklog::LimitBytes(kSampleRate, frameBytes, kLeadMs + kBacklogMs);
		REQUIRE(buffered % frameBytes == 0);
		FillFrames(ring, buffered / frameBytes, frameBytes);
		const uint32_t before = ring.view.ReadableBytes();

		CopyTrimMeter meter;
		// The first tick over the limit is a wobble: nothing is dropped, nothing is counted.
		CHECK_EQ(meter.Observe(ring.view, kSampleRate, frameBytes, kLeadMs), uint32_t{0});
		CHECK_EQ(meter.trimmedBytes, uint64_t{0});
		// The second one is the stall, and it drops the whole excess.
		const uint32_t dropped = meter.Observe(ring.view, kSampleRate, frameBytes, kLeadMs);
		CHECK_EQ(dropped, before - PcmBacklog::LimitBytes(kSampleRate, frameBytes, kLeadMs));
		CHECK_EQ(meter.trimmedBytes, static_cast<uint64_t>(dropped));
		// Dropped back to the lead, so the next tick has nothing left to measure.
		CHECK_EQ(meter.Observe(ring.view, kSampleRate, frameBytes, kLeadMs), uint32_t{0});
		CHECK_EQ(meter.trimmedBytes, static_cast<uint64_t>(dropped));

		// A second stall measures its own excess on top of the first one.
		FillFrames(ring, kBacklogMs * kSampleRate / 1000, frameBytes);
		CHECK_EQ(meter.Observe(ring.view, kSampleRate, frameBytes, kLeadMs), uint32_t{0});
		CHECK_EQ(meter.Observe(ring.view, kSampleRate, frameBytes, kLeadMs), dropped);
		CHECK_EQ(meter.trimmedBytes, static_cast<uint64_t>(dropped) * 2);
	}
}

// One tick over the limit is the pacer sitting between packets, not a stall: it costs neither a
// gap nor a count. The strike count starts over once the ring is back under the limit, or two
// unrelated wobbles would add up to a trim.
TEST(PcmBacklog_OneOverLimitTickIsNotMeasured)
{
	constexpr uint32_t kFrameBytes24 = 6; // packed 24-bit stereo
	constexpr uint32_t kLeadMs = 60;
	TestRing ring(256 * 1024);
	const uint32_t limit = PcmBacklog::LimitBytes(
		kSampleRate, kFrameBytes24, LatencyBudget::RingLimitMs(kLeadMs, LatencyBudget::kPcmSlackMs));
	const uint32_t lead = PcmBacklog::LimitBytes(kSampleRate, kFrameBytes24, kLeadMs);
	const uint32_t wobble = kSampleRate * 30 / 1000; // 30 ms: past the slack, short of a stall
	FillFrames(ring, (limit + wobble * kFrameBytes24) / kFrameBytes24, kFrameBytes24);

	CopyTrimMeter meter;
	CHECK_EQ(meter.Observe(ring.view, kSampleRate, kFrameBytes24, kLeadMs), uint32_t{0});
	// Back to the lead: the excess is gone, so its strike count is too.
	ring.view.Discard(ring.view.ReadableBytes() - lead);
	CHECK_EQ(meter.Observe(ring.view, kSampleRate, kFrameBytes24, kLeadMs), uint32_t{0});
	// Another single tick over is still the first observation of its own excess.
	FillFrames(ring, wobble, kFrameBytes24);
	CHECK_EQ(meter.Observe(ring.view, kSampleRate, kFrameBytes24, kLeadMs), uint32_t{0});
	CHECK_EQ(meter.trimmedBytes, uint64_t{0});
}
