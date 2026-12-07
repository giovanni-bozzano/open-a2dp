#include "TestFramework.h"

#include <OpenA2dp/FrameRecord.h>

#include <cstring>

using namespace OpenA2dp;

namespace {

struct TestRing {
	alignas(64) uint8_t header[sizeof(RingHeader)];
	alignas(64) uint8_t data[4096]; // two records of the largest size
	RingBufferView view;

	TestRing()
	{
		RingBufferView::Initialize(reinterpret_cast<RingHeader*>(header), sizeof(data));
		view = RingBufferView(reinterpret_cast<RingHeader*>(header), data);
	}
};

uint8_t PayloadByte(size_t i)
{
	return static_cast<uint8_t>(i * 7 + 3);
}

void FillPayload(uint8_t* payload, size_t length)
{
	for (size_t i = 0; i < length; ++i) {
		payload[i] = PayloadByte(i);
	}
}

bool PayloadMatches(const uint8_t* payload, size_t length)
{
	for (size_t i = 0; i < length; ++i) {
		if (payload[i] != PayloadByte(i)) {
			return false;
		}
	}
	return true;
}

} // namespace

TEST(FrameRecord_RoundTrip)
{
	TestRing ring;
	uint8_t payload[100];
	FillPayload(payload, sizeof(payload));

	REQUIRE(FrameRecord::Write(ring.view, payload, sizeof(payload), Ioctl::kAacSamplesPerFrame, 24, 441,
							   Ioctl::kFrameFlagDiscontinuity));
	CHECK_EQ(ring.view.ReadableBytes(), static_cast<uint32_t>(sizeof(Ioctl::FrameRecordHeader) + sizeof(payload)));

	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	REQUIRE(FrameRecord::Read(ring.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	CHECK_EQ(record.payloadLength, static_cast<uint32_t>(sizeof(payload)));
	CHECK_EQ(record.samples, Ioctl::kAacSamplesPerFrame);
	CHECK_EQ(record.silenceSamples, uint32_t{24});
	CHECK_EQ(record.skippedSamples, uint32_t{441});
	CHECK_EQ(record.flags, Ioctl::kFrameFlagDiscontinuity);
	CHECK(PayloadMatches(record.payload, record.payloadLength));
	CHECK_EQ(ring.view.ReadableBytes(), uint32_t{0});
}

TEST(FrameRecord_EmptyRing)
{
	TestRing ring;
	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	CHECK(FrameRecord::Read(ring.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Empty);
	CHECK(record.payload == nullptr);
}

TEST(FrameRecord_IncompleteRecordIsEmpty)
{
	TestRing ring;
	Ioctl::FrameRecordHeader header{Ioctl::kFrameRecordMagic, 64, Ioctl::kAacSamplesPerFrame, 0};
	REQUIRE(ring.view.Write(&header, sizeof(header)));

	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	CHECK(FrameRecord::Read(ring.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Empty);
	// The header is left in place for the next attempt.
	CHECK_EQ(ring.view.ReadableBytes(), static_cast<uint32_t>(sizeof(header)));
}

TEST(FrameRecord_CorruptHeader)
{
	TestRing ring;
	Ioctl::FrameRecordHeader header{0x1234, 64, Ioctl::kAacSamplesPerFrame, 0};
	REQUIRE(ring.view.Write(&header, sizeof(header)));

	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	CHECK(FrameRecord::Read(ring.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Corrupt);
	// A corrupt header is not consumed.
	CHECK_EQ(ring.view.ReadableBytes(), static_cast<uint32_t>(sizeof(header)));
}

TEST(FrameRecord_RejectsImpossibleSize)
{
	TestRing ring;
	uint8_t raw[sizeof(Ioctl::FrameRecordHeader) + 16] = {};
	auto* header = reinterpret_cast<Ioctl::FrameRecordHeader*>(raw);
	header->magic = Ioctl::kFrameRecordMagic;
	header->size = static_cast<uint16_t>(sizeof(Ioctl::FrameRecordHeader));
	REQUIRE(ring.view.Write(raw, sizeof(raw)));

	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	CHECK(FrameRecord::Read(ring.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Corrupt);
}

TEST(FrameRecord_DropsOversizedPayload)
{
	TestRing ring;
	const uint32_t payloadLength = Ioctl::kMaxFramePayload + 1;
	uint8_t raw[sizeof(Ioctl::FrameRecordHeader) + payloadLength] = {};
	auto* header = reinterpret_cast<Ioctl::FrameRecordHeader*>(raw);
	header->magic = Ioctl::kFrameRecordMagic;
	header->size = static_cast<uint16_t>(sizeof(Ioctl::FrameRecordHeader) + payloadLength);
	header->samples = Ioctl::kAacSamplesPerFrame;
	REQUIRE(ring.view.Write(raw, sizeof(raw)));

	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	CHECK(FrameRecord::Read(ring.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Dropped);
	// The bad record is skipped so the next one can be read.
	CHECK_EQ(ring.view.ReadableBytes(), uint32_t{0});
}

TEST(FrameRecord_WriteRejectsInvalidInput)
{
	TestRing ring;
	uint8_t payload[8] = {};

	CHECK(!FrameRecord::Write(ring.view, nullptr, 8, Ioctl::kAacSamplesPerFrame, 0, 0, 0));
	CHECK(!FrameRecord::Write(ring.view, payload, 0, Ioctl::kAacSamplesPerFrame, 0, 0, 0));

	uint8_t tooLarge[Ioctl::kMaxFramePayload + 1] = {};
	CHECK(!FrameRecord::Write(ring.view, tooLarge, sizeof(tooLarge), Ioctl::kAacSamplesPerFrame, 0, 0, 0));
	CHECK_EQ(ring.view.ReadableBytes(), uint32_t{0});
}

TEST(FrameRecord_WriteRejectsFullRing)
{
	TestRing ring;
	uint8_t payload[200];
	FillPayload(payload, sizeof(payload));

	while (ring.view.WritableBytes() >= sizeof(Ioctl::FrameRecordHeader) + sizeof(payload)) {
		REQUIRE(FrameRecord::Write(ring.view, payload, sizeof(payload), Ioctl::kAacSamplesPerFrame, 0, 0, 0));
	}
	CHECK(!FrameRecord::Write(ring.view, payload, sizeof(payload), Ioctl::kAacSamplesPerFrame, 0, 0, 0));
}

TEST(FrameRecord_TrimDropsTheOldestRecords)
{
	TestRing ring;
	uint8_t payload[100] = {};
	// One record per index, so the record that survives the trim is identifiable. The second one
	// carries a clock skip, which is timeline the trim drops along with it.
	for (uint8_t i = 0; i < 6; ++i) {
		payload[0] = i;
		REQUIRE(FrameRecord::Write(ring.view, payload, sizeof(payload), 128, 0, i == 1 ? 300u : 0u, 0));
	}
	const uint32_t readableBefore = ring.view.ReadableBytes();
	const uint32_t recordBytes = static_cast<uint32_t>(sizeof(Ioctl::FrameRecordHeader) + sizeof(payload));

	// Six records are 768 samples; keeping 384 drops the oldest three, and the RTP timestamp has
	// to move past their audio and the skip one of them carried. The count is records, because
	// that is what status reports: a trim event is not an audio unit.
	const FrameRecord::Trimmed trimmed = FrameRecord::Trim(ring.view, 384);
	CHECK_EQ(trimmed.samples, static_cast<uint32_t>(3 * 128 + 300));
	CHECK_EQ(trimmed.records, uint32_t{3});
	CHECK_EQ(readableBefore - ring.view.ReadableBytes(), 3 * recordBytes);

	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	REQUIRE(FrameRecord::Read(ring.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	CHECK_EQ(record.payload[0], uint8_t{3});
	CHECK_EQ(record.samples, uint32_t{128});
}

TEST(FrameRecord_TrimLeavesBacklogThatFits)
{
	TestRing ring;
	uint8_t payload[100] = {};
	for (uint8_t i = 0; i < 2; ++i) {
		REQUIRE(FrameRecord::Write(ring.view, payload, sizeof(payload), 128, 0, 0, 0));
	}
	const uint32_t readable = ring.view.ReadableBytes();
	const FrameRecord::Trimmed trimmed = FrameRecord::Trim(ring.view, 384);
	CHECK_EQ(trimmed.samples, uint32_t{0});
	CHECK_EQ(trimmed.records, uint32_t{0});
	CHECK_EQ(ring.view.ReadableBytes(), readable);

	// An empty ring has nothing to trim either.
	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	REQUIRE(FrameRecord::Read(ring.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	REQUIRE(FrameRecord::Read(ring.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	CHECK_EQ(FrameRecord::Trim(ring.view, 384).samples, uint32_t{0});
}

TEST(FrameRecord_TrimStopsAtCorruptRecord)
{
	TestRing ring;
	uint8_t payload[100] = {};
	REQUIRE(FrameRecord::Write(ring.view, payload, sizeof(payload), 128, 0, 0, 0));
	Ioctl::FrameRecordHeader bad{0x1234, 64, 128, 0};
	REQUIRE(ring.view.Write(&bad, sizeof(bad)));
	const uint32_t readable = ring.view.ReadableBytes();

	// The good record alone is under the limit, but the walk also has to survive the bad header
	// and give up without consuming anything Read can still report.
	const FrameRecord::Trimmed trimmed = FrameRecord::Trim(ring.view, 64);
	CHECK_EQ(trimmed.samples, uint32_t{0});
	CHECK_EQ(trimmed.records, uint32_t{0});
	CHECK_EQ(ring.view.ReadableBytes(), readable);
}

TEST(FrameRecord_TrimToZeroEmptiesTheRing)
{
	TestRing ring;
	uint8_t payload[100] = {};
	for (uint8_t i = 0; i < 4; ++i) {
		REQUIRE(FrameRecord::Write(ring.view, payload, sizeof(payload), 128, 0, 0, 0));
	}
	// "Keep at most nothing" drops every record the walk validated; the driver never asks for
	// that, but the boundary must not leave a record the caller did not count on.
	const FrameRecord::Trimmed trimmed = FrameRecord::Trim(ring.view, 0);
	CHECK_EQ(trimmed.samples, static_cast<uint32_t>(4 * 128));
	CHECK_EQ(trimmed.records, uint32_t{4});
	CHECK_EQ(ring.view.ReadableBytes(), uint32_t{0});
}

TEST(FrameRecord_BufferedCountsSamplesWithoutConsuming)
{
	TestRing ring;
	uint8_t payload[100] = {};
	CHECK_EQ(FrameRecord::Buffered(ring.view), uint32_t{0});

	REQUIRE(FrameRecord::Write(ring.view, payload, sizeof(payload), Ioctl::kAacSamplesPerFrame, 0, 0, 0));
	REQUIRE(FrameRecord::Write(ring.view, payload, sizeof(payload), Ioctl::kAacSamplesPerFrame, 0, 0, 0));
	CHECK_EQ(FrameRecord::Buffered(ring.view), 2 * Ioctl::kAacSamplesPerFrame);
	const uint32_t readable = ring.view.ReadableBytes();
	CHECK_EQ(readable, static_cast<uint32_t>(2 * (sizeof(Ioctl::FrameRecordHeader) + sizeof(payload))));

	// Reading one record takes it out of the count and leaves the other in place.
	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;
	REQUIRE(FrameRecord::Read(ring.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
	CHECK_EQ(FrameRecord::Buffered(ring.view), Ioctl::kAacSamplesPerFrame);

	// A record the read path cannot parse ends the walk: the good record before it still counts,
	// the valid one written after it is not walked to.
	Ioctl::FrameRecordHeader bad{0x1234, 64, Ioctl::kAacSamplesPerFrame, 0};
	REQUIRE(ring.view.Write(&bad, sizeof(bad)));
	REQUIRE(FrameRecord::Write(ring.view, payload, sizeof(payload), Ioctl::kAacSamplesPerFrame, 0, 0, 0));
	CHECK_EQ(FrameRecord::Buffered(ring.view), Ioctl::kAacSamplesPerFrame);
}

TEST(FrameRecord_WrapAround)
{
	TestRing ring;
	uint8_t storage[Ioctl::kMaxFrameRecordBytes];
	FrameRecord::Record record;

	// Fill most of the ring, drain it, then write across the wrap point.
	uint8_t payload[180];
	FillPayload(payload, sizeof(payload));
	for (int i = 0; i < 200; ++i) {
		REQUIRE(FrameRecord::Write(ring.view, payload, sizeof(payload), Ioctl::kAacSamplesPerFrame, 0, 0, 0));
		REQUIRE(FrameRecord::Read(ring.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
		REQUIRE(PayloadMatches(record.payload, record.payloadLength));
	}

	for (int i = 0; i < 3; ++i) {
		REQUIRE(FrameRecord::Write(ring.view, payload, sizeof(payload), Ioctl::kAacSamplesPerFrame, 0, 0, 0));
	}
	for (int i = 0; i < 3; ++i) {
		REQUIRE(FrameRecord::Read(ring.view, storage, sizeof(storage), record) == FrameRecord::ReadResult::Record);
		REQUIRE(PayloadMatches(record.payload, record.payloadLength));
	}
	CHECK_EQ(ring.view.ReadableBytes(), uint32_t{0});
}
