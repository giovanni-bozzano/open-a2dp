#include "TestFramework.h"

#include <OpenA2dp/Ioctl.h>
#include <OpenA2dp/LatencyBudget.h>
#include <OpenA2dp/PcmBacklog.h>
#include <OpenA2dp/RingBuffer.h>

#include <algorithm>
#include <vector>

using namespace OpenA2dp;

// The trim registration and the clock skip it feeds: the copy trims the PCM ring, the consumer
// learns from the ring's own tail what was taken from it, and skips only the part its clock was
// owed. A regression here either reports audio that was not lost or pads the same gap twice.

namespace {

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

void Fill(TestRing& ring, uint32_t bytes)
{
	std::vector<uint8_t> payload(bytes);
	for (uint32_t i = 0; i < bytes; ++i)
	{
		payload[i] = static_cast<uint8_t>(i);
	}
	REQUIRE(ring.view.Write(payload.data(), bytes));
}

} // namespace

// A consumer's own reads move the ring's tail too, so they must not be mistaken for a trim; only
// what the producer discarded past those reads is audio the consumer never got.
TEST(TrimWatch_RegistersOnlyWhatTheProducerDiscarded)
{
	TestRing ring(4096);
	Fill(ring, 1000); // 250 frames of four bytes

	PcmBacklog::TrimWatch watch;
	watch.Sync(ring.view);

	uint8_t out[400];
	REQUIRE(ring.view.Read(out, sizeof(out)));
	watch.NoteRead(sizeof(out));
	CHECK_EQ(watch.TakeTrimmedFrames(ring.view, 4), uint32_t{0});

	REQUIRE(ring.view.Discard(200) == 200);
	CHECK_EQ(watch.TakeTrimmedFrames(ring.view, 4), uint32_t{50});
	// Taking the count consumes it; a stream that reads nothing else sees no new trim.
	CHECK_EQ(watch.TakeTrimmedFrames(ring.view, 4), uint32_t{0});

	// The next trim is measured from where the last report left off.
	REQUIRE(ring.view.Discard(48) == 48);
	CHECK_EQ(watch.TakeTrimmedFrames(ring.view, 4), uint32_t{12});
}

// A trim of part of a frame cannot be handed to the consumer as a fraction of a frame: it waits
// in the watch until the next discard completes one, so the counts always add up to whole frames.
TEST(TrimWatch_CoalescesAPartialFrame)
{
	TestRing ring(4096);
	Fill(ring, 100);

	PcmBacklog::TrimWatch watch;
	watch.Sync(ring.view);
	REQUIRE(ring.view.Discard(2) == 2);
	CHECK_EQ(watch.TakeTrimmedFrames(ring.view, 4), uint32_t{0});
	REQUIRE(ring.view.Discard(2) == 2);
	CHECK_EQ(watch.TakeTrimmedFrames(ring.view, 4), uint32_t{1});

	// Six more bytes are one whole frame and two bytes still owed.
	REQUIRE(ring.view.Discard(6) == 6);
	CHECK_EQ(watch.TakeTrimmedFrames(ring.view, 4), uint32_t{1});
	REQUIRE(ring.view.Discard(2) == 2);
	CHECK_EQ(watch.TakeTrimmedFrames(ring.view, 4), uint32_t{1});

	// A depth without a frame has nothing to report, and must not move the bookkeeping.
	REQUIRE(ring.view.Discard(4) == 4);
	CHECK_EQ(watch.TakeTrimmedFrames(ring.view, 0), uint32_t{0});
	CHECK_EQ(watch.TakeTrimmedFrames(ring.view, 4), uint32_t{1});
}

// A stream restart syncs the watch to the ring as it is: audio trimmed while no stream ran is not
// a gap the new stream's clock has to skip.
TEST(TrimWatch_SyncForgetsTrimsFromBeforeTheStream)
{
	TestRing ring(4096);
	Fill(ring, 1000);
	REQUIRE(ring.view.Discard(40) == 40); // a previous stream's leftover backlog

	PcmBacklog::TrimWatch watch;
	watch.Sync(ring.view);
	CHECK_EQ(watch.TakeTrimmedFrames(ring.view, 4), uint32_t{0});

	uint8_t out[20];
	REQUIRE(ring.view.Read(out, sizeof(out)));
	watch.NoteRead(sizeof(out));
	REQUIRE(ring.view.Discard(20) == 20);
	CHECK_EQ(watch.TakeTrimmedFrames(ring.view, 4), uint32_t{5});
}

// Only the part of a trim the clock had already reached can be skipped: the rest was backlog the
// clock had not asked for, and skipping it would hold the consumer off until the ring refilled to
// the depth the trim just removed.
TEST(PcmBacklog_TrimSkipMovesOnlyTheOwedSamples)
{
	using PcmBacklog::TrimSkip;
	// Nothing was trimmed, or the clock is not behind the audio that is left.
	CHECK_EQ(TrimSkip(0, 2000, 0), uint64_t{0});
	CHECK_EQ(TrimSkip(500, 100, 400), uint64_t{0});
	CHECK_EQ(TrimSkip(500, 400, 400), uint64_t{0});
	// The shortfall is smaller than the trim: only the shortfall is skipped.
	CHECK_EQ(TrimSkip(500, 800, 400), uint64_t{400});
	// The trim is smaller than the shortfall: it all belonged to the clock's window.
	CHECK_EQ(TrimSkip(500, 2000, 400), uint64_t{500});
	CHECK_EQ(TrimSkip(500, 901, 400), uint64_t{500});
}

// The clock skip and the lead silence of a restart have to account for the whole gap: picking up
// must leave exactly the audio the sink can hold - no sample owed as padding, and no sample of the
// new stream still considered missing, which would cost a second gap for the same stall.
TEST(Pacing_ARestartLeavesNothingStalledOrMissing)
{
	using namespace LatencyBudget;
	const uint32_t rates[] = {16000, 32000, 44100, 48000, 88200, 96000};
	const uint32_t leadMs[] = {Ioctl::kMinPrerollMs, 60, 120, Ioctl::kMaxPrerollMs};
	const uint32_t stallMs[] = {0, 50, 200, 1000, 5000};

	for (const uint32_t rate : rates)
	{
		const uint32_t unit = rate / 100; // one 10 ms access unit
		for (const uint32_t leadMsValue : leadMs)
		{
			const uint64_t lead = static_cast<uint64_t>(rate) * leadMsValue / 1000;
			for (const uint32_t stall : stallMs)
			{
				// The driver trimmed the ring back to the lead, so that is all that is left.
				const uint64_t buffered = lead;
				const uint64_t due = lead + static_cast<uint64_t>(rate) * stall / 1000;
				const Restart restart = RestartAt(due, buffered, lead);
				const uint64_t resume = due - restart.skipSamples;
				const uint64_t available = buffered + restart.leadSilenceSamples;

				CHECK(restart.skipSamples <= due);
				// The restart keeps what the sink can hold and skips only what lies past it.
				CHECK_EQ(resume, std::min(due, std::max(buffered, lead)));
				// The lead silence fills the buffered audio up to where the stream picks up.
				CHECK(available >= resume);
				CHECK_EQ(available, std::max(buffered, resume));
				// After the restart the next unit is ready, and the stall is not seen again.
				CHECK(UnitReady(available, unit, resume, rate));
				CHECK(!Stalled(resume, available, lead, unit, rate));
			}
		}
	}
}

// Pacing a healthy stream must not spend the sink's margin: with the ring at the lead, a unit is
// ready as soon as it is due, and neither a restart nor an underrun is possible. This is the rule
// the SBC pacer and the service encoders share, checked at every format the endpoint offers.
TEST(Pacing_ALeadIsAlwaysReadyAndNeverStalled)
{
	using namespace LatencyBudget;
	for (const uint32_t rate : Ioctl::kEndpointRates)
	{
		for (const uint32_t unitMs : {2u, 10u, 24u})
		{
			const uint32_t unit = std::max<uint32_t>(4, rate * unitMs / 1000);
			const uint32_t floorMs = LeadFloorMs(unit, rate);
			CHECK(floorMs > unitMs);
			// The floor covers the unit plus the copy tick, and a stream at the floor does not
			// wait for its PCM or look stalled.
			const uint64_t lead = static_cast<uint64_t>(rate) * floorMs / 1000;
			CHECK(UnitReady(lead, unit, lead, rate));
			CHECK(!Stalled(lead, lead, lead, unit, rate));
			// From the lead, a unit is due with its PCM there: it is not a gap.
			CHECK_EQ(UnderrunSamples(0, unit), uint32_t{0});
			// One copy tick short of the unit is still late PCM, not missing PCM: only a whole
			// unit plus the slack overdue may be padded.
			const uint64_t slack = static_cast<uint64_t>(rate) * kPcmSlackMs / 1000;
			CHECK(!UnitReady(0, unit, unit + slack - 1, rate));
			CHECK(UnitReady(0, unit, unit + slack, rate));
		}
	}
}

// Registration is per codec so one missing encoder provider keeps only its own codec out of
// negotiation. Each codec owns one bit, and the mask a status report shows is exactly those bits.
TEST(Ioctl_EncoderRegistrationIsPerCodec)
{
	const uint32_t codecs[] = {Ioctl::kCodecSbc, Ioctl::kCodecAac, Ioctl::kCodecAptx,
							   Ioctl::kCodecAptxLl, Ioctl::kCodecAptxHd, Ioctl::kCodecLdac};
	uint32_t all = 0;
	for (const uint32_t codec : codecs)
	{
		const uint32_t bit = Ioctl::EncoderBit(codec);
		REQUIRE(bit != 0);
		CHECK_EQ(all & bit, uint32_t{0});
		all |= bit;
	}
	CHECK_EQ(all, (1u << Ioctl::kCodecCount) - 1);
	// The helper is a bit position, so only a codec the mask cannot hold has no bit.
	CHECK_EQ(Ioctl::EncoderBit(31), 1u << 31);
	CHECK_EQ(Ioctl::EncoderBit(32), uint32_t{0});
	CHECK_EQ(Ioctl::EncoderBit(40), uint32_t{0});

	// The service for one codec goes away: only that bit is cleared, and the others stay usable.
	uint32_t registered = all & ~Ioctl::EncoderBit(Ioctl::kCodecAac);
	CHECK_EQ(registered & Ioctl::EncoderBit(Ioctl::kCodecAac), uint32_t{0});
	for (const uint32_t codec : codecs)
	{
		CHECK_EQ((registered & Ioctl::EncoderBit(codec)) != 0, codec != Ioctl::kCodecAac);
	}
}
