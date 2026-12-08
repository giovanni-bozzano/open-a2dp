#pragma once

// Conversions between the PCM depths the endpoint and the codecs use. Kernel-safe and
// user-mode safe: no STL, no exceptions, no allocation.

#include <OpenA2dp/Types.h>

namespace OpenA2dp::Pcm {

// Encoders take 24-bit input as 24-in-32: the 24 valid bits are the top three bytes of an
// int32 and the low byte is zero. Narrowing to 16 rounds to nearest instead of truncating, and
// saturates, because the rounded value of the largest positive 24-bit sample is one past
// INT16_MAX.
constexpr int16_t Narrow24To16(int32_t sample) noexcept
{
	const int32_t rounded = (sample >> 8) + 0x80;
	const int32_t narrowed = rounded >> 8;
	if (narrowed > 32767)
	{
		return 32767;
	}
	if (narrowed < -32768)
	{
		return -32768;
	}
	return static_cast<int16_t>(narrowed);
}

// Packed 24-bit PCM, the form a 24-bit Windows endpoint carries, stores each sample in three
// little-endian bytes with the sign in bit 23. Widening to the left-justified word the encoders
// read is one placement of those bytes: the sample's low bit lands at bit 8 and its sign at bit
// 31, so the low byte of the word stays zero.
constexpr int32_t WidenPacked24(const uint8_t* bytes) noexcept
{
	return static_cast<int32_t>((static_cast<uint32_t>(bytes[0]) << 8) |
		(static_cast<uint32_t>(bytes[1]) << 16) | (static_cast<uint32_t>(bytes[2]) << 24));
}

} // namespace OpenA2dp::Pcm
