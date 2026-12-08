#pragma once

// Driver <-> user-mode encoder service ABI (AAC).
// Kernel-safe and user-mode safe: no STL, no exceptions, no allocation.
// Layouts and IOCTL codes are versioned by kAbiVersion; the lifecycle,
// threading and failure rules are in docs/architecture/AAC-Service-Boundary.md.

#include <OpenA2dp/RingBuffer.h>
#include <OpenA2dp/Rtp.h>
#include <OpenA2dp/Types.h>

#if defined(_KERNEL_MODE)
#include <wdm.h>
#else
#include <windows.h>
#include <winioctl.h>
#endif

namespace OpenA2dp::Ioctl {

// Development baseline; driver, service and tools must come from the same build.
// No compatibility with earlier development layouts is provided. The product version itself is
// not part of the ABI: it comes from VERSION plus Git at build time (docs/BUILD.md).
constexpr uint32_t kAbiVersion = 21;

// Every OpenA2dp device instance (one per sink) exposes a control device.
// The SDDL limits access to SYSTEM and Administrators, so the rings cannot be
// mapped by other users. The device is named \Device\OpenA2dpCtl<address> and
// has the symbolic link \DosDevices\OpenA2dpCtl-<address>; the CLI and the
// service enumerate the links with QueryDosDevice and open \\.\<link>.
constexpr wchar_t kControlLinkPrefix[] = L"OpenA2dpCtl-";
constexpr uint32_t kControlAddressChars = 12;

// Device interface on the PnP device, enabled only while its control link exists (after the
// link is created, disabled once it is removed, re-enabled with it after a resume). The
// service registers for its arrival instead of polling; it is never opened.
constexpr GUID kControlArrivalInterface = {
	0x9f710239, 0x3d1c, 0x472d, {0xac, 0xd1, 0x25, 0x9c, 0x64, 0xb0, 0x9b, 0x69}};

// The largest A2DP media channel MTU (L2CAP out MTU) the driver accepts, and the largest
// AAC/LATM payload that fits in one RTP packet at it: the ISO 14496-3 bound for a stereo AAC
// access unit (768 bytes a channel), its LATM header (14 bytes at that size) and the RTP header.
// At this MTU no frame the encoder can produce is too large, so AAC runs at 320 kbps at every
// rate; a larger MTU would only make SBC packets longer. A sink that grants less is used at what
// it grants. driver/Driver.h derives its MediaMaxMtu from this value, so the two sides agree.
constexpr uint32_t kMediaMaxMtu = 2 * 768 + 14 + 12;
// The media MTU a configuration is chosen for until the channel reports its own: AVDTP picks the
// codec configuration before the media channel opens, and most sinks grant 895 bytes.
constexpr uint32_t kMediaAssumedMtu = 895;
// Media packets the transport may hold at once. A stream fills every free slot, so the count
// changes with the link; Status.packetsInFlight reports how many are out at the moment it is
// read.
constexpr uint32_t kMediaSendSlots = 8;
constexpr uint32_t kMaxFramePayload = kMediaMaxMtu - static_cast<uint32_t>(Rtp::kHeaderSize);

// One entry per codec, indexed by kCodec*: every per-codec setting has this many entries.
constexpr uint32_t kCodecCount = 6; // kCodecSbc, kCodecAptx, kCodecAac, kCodecAptxLl, kCodecAptxHd, kCodecLdac

// Real time sent ahead of the clock so the sink's jitter buffer fills before it runs dry.
// The kernel paces SBC with it and the service's AAC pacing centres the encoder on it, so
// both sides of a stream start the same distance ahead. The stored preference can shorten it
// for a low-latency profile; 0 there means this default.
constexpr uint32_t kPrerollMs = 60;
constexpr uint32_t kMinPrerollMs = 20;
constexpr uint32_t kMaxPrerollMs = 200;
constexpr uint32_t EffectivePrerollMs(uint32_t preferred) noexcept
{
	return preferred == 0 ? kPrerollMs : preferred;
}

// How long a paused endpoint keeps its stream before the driver suspends it. A pause shorter
// than this (a seek, a notification that ends) resumes without a START round trip; a longer one
// suspends, and the next play pays for START. Stored per sink; 0 means this default.
constexpr uint32_t kPauseGraceMs = 3000;
constexpr uint32_t kMinPauseGraceMs = 1000;
constexpr uint32_t kMaxPauseGraceMs = 60000;
constexpr uint32_t EffectivePauseGraceMs(uint32_t preferred) noexcept
{
	return preferred == 0 ? kPauseGraceMs : preferred;
}

// Clock span the encoder service covers with one record (aptX, aptX HD); AAC writes one record
// per access unit instead. The driver holds its pacing lead above a record, because a lead
// shorter than the interval in which the producer hands audio over cannot be served.
constexpr uint32_t kServiceRecordMs = 10; // aptX HD and LDAC records; aptX: Aptx::RecordMs

// Ring capacities, bytes (powers of two). The frame ring holds ~1.6 s at 320 kbps. PCM is sized
// by time at the widest stream the endpoint offers rather than as a count of bytes: 96 kHz
// stereo in packed 24-bit is six bytes a frame, and the ring has to hold the longest pacing lead
// the preference allows (kMaxPrerollMs) plus the trim slack, so a long lead is buffered instead
// of trimmed or dropped. At 44.1 kHz stereo that leaves about 1.4 s of headroom.
constexpr uint32_t kPcmRingBytes = 256 * 1024;
constexpr uint32_t kFrameRingBytes = 64 * 1024;

// A record is header + payload; size is exact, so records are never padded.
constexpr uint32_t kMaxFrameRecordBytes = 2048;

// AAC-LC: 1024 PCM samples per raw_data_block.
constexpr uint32_t kAacSamplesPerFrame = 1024;

// SBC and AAC values match Avdtp::CodecType. The aptX codecs cannot: AVDTP has one type for
// every vendor codec, so preferences and registration identify them by these values.
constexpr uint32_t kCodecSbc = 0x00;
constexpr uint32_t kCodecAptx = 0x01;
constexpr uint32_t kCodecAac = 0x02;
constexpr uint32_t kCodecAptxLl = 0x03;
constexpr uint32_t kCodecAptxHd = 0x04;
constexpr uint32_t kCodecLdac = 0x05;

enum class MediaState : uint32_t {
	Idle = 0,
	WaitingForEncoder = 1, // AAC configured; waiting for the first encoded frame
	Streaming = 2,
	Suspended = 3,
	Failed = 4,
};

// Status.linkMode: the ACL's power state, as the stack reported it when the status was read.
// Sniff is the one that costs a stream start a wait: the link carries packets only in its sniff
// slots, so START and the audio behind it wait for the next one.
enum class LinkMode : uint32_t {
	Unknown = 0, // no link, or the stack did not answer the query
	Active = 1,
	Hold = 2,
	Sniff = 3,
	Park = 4,
};

// WAIT_EVENT event mask.
constexpr uint32_t kEventTick = 1u << 0;        // media timer tick while AAC streams
constexpr uint32_t kEventStreamStart = 1u << 1; // AAC configured; params are valid
constexpr uint32_t kEventStreamStop = 1u << 2;  // stream stopped or suspended
constexpr uint32_t kEventDeviceGone = 1u << 3;  // device removing; close the handle

// SET_PREFERENCE flags.
constexpr uint32_t kPreferenceForceCodec = 1u << 0;

// sbcBitpool is 0 (default) or within the SBC bitpool range the selector accepts.
constexpr uint32_t kSbcMinBitpool = 2;
constexpr uint32_t kSbcMaxBitpool = 250;

// SBC allocation bits, as carried in the configured IE (SbcConfig::kAllocation*).
constexpr uint32_t kSbcAllocationLoudness = 0x01;
constexpr uint32_t kSbcAllocationSnr = 0x02;

// The SBC frame parameters a stored preference may pin; 0 means the driver default.
constexpr bool ValidSbcFrameParameters(uint32_t blocks, uint32_t subbands, uint32_t allocation) noexcept
{
	const bool blocksOk = blocks == 0 || blocks == 4 || blocks == 8 || blocks == 12 || blocks == 16;
	const bool subbandsOk = subbands == 0 || subbands == 4 || subbands == 8;
	const bool allocationOk = allocation == 0 || allocation == kSbcAllocationLoudness ||
							  allocation == kSbcAllocationSnr;
	return blocksOk && subbandsOk && allocationOk;
}

// Status.sinkCodecs bits; the codec constants above cannot be used as bits because
// kCodecSbc is 0.
constexpr uint32_t kSinkCodecSbc = 1u << 0;
constexpr uint32_t kSinkCodecAac = 1u << 1;
constexpr uint32_t kSinkCodecAptxHd = 1u << 2;
constexpr uint32_t kSinkCodecAptx = 1u << 3;
constexpr uint32_t kSinkCodecLdac = 1u << 4;
constexpr uint32_t kSinkCodecAptxLl = 1u << 5;

// Status.encoderRegistered and DEVICE_CONTEXT::EncoderRegistered hold one bit per registered
// encoder codec. Registration is per codec because each provider supplies one codec, and a
// missing provider must keep that codec out of negotiation without hiding the others.
constexpr uint32_t EncoderBit(uint32_t codec) noexcept
{
	return codec < 32 ? 1u << codec : 0;
}

// Frame record flags.
constexpr uint32_t kFrameFlagDiscontinuity = 1u << 0; // first record after a gap
constexpr uint16_t kFrameRecordMagic = 0x4B46;        // 'FK'
constexpr uint32_t kRingsMagic = 0x3241504F;          // 'OPA2'

// IOCTLs (METHOD_BUFFERED; the interface SDDL, not the IOCTL access bits,
// restricts callers to SYSTEM and Administrators).
constexpr ULONG kIoctlGetVersion = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr ULONG kIoctlRegisterEncoder = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr ULONG kIoctlMapRings = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr ULONG kIoctlWaitEvent = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr ULONG kIoctlGetStatus = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr ULONG kIoctlSetPreference = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr ULONG kIoctlGetPreference = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x806, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr ULONG kIoctlGetEndpointFormat = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x807, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr ULONG kIoctlSetEndpointFormat = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x808, METHOD_BUFFERED, FILE_ANY_ACCESS);
// Clears the counters Status reports that otherwise accumulate for the endpoint's whole life,
// so a measurement window can start without restarting the device. No input, no output.
constexpr ULONG kIoctlResetCounters = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x809, METHOD_BUFFERED, FILE_ANY_ACCESS);

// How long a caller waits for one of these requests before cancelling it. The service and the
// tools each wrap DeviceIoControl differently, but they wait on the same driver, so the bound
// is one value here instead of a copy per caller.
constexpr ULONG kIoctlTimeoutMs = 5000;

// How long a caller waits after cancelling before it stops waiting and closes the handle. Long
// enough that the driver has finished writing into the caller's buffer, short enough that a
// wedged driver does not hold a tool request or a service stop. The kernel's transport grace
// (`SendCancelGraceMs`) is a different layer and much shorter.
constexpr ULONG kCancelGraceMs = 2000;

constexpr uint32_t kBuildTypeUnknown = 0;
constexpr uint32_t kBuildTypeDebug = 1;
constexpr uint32_t kBuildTypeRelease = 2;

struct VersionInfo {
	uint32_t abiVersion;      // kAbiVersion
	uint32_t driverVersion;   // product version, packed as 0xMMmmpppp (not the INF package version)
	uint32_t maxFramePayload; // largest LATM payload accepted (kMaxFramePayload)
	uint32_t maxPcmRingBytes;
	uint32_t maxFrameRingBytes;
	uint32_t buildNumber;     // commits in the history the binary was built from; 0 outside Git
	uint32_t dirty;           // 1 when the working tree had tracked changes at build time
	char commit[8];           // short commit the binary was built from, NUL-terminated
	uint32_t buildType;       // kBuildTypeDebug or kBuildTypeRelease; 0 when unknown
	uint32_t reserved[2];
};

static_assert(sizeof(VersionInfo) == 48, "VersionInfo layout is part of the driver/CLI ABI");

struct RegisterEncoderIn {
	uint32_t abiVersion;       // must equal kAbiVersion
	uint32_t codec;            // kCodecAac, kCodecAptx, kCodecAptxLl, kCodecAptxHd or kCodecLdac
	uint32_t maxFramePayload;  // service limit; 0 = no limit (driver clamps)
	uint32_t reserved;
};

struct RegisterEncoderOut {
	uint32_t abiVersion;
	uint32_t codec;
	uint32_t maxFramePayload; // authoritative limit for the frame payload
	uint32_t pcmSampleRate;   // endpoint rate Windows opened (44100 or 48000)
	uint32_t pcmChannels;     // 1 or 2
	// Valid bits per sample in the PCM ring: 16 is int16, 24 is packed 24-bit (three bytes a
	// sample, sign in bit 23). The ring carries the endpoint's depth, so a service encoder
	// that wants another depth widens or narrows it.
	uint32_t pcmValidBits;
	uint32_t reserved[2];
};

// Output of MAP_RINGS: one user mapping holding both rings and their headers.
// Offsets are relative to userBase. The driver keeps its own kernel VA.
struct SharedRings {
	uint32_t magic; // kRingsMagic
	uint32_t abiVersion;
	uint32_t totalBytes;
	uint32_t pcmHeaderOffset;
	uint32_t pcmDataOffset;
	uint32_t pcmCapacity;
	uint32_t frameHeaderOffset;
	uint32_t frameDataOffset;
	uint32_t frameCapacity;
	uint32_t reserved0;
	uint64_t userBase;
};

// One AAC/LATM AudioMuxElement per record and per RTP packet.
// Producer (service) writes header and payload in a single RingBuffer::Write.
// size is the exact record length (header + payload), so the payload length is
// size - sizeof(FrameRecordHeader).
struct FrameRecordHeader {
	uint16_t magic;   // kFrameRecordMagic
	uint16_t size;    // whole record including this header
	uint32_t samples; // PCM samples covered (kAacSamplesPerFrame)
	// How much of that PCM the service had to zero-fill because the ring was short - the gap
	// the listener hears, per channel. Carrying it with the record is what lets the driver count
	// silence the service inserts like any other underrun, instead of leaving it in the service's
	// own statistics where only a log line could see it.
	uint32_t silenceSamples;
	// Clock the service skipped right before this record when it restarted its lead
	// (LatencyBudget::RestartAt): at its start, or after a stall left it further behind than the
	// sink can buffer. The driver moves the RTP timestamp past it, so the sink sees one gap where
	// the audio was lost instead of a seamless timeline.
	uint32_t skippedSamples;
	uint32_t flags; // kFrameFlag*
};

struct WaitEventOut {
	uint32_t events; // kEvent*
	MediaState state;
	uint32_t codec;
	uint32_t sampleRate;
	uint32_t channels;
	uint32_t bitrate;
	uint32_t objectType;
	uint32_t pcmValidBits; // depth the PCM ring carries, as in RegisterEncoderOut
	// Pacing lead the service must centre its records on, from the stored preference. It is
	// the same distance the kernel paces SBC with, so the two paths behave alike.
	uint32_t prerollMs;
	// LDAC encode quality (0 = high, 1 = standard, 2 = mobile). It is a local setting, so the
	// service builds its encoder with this rather than negotiating it; 0 for every other
	// codec.
	uint32_t ldacQuality;
	// 1 while Windows runs the endpoint, as of the tick this event carries. A paused endpoint
	// renders nothing, so what the service pads meanwhile only keeps the stream's place.
	uint32_t endpointRunning;
};

// Length of Status.sinkName, UTF-16 including the terminator. The driver captured the name
// from the sink once, the same one the endpoint is named after; a longer name is cut to fit.
constexpr uint32_t kSinkNameChars = 64;

struct Status {
	uint32_t abiVersion;
	uint32_t avdtpState; // Avdtp::SessionState
	MediaState mediaState;
	// 1 while Windows is clocking the render stream. A session can be Open while it does, and
	// Streaming only ever follows it, so this is the half of the state the AVDTP lines hide.
	uint32_t endpointRunning;
	// How many formats the endpoint lists now, and how many stream formats it refused since the
	// device started, with the last one refused. A player that is refused a stream is silent
	// without any error reaching the user, so both are part of the report.
	uint32_t listedFormats;
	// One bit per render format index (kRenderFormat* below) the endpoint lists now, and the
	// index of the entry Windows opens the shared-mode stream with: the list is rotated so that
	// entry leads.
	uint32_t listedFormatMask;
	uint32_t firstListedFormat;
	uint32_t refusedStreams;
	uint32_t refusedRate;
	uint32_t refusedChannels;
	uint32_t refusedBits;
	// Endpoint rebuilds asked for by a format change, and whether the sink jack is reported
	// unplugged right now: Windows opens no stream at all while it is, and that is silence
	// with nothing in the session to show for it.
	uint32_t jackFlaps;
	uint32_t jackUnplugged;
	uint32_t codec;
	uint32_t sampleRate;
	uint32_t channels;
	uint32_t bitrate;
	uint32_t objectType;
	uint32_t encoderRegistered; // EncoderBit() per registered codec; 0 = none
	uint32_t pcmBufferedBytes;
	uint32_t pcmCapacity;
	uint32_t frameBufferedBytes;
	uint32_t frameCapacity;
	// Buffered media in milliseconds: how far the stream is behind live audio, derived from
	// the ring fills. `pcmTrimmedBytes` counts audio already discarded to keep that bounded,
	// so a non-zero value means the stream recovered from a stall instead of playing late.
	uint32_t pcmBufferedMs;
	uint32_t frameBufferedMs;
	// Media sends the transport holds right now. It is not a fixed number: each pacer submits
	// a packet per free send slot, so a healthy stream holds one or two and a stalled link lets
	// the count climb to kMediaSendSlots.
	uint32_t packetsInFlight;
	// The most sends seen in the transport at once since the counters were reset. A status poll
	// lands between sends on a link that completes quickly, so this is what shows a start or a
	// stall that filled the slots.
	uint32_t packetsInFlightPeak;
	// Pacing lead the running stream is sent ahead of the media clock by, and the worst
	// driver-side latency (lead plus both ring fills) seen since the counters were reset, so a
	// transient backlog spike is still visible after the stream trimmed back to live.
	uint32_t pacingLeadMs;
	uint32_t latencyPeakMs;
	// Worst gaps since the counters were reset, on the same reset as latencyPeakMs: the interval
	// between two PCM copies that carried audio, between two encoded records the pacer consumed,
	// and how long one media send stayed with the transport. They are the margin the lead needed
	// - a cause - where the counters below are what a margin that was too short cost.
	uint32_t worstRenderGapMs;
	uint32_t worstServiceGapMs;
	uint32_t worstSendMs;
	// How the worst send divides: time with the transport (the Bluetooth link and controller),
	// and time from its completion until the media work item ran (scheduling and lock wait).
	// Only the first is the link; a large second value means the machine starved the work item.
	uint32_t worstSendTransportMs;
	uint32_t worstSendResumeMs;
	// The link's power state now, and how long the last request to bring it out of sniff took
	// to complete. A link in sniff is why a start can be slow with nothing else to show for it.
	uint32_t linkMode;   // LinkMode
	uint32_t lastWakeMs; // 0 = no wake requested since the driver loaded
	uint32_t lastError; // NTSTATUS of the last media failure, 0 if none
	// Codec chosen by the last AVDTP negotiation (0 = none yet). It is valid
	// before streaming starts, unlike `codec`, which is set by MediaStart.
	uint32_t negotiatedCodec;
	uint32_t preferenceFlags; // kPreference*
	uint32_t preferenceCodec; // kCodec*
	// The media channel MTU the sink granted, 0 while no channel is open, and the AAC bitrate
	// one packet carries at the endpoint's sample rate: at that MTU, or at kMediaAssumedMtu
	// before a channel reported one. The bitrate limit is independent of the codec in use.
	uint32_t mediaMtu;
	uint32_t bitrateLimit;
	// Formats the sink advertised in the last discovery, 0 until one ran: a bit per SBC rate
	// (1 = 44100 Hz, 2 = 48000 Hz, 4 = 32000 Hz, 8 = 16000 Hz) and a bit per channel count
	// (1 = mono, 2 = stereo). A supported endpoint format has to be covered by both masks.
	uint32_t sinkRates;
	uint32_t sinkChannels;
	// kSinkCodec* bits for the codecs the sink advertised in the last discovery, 0 until
	// one ran. SBC is mandatory, so it is only ever clear before the first discovery.
	uint32_t sinkCodecs;
	// The endpoint format setting that applies now (SET/GET_ENDPOINT_FORMAT): 0/0 when the codec
	// choice is automatic, otherwise the forced codec's own entry. Mirrored here so a status
	// report shows it without a second IOCTL.
	uint32_t endpointRate;
	uint32_t endpointChannels;
	// Counters, 64-bit because they accumulate across streams: they cover the endpoint's whole
	// life until kIoctlResetCounters clears them, so a soak reports audio discarded and packets
	// sent since the device started or since the last reset. The wire RTP sequence beside them
	// is the 16-bit one and wraps in minutes. They are grouped past the byte, format and setting
	// fields so each keeps 8-byte alignment without padding the record.
	//
	// `pcmDroppedBytes` is the loss `pcmTrimmedBytes` cannot describe: audio the copy missed
	// because it ran later than the engine's own buffer or because the ring was full. Audio
	// deliberately discarded at a run or format boundary is not counted. `serviceSilenceSamples`
	// is the other half: PCM the encoder service zero-filled because the ring was short. Both are
	// audible and neither is a trim.
	uint64_t pcmTrimmedBytes;
	uint64_t framesTrimmed; // encoded records dropped to stay near live
	uint64_t packetsSent;
	uint64_t framesDropped;
	uint64_t underruns; // SBC: PCM underrun; AAC: no record available on a tick
	uint64_t sendFailures;
	uint64_t pcmDroppedBytes;      // endpoint PCM the copy missed or could not fit
	uint64_t serviceSilenceSamples; // PCM the encoder service zero-filled (per channel)
	// The sink's Bluetooth name, so a tool can show the sink as "name (address)" without
	// asking the Bluetooth stack; empty until the sink reported one.
	wchar_t sinkName[kSinkNameChars];
};

// aptX HD takes 24-bit input. A 16-bit endpoint is what Windows creates reliably, and the
// encoder expands it exactly to the 24-bit words (one left shift of the same sample), so
// 16-bit is the default; 24 makes the endpoint list packed 24-bit instead, so Windows hands
// the encoder its full 24-bit samples.
constexpr uint32_t kHdBitDepth16 = 16;
constexpr uint32_t kHdBitDepth24 = 24;
constexpr uint32_t EffectiveHdBitDepth(uint32_t stored) noexcept
{
	return stored == 0 ? kHdBitDepth16 : stored;
}

struct Preference {
	uint32_t abiVersion;
	uint32_t flags;            // kPreference*
	uint32_t codec;            // kCodec*
	uint32_t aacBitrate;       // 0 = driver default (highest supported <= sink max)
	uint32_t sbcBitpool;       // 0 = driver default; clamped to the sink's range
	uint32_t sbcBlocks;        // 0 = driver default; 4, 8, 12 or 16 blocks per frame
	uint32_t sbcSubbands;      // 0 = driver default; 4 or 8 subbands
	uint32_t sbcAllocation;    // 0 = driver default; kSbcAllocation*
	// Pacing leads in milliseconds, indexed by kCodec*: how far ahead of the media clock that
	// codec's stream is sent. 0 is kPrerollMs, otherwise kMinPrerollMs..kMaxPrerollMs. A
	// shorter lead lowers latency by spending the sink's jitter margin; the lead a codec needs
	// follows its packet size, so each codec keeps its own.
	uint32_t prerollMs[kCodecCount];
	// Most SBC frames one media packet carries: 0 fills the packet (the MTU decides), 1..15 caps
	// it so a packet carries less audio (shorter packets, more of them). AAC and the aptX codecs
	// send one access unit per packet and are unaffected.
	uint32_t sbcFramesPerPacket;
	// LDAC encode quality: 0 = high (990 kbps), 1 = standard, 2 = mobile. The mode is not in
	// the A2DP IE, so both ends stay in step without negotiating it.
	uint32_t ldacQuality;
	// aptX HD's input depth: 0 = kHdBitDepth16, otherwise kHdBitDepth16 or kHdBitDepth24. At 16
	// the endpoint stays 16-bit and the encoder expands each sample; at 24 the endpoint lists
	// packed 24-bit and the encoder widens each sample unchanged.
	uint32_t aptxHdBitDepth;
	// How long a paused endpoint keeps each codec's stream before it is suspended, in
	// milliseconds, indexed by kCodec*: 0 is kPauseGraceMs, otherwise
	// kMinPauseGraceMs..kMaxPauseGraceMs. A longer grace turns a short break into a resume of
	// the running stream instead of a START.
	uint32_t pauseGraceMs[kCodecCount];
};

// The PCM format the render endpoint is pinned to, one entry per codec and indexed by
// kCodec*: sampleRate[i] and channels[i] are the format codec i's streams are played at, and
// 0/0 leaves that codec automatic, which offers every format it can play. Windows opens the
// shared-mode stream with the first format the endpoint lists and ignores the Sound-settings
// pick, so a pinned format is offered alone: that is the only way the format the user wants is
// the one the engine plays. An entry applies while its codec is the one in use, so pinning
// 96 kHz for LDAC leaves SBC its own rate instead of making the two conflict.
struct EndpointFormat {
	uint32_t abiVersion;
	uint32_t reserved;
	uint32_t sampleRate[kCodecCount]; // 0 = automatic, else one of kEndpointRates
	uint32_t channels[kCodecCount];   // 0 = automatic, 1 or 2 otherwise
};

// The PCM rates the render endpoint offers, in the order it prefers them: 44.1 kHz leads
// because Windows plays the first listed format. Together they cover every rate an encoder
// here can take - SBC's 16, 32, 44.1 and 48 kHz, AAC's 32, 44.1 and 48, and LDAC's 44.1, 48,
// 88.2 and 96 - and the driver lists one of them only while a codec can actually play it.
constexpr uint32_t kEndpointRates[] = {44100, 48000, 88200, 96000, 32000, 16000};
constexpr uint32_t kEndpointRateCount = sizeof(kEndpointRates) / sizeof(kEndpointRates[0]);

// The channel counts and sample depths the endpoint lists, in order. With kEndpointRates they
// form the render format table: rate-major, then channel count, then depth (the fastest).
// Status.listedFormatMask has one bit per entry, and firstListedFormat names the entry the
// shared-mode engine opens.
constexpr uint32_t kRenderChannels[] = {2, 1};
constexpr uint32_t kRenderChannelCount = sizeof(kRenderChannels) / sizeof(kRenderChannels[0]);
constexpr uint32_t kRenderValidBits[] = {16, 24};
constexpr uint32_t kRenderDepthCount = sizeof(kRenderValidBits) / sizeof(kRenderValidBits[0]);
constexpr uint32_t kRenderFormatsPerRate = kRenderChannelCount * kRenderDepthCount;
constexpr uint32_t kRenderFormatCount = kEndpointRateCount * kRenderFormatsPerRate;
static_assert(kRenderFormatCount <= 32, "Status.listedFormatMask holds one bit per render format");
constexpr uint32_t RenderFormatRate(uint32_t index) noexcept
{
	return kEndpointRates[index / kRenderFormatsPerRate];
}
constexpr uint32_t RenderFormatChannels(uint32_t index) noexcept
{
	return kRenderChannels[(index / kRenderDepthCount) % kRenderChannelCount];
}
constexpr uint32_t RenderFormatValidBits(uint32_t index) noexcept
{
	return kRenderValidBits[index % kRenderDepthCount];
}

constexpr bool EndpointRateSupported(uint32_t sampleRate) noexcept
{
	for (uint32_t i = 0; i < kEndpointRateCount; ++i)
	{
		if (kEndpointRates[i] == sampleRate)
		{
			return true;
		}
	}
	return false;
}

// One codec's entry: both fields zero (automatic) or a rate the endpoint offers with one or
// two channels.
constexpr bool ValidEndpointSelection(uint32_t sampleRate, uint32_t channels) noexcept
{
	if (sampleRate == 0 || channels == 0)
	{
		return sampleRate == 0 && channels == 0;
	}
	return EndpointRateSupported(sampleRate) && (channels == 1 || channels == 2);
}

constexpr bool ValidEndpointFormat(const EndpointFormat& format) noexcept
{
	for (uint32_t codec = 0; codec < kCodecCount; ++codec)
	{
		if (!ValidEndpointSelection(format.sampleRate[codec], format.channels[codec]))
		{
			return false;
		}
	}
	return true;
}

static_assert(kCodecCount == kCodecLdac + 1, "every codec has an endpoint format entry");
static_assert(sizeof(EndpointFormat) == 56, "EndpointFormat layout is part of the driver/CLI ABI");

// Range SbcFramesPerPacket accepts (see SbcFrame::kMaxFramesPerPacket).
constexpr uint32_t kSbcMinFramesPerPacket = 1;
constexpr uint32_t kSbcMaxFramesPerPacket = 15;

// A hand-edited or stale store must not force a configuration the driver cannot serve.
// The driver and the CLI share this, so a rejected preference never leaves an endpoint
// without a render format.
constexpr bool ValidPreference(const Preference& preference) noexcept
{
	if ((preference.flags & ~kPreferenceForceCodec) != 0)
	{
		return false;
	}
	if (preference.sbcBitpool != 0 &&
		(preference.sbcBitpool < kSbcMinBitpool || preference.sbcBitpool > kSbcMaxBitpool))
	{
		return false;
	}
	if (!ValidSbcFrameParameters(preference.sbcBlocks, preference.sbcSubbands, preference.sbcAllocation))
	{
		return false;
	}
	for (const uint32_t preroll : preference.prerollMs)
	{
		if (preroll != 0 && (preroll < kMinPrerollMs || preroll > kMaxPrerollMs))
		{
			return false;
		}
	}
	if (preference.sbcFramesPerPacket != 0 && (preference.sbcFramesPerPacket < kSbcMinFramesPerPacket ||
												 preference.sbcFramesPerPacket > kSbcMaxFramesPerPacket))
	{
		return false;
	}
	if (preference.ldacQuality > 2)
	{
		return false;
	}
	if (preference.aptxHdBitDepth != 0 && preference.aptxHdBitDepth != kHdBitDepth16 &&
		preference.aptxHdBitDepth != kHdBitDepth24)
	{
		return false;
	}
	for (const uint32_t grace : preference.pauseGraceMs)
	{
		if (grace != 0 && (grace < kMinPauseGraceMs || grace > kMaxPauseGraceMs))
		{
			return false;
		}
	}
	if ((preference.flags & kPreferenceForceCodec) == 0)
	{
		return true;
	}
	return preference.codec == kCodecSbc || preference.codec == kCodecAptx ||
		   preference.codec == kCodecAac || preference.codec == kCodecAptxHd ||
		   preference.codec == kCodecLdac || preference.codec == kCodecAptxLl;
}

static_assert(sizeof(Preference) == 92, "Preference layout is part of the driver/CLI ABI");

static_assert(sizeof(RegisterEncoderOut) == 32, "RegisterEncoderOut layout is part of the ABI");
static_assert(sizeof(WaitEventOut) == 44, "WaitEventOut layout is part of the ABI");
static_assert(sizeof(SharedRings) == 48, "SharedRings layout is part of the driver/service ABI");
static_assert(sizeof(FrameRecordHeader) == 20, "FrameRecordHeader layout is part of the ABI");
static_assert(sizeof(Status) == 384, "Status layout is part of the driver/CLI ABI");
static_assert(kMaxFrameRecordBytes >= kMaxFramePayload + sizeof(FrameRecordHeader),
			  "a maximum-size frame must fit in one record");

} // namespace OpenA2dp::Ioctl
