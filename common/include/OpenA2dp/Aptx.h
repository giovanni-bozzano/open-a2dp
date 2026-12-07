#pragma once

// Classic aptX identifiers and codec-specific IE helpers, shared by the driver (which
// advertises and negotiates the codec) and the codec library (which encodes it). Kernel-safe:
// no STL, no exceptions, no allocation.

#include <OpenA2dp/Avdtp.h>
#include <OpenA2dp/VendorAptx.h>

namespace OpenA2dp::Aptx {

constexpr uint32_t kVendorId = 0x0000004F;
constexpr uint16_t kCodecId = 0x0001;
// Vendor and codec IDs and the rate byte; classic has no reserved bytes.
constexpr size_t kIeLength = 7;

using VendorAptx::kChannelMask;
using VendorAptx::kChannelMono;
using VendorAptx::kChannelStereo;
using VendorAptx::kSampleRate44100;
using VendorAptx::kSampleRate48000;
using VendorAptx::kSampleRateMask;

// Four samples per channel become four bytes: a 16-bit codeword per channel.
constexpr uint32_t kSamplesPerFrame = 4;
constexpr size_t kFrameBytes = 4;
constexpr uint16_t kBitsPerSample = 16;

// The audio one classic aptX packet carries: AOSP's packet interval, 15 ms at 44.1 kHz and 14 ms
// at 48 kHz, which fills one 2-DH5 baseband packet (660 and 672 bytes; aptX has no RTP header).
// The stream keeps one packet in flight, so a shorter packet means more sends per second, and a
// link that holds one send for tens of milliseconds then cannot catch up before the backlog is
// trimmed.
constexpr uint32_t kMaxRecordMs = 15;
constexpr uint32_t RecordMs(uint32_t sampleRate) noexcept
{
	return sampleRate == 48000 ? 14u : kMaxRecordMs;
}

constexpr bool ParseIe(const uint8_t* ie, size_t length, uint8_t& capabilities) noexcept
{
	return VendorAptx::ParseIe(kVendorId, kCodecId, kIeLength, ie, length, capabilities);
}

constexpr void WriteIe(uint8_t sampleRateBits, uint8_t* ie) noexcept
{
	VendorAptx::WriteIe(kVendorId, kCodecId, kIeLength, sampleRateBits, ie);
}

constexpr uint8_t ValidateIe(const uint8_t* ie, size_t length) noexcept
{
	return VendorAptx::ValidateIe(kVendorId, kCodecId, kIeLength, ie, length);
}

} // namespace OpenA2dp::Aptx
