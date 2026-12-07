#pragma once

// Frame records carried by the service -> driver ring: one AAC/LATM AudioMuxElement
// per record. Kernel-safe and user-mode safe: no STL, no exceptions, no allocation.
// The layout and the lifecycle rules are in common/include/OpenA2dp/Ioctl.h and
// docs/architecture/AAC-Service-Boundary.md.

#include <OpenA2dp/Ioctl.h>
#include <OpenA2dp/RingBuffer.h>

namespace OpenA2dp::FrameRecord {

enum class ReadResult : uint8_t {
	Empty,	 // no complete record available
	Record,	 // out is valid
	Dropped, // record skipped (payload too large or bad sample count)
	Corrupt, // bad header: the consumer cannot recover, stop the stream
};

struct Record {
	const uint8_t* payload = nullptr;
	uint32_t payloadLength = 0;
	uint32_t samples = 0;
	uint32_t silenceSamples = 0; // zero-filled by the producer: a gap the listener hears
	uint32_t skippedSamples = 0; // clock skipped before this record (discarded PCM)
	uint32_t flags = 0;
};

// Producer side. Writes header + payload with one RingBufferView::Write, so a
// consumer never sees a partial record. Returns false when the record does not fit.
inline bool Write(RingBufferView& ring, const uint8_t* payload, uint32_t payloadLength, uint32_t samples,
				  uint32_t silenceSamples, uint32_t skippedSamples, uint32_t flags) noexcept
{
	if (payload == nullptr || payloadLength == 0 || payloadLength > Ioctl::kMaxFramePayload) {
		return false;
	}
	const uint32_t size = static_cast<uint32_t>(sizeof(Ioctl::FrameRecordHeader)) + payloadLength;
	if (size > Ioctl::kMaxFrameRecordBytes) {
		return false;
	}

	uint8_t record[Ioctl::kMaxFrameRecordBytes];
	const Ioctl::FrameRecordHeader header{
		static_cast<uint16_t>(Ioctl::kFrameRecordMagic),
		static_cast<uint16_t>(size),
		samples,
		silenceSamples,
		skippedSamples,
		flags,
	};
	memcpy(record, &header, sizeof(header));
	memcpy(record + sizeof(header), payload, payloadLength);
	return ring.Write(record, size);
}

// Consumer side. Peeks one record into storage (which must hold
// kMaxFrameRecordBytes) and skips it. A record whose payload does not fit a media
// packet, or whose sample count is implausible, is skipped and reported as Dropped.
inline ReadResult Read(RingBufferView& ring, uint8_t* storage, uint32_t storageBytes, Record& out) noexcept
{
	out = {};
	if (storage == nullptr || storageBytes < Ioctl::kMaxFrameRecordBytes) {
		return ReadResult::Empty;
	}

	Ioctl::FrameRecordHeader header{};
	if (!ring.Peek(&header, sizeof(header))) {
		return ReadResult::Empty;
	}
	if (header.magic != Ioctl::kFrameRecordMagic || header.size <= sizeof(header) ||
		header.size > Ioctl::kMaxFrameRecordBytes) {
		return ReadResult::Corrupt;
	}
	if (!ring.Peek(storage, header.size)) {
		return ReadResult::Empty;
	}
	ring.Skip(header.size);

	const uint32_t payloadLength = header.size - static_cast<uint32_t>(sizeof(header));
	if (payloadLength > Ioctl::kMaxFramePayload || header.samples == 0 || header.samples > 4096) {
		return ReadResult::Dropped;
	}

	out.payload = storage + sizeof(header);
	out.payloadLength = payloadLength;
	out.samples = header.samples;
	out.silenceSamples = header.silenceSamples;
	out.skippedSamples = header.skippedSamples;
	out.flags = header.flags;
	return ReadResult::Record;
}

// Consumer side, for pacing: the samples every complete record in the ring covers, without
// consuming any, so a caller can tell whether the producer is a whole access unit behind the
// clock it is fed before it asks for another. A record the read path cannot parse ends the walk
// and leaves the ring to Read, which reports it; the records before it still count.
inline uint32_t Buffered(RingBufferView& ring) noexcept
{
	uint32_t total = 0;
	uint32_t offset = 0;
	const uint32_t readable = ring.ReadableBytes();
	for (;;) {
		Ioctl::FrameRecordHeader header{};
		if (!ring.PeekAt(offset, &header, sizeof(header))) {
			break; // fewer bytes than a header left: the records walked so far are all there is
		}
		if (header.magic != Ioctl::kFrameRecordMagic || header.size <= sizeof(header) ||
			header.size > Ioctl::kMaxFrameRecordBytes || header.samples == 0 ||
			header.size > readable - offset) {
			break;
		}
		offset += header.size;
		total += header.samples;
	}
	return total;
}

// What one trim removed. The samples are the timeline the records stood for - their audio plus
// any clock skip they carried - and advance the media timestamp, so the sink sees the gap as one
// jump. The records are the count a status report gives, which a trim event alone cannot: one
// stall can drop several records at once.
struct Trimmed {
	uint32_t samples = 0;
	uint32_t records = 0;
};

// Consumer side, for latency: drops the oldest records while more than `limitSamples` are
// buffered, so a consumer that fell behind (a stalled transport) returns to live audio instead
// of replaying the backlog at real time. A malformed record stops the walk and is left for Read
// to report.
inline Trimmed Trim(RingBufferView& ring, uint32_t limitSamples) noexcept
{
	// Records are walked by header, so no payload is copied and the read position does not move
	// until the decision is made.
	uint64_t total = 0;
	uint32_t offset = 0;
	bool complete = true;
	const uint32_t readable = ring.ReadableBytes();
	for (;;) {
		Ioctl::FrameRecordHeader header{};
		if (!ring.PeekAt(offset, &header, sizeof(header))) {
			break; // fewer bytes than a header left: the records walked so far are all there is
		}
		if (header.magic != Ioctl::kFrameRecordMagic || header.size <= sizeof(header) ||
			header.size > Ioctl::kMaxFrameRecordBytes || header.samples == 0 ||
			header.size > readable - offset) {
			complete = false;
			break;
		}
		offset += header.size;
		total += header.samples;
	}
	// A record the read path cannot parse is left untouched for Read to report: trimming around
	// it would hide the fault and move the read position past it.
	if (!complete || total <= limitSamples) {
		return {};
	}

	uint32_t dropped = 0;
	uint32_t skippedBytes = 0;
	// A dropped record's own clock skip is part of the timeline it stood for.
	Trimmed trimmed;
	while (total - dropped > limitSamples) {
		Ioctl::FrameRecordHeader header{};
		if (!ring.PeekAt(skippedBytes, &header, sizeof(header))) {
			break;
		}
		skippedBytes += header.size;
		dropped += header.samples;
		trimmed.samples += header.samples + header.skippedSamples;
		++trimmed.records;
	}
	if (skippedBytes == 0) {
		return {};
	}
	ring.Skip(skippedBytes);
	return trimmed;
}

} // namespace OpenA2dp::FrameRecord
