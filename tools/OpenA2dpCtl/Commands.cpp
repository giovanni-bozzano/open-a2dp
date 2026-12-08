#include "CliInternal.h"

#include "common/SinkDriver.h"
#include "common/StatusReport.h"
#include "common/Text.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <io.h>
#include <string>
#include <vector>

namespace OpenA2dp::Cli {

using namespace OpenA2dp;
using namespace OpenA2dp::Tools;

bool IsDecimal(const std::string& text)
{
	if (text.empty())
	{
		return false;
	}
	for (const char c : text)
	{
		if (c < '0' || c > '9')
		{
			return false;
		}
	}
	return true;
}

std::string DeviceLabel(const Device& device)
{
	return "Device " + FormatAddress(device.reference);
}

bool FindDevice(const std::vector<Device>& devices, const std::string& spec, size_t& index, std::string& error)
{
	if (devices.empty())
	{
		error = "no OpenA2DP devices found (is the driver bound to a paired sink?)";
		return false;
	}
	if (spec.empty())
	{
		if (devices.size() == 1)
		{
			index = 0;
			return true;
		}
		error = "multiple OpenA2DP devices; select one with --device";
		return false;
	}
	std::string normalized;
	for (const char c : spec)
	{
		if (c != ':' && c != '-')
		{
			normalized.push_back(c);
		}
	}
	if (IsHex12(normalized))
	{
		const std::string wanted = Lower(normalized);
		for (size_t i = 0; i < devices.size(); ++i)
		{
			if (Lower(devices[i].reference) == wanted)
			{
				index = i;
				return true;
			}
		}
		error = "no device with address " + FormatAddress(normalized);
		return false;
	}
	if (IsDecimal(spec))
	{
		const unsigned long number = std::strtoul(spec.c_str(), nullptr, 10);
		if (number >= 1 && number <= devices.size())
		{
			index = static_cast<size_t>(number - 1);
			return true;
		}
		error = "device index out of range (1-" + std::to_string(devices.size()) + ")";
		return false;
	}

	const std::string wanted = Lower(normalized);
	size_t match = devices.size();
	for (size_t i = 0; i < devices.size(); ++i)
	{
		if (Lower(devices[i].reference).find(wanted) != std::string::npos)
		{
			if (match != devices.size())
			{
				error = "partial address matches more than one device; use the full address or index";
				return false;
			}
			match = i;
		}
	}
	if (match == devices.size())
	{
		error = "no device matches '" + spec + "'";
		return false;
	}
	index = match;
	return true;
}

std::string EndpointFormatText(const Ioctl::EndpointFormat& format)
{
	std::string text;
	for (uint32_t codec = 0; codec < Ioctl::kCodecCount; ++codec)
	{
		if (format.sampleRate[codec] == 0)
		{
			continue;
		}
		if (!text.empty())
		{
			text += ", ";
		}
		text += std::string(CodecName(codec)) + " " + std::to_string(format.sampleRate[codec]) + " Hz " +
				std::to_string(format.channels[codec]) + " ch";
	}
	return text.empty() ? std::string("automatic (each codec plays every format it can)") : text;
}

// The codec an argument names, or -1.
int CodecIndexOf(const std::string& name)
{
	if (name == "sbc")
	{
		return static_cast<int>(Ioctl::kCodecSbc);
	}
	if (name == "aac")
	{
		return static_cast<int>(Ioctl::kCodecAac);
	}
	if (name == "aptx")
	{
		return static_cast<int>(Ioctl::kCodecAptx);
	}
	if (name == "aptxhd")
	{
		return static_cast<int>(Ioctl::kCodecAptxHd);
	}
	if (name == "aptxll")
	{
		return static_cast<int>(Ioctl::kCodecAptxLl);
	}
	return name == "ldac" ? static_cast<int>(Ioctl::kCodecLdac) : -1;
}

// Prints the report the settings window shows, so a paste from either one is comparable.
void PrintStatus(const Device& device, HANDLE handle, const Ioctl::Status& status,
				 const Ioctl::Preference& preference, bool verbose)
{
	// The version block is informational: a failed read never hides the status.
	Ioctl::VersionInfo version = {};
	std::string ignored;
	const bool hasVersion = ReadVersion(handle, version, ignored);

	Tools::StatusReportInput input;
	input.title = DeviceLabel(device);
	input.status = &status;
	input.preference = &preference;
	input.version = hasVersion ? &version : nullptr;
	input.verbose = verbose;
	const std::string report = Tools::BuildStatusReport(input);
	std::fputs(report.c_str(), stdout);
}

int CommandStatus(const std::vector<Device>& devices, const std::string& spec, bool watch, unsigned interval,
				  bool verbose)
{
	size_t index = 0;
	std::string error;
	if (!FindDevice(devices, spec, index, error))
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 2;
	}
	const Device& device = devices[index];
	const HANDLE handle = OpenControl(device, error);
	if (handle == INVALID_HANDLE_VALUE)
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}

	const bool clear = watch && _isatty(_fileno(stdout)) != 0;
	int result = 0;
	do
	{
		Ioctl::Status status = {};
		Ioctl::Preference preference = {};
		if (!ReadStatus(handle, status, error) || !ReadPreference(handle, preference, error))
		{
			std::fprintf(stderr, "%s\n", error.c_str());
			result = 1;
			break;
		}
		if (clear)
		{
			std::printf("\x1b[2J\x1b[H");
		}
		PrintStatus(device, handle, status, preference, verbose);
		if (watch)
		{
			std::fflush(stdout);
			Sleep(interval);
		}
	} while (watch);

	CloseHandle(handle);
	return result;
}

int CommandList(const std::vector<Device>& devices)
{
	if (devices.empty())
	{
		std::printf("No OpenA2DP devices found.\n");
		return 1;
	}

	// One row per sink: "<name> (<address>)" like the configuration tool, then the link
	// state and the codec, so a name reads the same in both places.
	std::vector<std::string> sinks;
	std::vector<std::string> states;
	std::vector<std::string> codecs;
	size_t sinkWidth = std::strlen("sink");
	size_t stateWidth = std::strlen("AVDTP");
	for (const Device& device : devices)
	{
		std::string sink = FormatAddress(device.reference);
		std::string state = "unavailable";
		std::string codec = "-";
		std::string error;
		const HANDLE handle = OpenControl(device, error);
		if (handle != INVALID_HANDLE_VALUE)
		{
			Ioctl::Status status = {};
			if (ReadStatus(handle, status, error))
			{
				if (status.sinkName[0] != L'\0')
				{
					sink = Utf8(status.sinkName) + " (" + sink + ")";
				}
				state = AvdtpStateName(status.avdtpState);
				if (status.mediaState == Ioctl::MediaState::Streaming && status.codec == 0)
				{
					codec = "SBC";
				}
				else if (status.codec != 0)
				{
					codec = CodecName(status.codec);
				}
				else if (status.negotiatedCodec != 0)
				{
					codec = std::string(CodecName(status.negotiatedCodec)) + "*";
				}
				else
				{
					codec = "none";
				}
			}
			CloseHandle(handle);
		}
		sinkWidth = (std::max)(sinkWidth, sink.size());
		stateWidth = (std::max)(stateWidth, state.size());
		sinks.push_back(std::move(sink));
		states.push_back(std::move(state));
		codecs.push_back(std::move(codec));
	}

	std::printf("%-3s %-*s %-*s %s\n", "#", static_cast<int>(sinkWidth), "sink", static_cast<int>(stateWidth),
				"AVDTP", "codec");
	for (size_t i = 0; i < sinks.size(); ++i)
	{
		std::printf("%-3u %-*s %-*s %s\n", static_cast<unsigned>(i + 1), static_cast<int>(sinkWidth),
					sinks[i].c_str(), static_cast<int>(stateWidth), states[i].c_str(), codecs[i].c_str());
	}
	std::printf("\n* negotiated but not streaming\n");
	return 0;
}

int CommandVersion(const std::vector<Device>& devices, const std::string& spec)
{
	size_t index = 0;
	std::string error;
	if (!FindDevice(devices, spec, index, error))
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 2;
	}
	const Device& device = devices[index];
	const HANDLE handle = OpenControl(device, error);
	if (handle == INVALID_HANDLE_VALUE)
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}

	Ioctl::VersionInfo version = {};
	const bool ok = ReadVersion(handle, version, error);
	CloseHandle(handle);
	if (!ok)
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}

	std::printf("%s\n", DeviceLabel(device).c_str());
	const char* const buildType = BuildTypeText(version.buildType);
	if (buildType != nullptr)
	{
		std::printf("  driver          %s (%s, build %u)\n",
			DriverIdentityText(version).c_str(), buildType, version.buildNumber);
	}
	else
	{
		std::printf("  driver          %s (build %u)\n",
			DriverIdentityText(version).c_str(), version.buildNumber);
	}
	std::printf("  ABI             %u (tool expects %u)\n", version.abiVersion, Ioctl::kAbiVersion);
	std::printf("  max frame       %u B\n", version.maxFramePayload);
	std::printf("  rings           PCM %u B, frames %u B\n", version.maxPcmRingBytes, version.maxFrameRingBytes);
	return 0;
}

int CommandCodec(const std::vector<Device>& devices, const std::string& spec, const std::string& codecArg,
				 const PreferenceOverrides& overrides)
{
	const bool isAptxHd = codecArg == "aptxhd" || codecArg == "aptx-hd";
	const bool isAptx = codecArg == "aptx";
	const bool isAptxLl = codecArg == "aptxll";
	const bool isLdac = codecArg == "ldac";
	if (!codecArg.empty() && codecArg != "auto" && codecArg != "sbc" && codecArg != "aac" && !isAptx &&
		!isAptxHd && !isAptxLl && !isLdac)
	{
		std::fprintf(stderr, "unknown codec '%s'; use auto, sbc, aac, aptx, aptxll, aptxhd or ldac\n",
			codecArg.c_str());
		return 2;
	}

	size_t index = 0;
	std::string error;
	if (!FindDevice(devices, spec, index, error))
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 2;
	}
	const Device& device = devices[index];
	const HANDLE handle = OpenControl(device, error);
	if (handle == INVALID_HANDLE_VALUE)
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}

	// What the sink reported in the last discovery decides which of the requested values
	// can work at all. A codec or format it does not advertise is refused here, with what
	// it does advertise, rather than stored as a preference the driver could never select.
	Ioctl::Status sink = {};
	if (!ReadStatus(handle, sink, error))
	{
		CloseHandle(handle);
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}
	if (codecArg == "aac" && sink.sinkCodecs != 0 && (sink.sinkCodecs & Ioctl::kSinkCodecAac) == 0)
	{
		CloseHandle(handle);
		std::fprintf(stderr,
					 "the sink does not advertise AAC (it offers %s); use `codec auto` or `codec sbc`. "
					 "No preference was stored.\n",
				CodecListText(sink.sinkCodecs).c_str());
		return 1;
	}
	if (isAptx && sink.sinkCodecs != 0 && (sink.sinkCodecs & Ioctl::kSinkCodecAptx) == 0)
	{
		CloseHandle(handle);
		std::fprintf(stderr,
					 "the sink does not advertise aptX (it offers %s); use `codec auto` or `codec sbc`. "
					 "No preference was stored.\n",
				CodecListText(sink.sinkCodecs).c_str());
		return 1;
	}
	if (isAptxHd && sink.sinkCodecs != 0 && (sink.sinkCodecs & Ioctl::kSinkCodecAptxHd) == 0)
	{
		CloseHandle(handle);
		std::fprintf(stderr,
					 "the sink does not advertise aptX HD (it offers %s); use `codec auto` or `codec sbc`. "
					 "No preference was stored.\n",
				CodecListText(sink.sinkCodecs).c_str());
		return 1;
	}
	if (codecArg == "aptxll" && sink.sinkCodecs != 0 && (sink.sinkCodecs & Ioctl::kSinkCodecAptxLl) == 0)
	{
		CloseHandle(handle);
		std::fprintf(stderr,
					 "the sink does not advertise aptX LL (it offers %s); use `codec auto` or `codec sbc`. "
					 "No preference was stored.\n",
				CodecListText(sink.sinkCodecs).c_str());
		return 1;
	}
	if (isLdac && sink.sinkCodecs != 0 && (sink.sinkCodecs & Ioctl::kSinkCodecLdac) == 0)
	{
		CloseHandle(handle);
		std::fprintf(stderr,
					 "the sink does not advertise LDAC (it offers %s); use `codec auto` or `codec sbc`. "
					 "No preference was stored.\n",
				CodecListText(sink.sinkCodecs).c_str());
		return 1;
	}

	// Start from the stored preference so a codec change keeps the parameters that
	// the command does not name.
	Ioctl::Preference preference = {};
	if (!ReadPreference(handle, preference, error))
	{
		CloseHandle(handle);
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}
	preference.abiVersion = Ioctl::kAbiVersion;
	// A per-codec setting applies to the codec the command names, or to the one in use when it
	// names none. The stored selection decides first; without one the stream's codec does.
	Ioctl::Status before = {};
	if (!ReadStatus(handle, before, error))
	{
		CloseHandle(handle);
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}
	// No codec name keeps the stored selection.
	if (codecArg == "auto")
	{
		preference.flags = 0;
		preference.codec = 0;
	}
	else if (!codecArg.empty())
	{
		preference.flags = Ioctl::kPreferenceForceCodec;
		preference.codec = isLdac ? Ioctl::kCodecLdac
			: isAptxHd ? Ioctl::kCodecAptxHd
			: isAptx ? Ioctl::kCodecAptx
			: isAptxLl ? Ioctl::kCodecAptxLl
			: codecArg == "aac"
			? Ioctl::kCodecAac
			: Ioctl::kCodecSbc;
	}
	// LL's record and sink buffer are 2 ms, so the driver forces its own lead. Storing a preroll
	// that would be ignored is worse than refusing the combination.
	const bool llSelected = (preference.flags & Ioctl::kPreferenceForceCodec) != 0 &&
							preference.codec == Ioctl::kCodecAptxLl;
	const uint32_t targetCodec = llSelected ? Ioctl::kCodecAptxLl
			: (preference.flags & Ioctl::kPreferenceForceCodec) != 0 ? preference.codec
			: before.negotiatedCodec < Ioctl::kCodecCount ? before.negotiatedCodec
			: Ioctl::kCodecSbc;
	if (targetCodec == Ioctl::kCodecAptxLl && overrides.hasPreroll)
	{
		CloseHandle(handle);
		std::fprintf(stderr, "aptX LL has a fixed pacing lead; --preroll does not apply to it. "
							 "No preference was stored.\n");
		return 2;
	}
	if (overrides.hasBitrate)
	{
		preference.aacBitrate = overrides.bitrate;
	}
	if (overrides.hasBitpool)
	{
		preference.sbcBitpool = overrides.bitpool;
	}
	if (overrides.hasBlocks)
	{
		preference.sbcBlocks = overrides.blocks;
	}
	if (overrides.hasSubbands)
	{
		preference.sbcSubbands = overrides.subbands;
	}
	if (overrides.hasAllocation)
	{
		preference.sbcAllocation = overrides.allocation;
	}
	if (overrides.hasLdacQuality)
	{
		preference.ldacQuality = overrides.ldacQuality;
	}
	if (overrides.hasHdDepth)
	{
		preference.aptxHdBitDepth = overrides.hdDepth;
	}
	if (overrides.hasPreroll)
	{
		preference.prerollMs[targetCodec] = overrides.preroll;
	}
	if (overrides.hasPauseGrace)
	{
		preference.pauseGraceMs[targetCodec] = overrides.pauseGrace;
	}
	if (overrides.hasFrames)
	{
		preference.sbcFramesPerPacket = overrides.frames;
	}

	const bool set = WritePreference(handle, preference, error);
	Ioctl::Status status = {};
	const bool read = set && ReadStatus(handle, status, error);
	if (!set || !read)
	{
		CloseHandle(handle);
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}

	const bool force = (preference.flags & Ioctl::kPreferenceForceCodec) != 0;
	std::printf("Preference set to %s on %s.\n",
			!force ? "auto (LDAC > aptX HD > aptX > AAC > SBC)"
				   : preference.codec == Ioctl::kCodecLdac   ? "LDAC"
				   : preference.codec == Ioctl::kCodecAptxHd ? "aptX HD"
				   : preference.codec == Ioctl::kCodecAptx ? "aptX"
				   : preference.codec == Ioctl::kCodecAptxLl ? "aptX LL"
				   : preference.codec == Ioctl::kCodecAac     ? "AAC"
																 : "SBC",
			DeviceLabel(device).c_str());
	PrintStatus(device, handle, status, preference, false);

	const bool aacRegistered = (status.encoderRegistered & Ioctl::EncoderBit(Ioctl::kCodecAac)) != 0;
	const bool aptxRegistered = (status.encoderRegistered & Ioctl::EncoderBit(Ioctl::kCodecAptx)) != 0;
	const bool hdRegistered = (status.encoderRegistered & Ioctl::EncoderBit(Ioctl::kCodecAptxHd)) != 0;
	const bool ldacRegistered = (status.encoderRegistered & Ioctl::EncoderBit(Ioctl::kCodecLdac)) != 0;
	if (force && preference.codec == Ioctl::kCodecAac && !aacRegistered)
	{
		std::printf("\nnote: no AAC encoder is registered, so AAC is not offered and SBC will be used.\n");
	}
	if (force && preference.codec == Ioctl::kCodecAptx && !aptxRegistered)
	{
		std::printf("\nnote: no aptX encoder is registered, so aptX is not offered.\n");
	}
	if (force && preference.codec == Ioctl::kCodecAptxLl)
	{
		const bool llRegistered = (status.encoderRegistered & Ioctl::EncoderBit(Ioctl::kCodecAptxLl)) != 0;
		if (!llRegistered)
		{
			std::printf("\nnote: no aptX LL encoder is registered, so aptX LL is not offered.\n");
		}
	}
	if (force && preference.codec == Ioctl::kCodecAptxHd && !hdRegistered)
	{
		std::printf("\nnote: no aptX HD encoder is registered, so aptX HD is not offered.\n");
	}
	if (force && preference.codec == Ioctl::kCodecLdac && !ldacRegistered)
	{
		std::printf("\nnote: no LDAC encoder is registered, so LDAC is not offered.\n");
	}
	const bool streaming = status.mediaState == Ioctl::MediaState::Streaming;
	const bool wantsLdac = force ? preference.codec == Ioctl::kCodecLdac : ldacRegistered;
	const bool wantsHd = force ? preference.codec == Ioctl::kCodecAptxHd : hdRegistered && !ldacRegistered;
	const bool wantsAptx =
		force ? preference.codec == Ioctl::kCodecAptx : aptxRegistered && !hdRegistered && !ldacRegistered;
	const bool wantsAptxLl = force && preference.codec == Ioctl::kCodecAptxLl;
	const bool wantsAac = force ? preference.codec == Ioctl::kCodecAac
								: aacRegistered && !hdRegistered && !aptxRegistered && !ldacRegistered;
	const bool wantsSbc = force && preference.codec == Ioctl::kCodecSbc;
	const bool codecChanges = (wantsLdac && status.codec != Ioctl::kCodecLdac) ||
							  (wantsHd && status.codec != Ioctl::kCodecAptxHd) ||
							  (wantsAptx && status.codec != Ioctl::kCodecAptx) ||
							  (wantsAptxLl && status.codec != Ioctl::kCodecAptxLl) ||
							  (wantsAac && status.codec != Ioctl::kCodecAac) ||
							  (wantsSbc && status.codec != Ioctl::kCodecSbc);
	if (streaming && (codecChanges || overrides.ParameterChange()))
	{
		std::printf("\nnote: the active stream renegotiates to apply the preference "
					"(the status above may lag until the sink answers).\n");
	}
	CloseHandle(handle);
	return 0;
}

int CommandFormat(const std::vector<Device>& devices, const std::string& spec, const std::string& codecArg,
				  const std::string& rateArg, const std::string& channelsArg)
{
	size_t index = 0;
	std::string error;
	if (!FindDevice(devices, spec, index, error))
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 2;
	}
	const Device& device = devices[index];
	const HANDLE handle = OpenControl(device, error);
	if (handle == INVALID_HANDLE_VALUE)
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}

	Ioctl::EndpointFormat format = {};
	if (!ReadEndpointFormat(handle, format, error))
	{
		CloseHandle(handle);
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}
	if (codecArg.empty())
	{
		std::printf("%s: endpoint format %s.\n", DeviceLabel(device).c_str(),
					EndpointFormatText(format).c_str());
		CloseHandle(handle);
		return 0;
	}

	const int codec = CodecIndexOf(codecArg);
	if (codec < 0 || rateArg.empty())
	{
		CloseHandle(handle);
		std::fprintf(stderr, "format takes a codec (sbc, aac, aptx, aptxll, aptxhd, ldac) and auto, or a codec, a rate "
							 "(16000, 32000, 44100, 48000, 88200, 96000) and a channel count (1, 2)\n");
		return 2;
	}
	Ioctl::EndpointFormat requested = format;
	requested.sampleRate[codec] = 0;
	requested.channels[codec] = 0;
	if (rateArg != "auto")
	{
		if (!IsDecimal(rateArg) || !IsDecimal(channelsArg))
		{
			CloseHandle(handle);
			std::fprintf(stderr, "format takes auto, or a rate (16000, 32000, 44100, 48000, 88200, 96000) "
								 "and a channel count (1, 2)\n");
			return 2;
		}
		requested.sampleRate[codec] = static_cast<uint32_t>(std::strtoul(rateArg.c_str(), nullptr, 10));
		requested.channels[codec] = static_cast<uint32_t>(std::strtoul(channelsArg.c_str(), nullptr, 10));
	}
	if (!Ioctl::ValidEndpointFormat(requested))
	{
		CloseHandle(handle);
		std::fprintf(stderr, "format takes auto, or a rate (16000, 32000, 44100, 48000, 88200, 96000) and a "
							 "channel count (1, 2)\n");
		return 2;
	}

	// SBC's advertisement is the one the status reports per codec, so only that entry can be
	// checked here; the driver refuses a rate the sink or the codec cannot carry.
	Ioctl::Status status = {};
	if (!ReadStatus(handle, status, error))
	{
		CloseHandle(handle);
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}
	const uint32_t rate = requested.sampleRate[codec];
	const uint32_t rateBit = rate == 44100 ? 1u : rate == 48000 ? 2u : rate == 32000 ? 4u : rate == 16000 ? 8u : 0u;
	if (codec == static_cast<int>(Ioctl::kCodecSbc) && rate != 0 && status.sinkRates != 0 && rateBit != 0)
	{
		const uint32_t channelBit = requested.channels[codec] == 1 ? 1u : 2u;
		if ((status.sinkRates & rateBit) == 0 || (status.sinkChannels & channelBit) == 0)
		{
			CloseHandle(handle);
			std::fprintf(stderr,
						 "the sink does not advertise %u Hz %u ch (it offered %u Hz and %u ch sets); nothing "
						 "was stored. Use `format sbc auto`.\n",
						 rate, requested.channels[codec], status.sinkRates, status.sinkChannels);
			return 1;
		}
	}

	const bool set = WriteEndpointFormat(handle, requested, error);
	Ioctl::EndpointFormat applied = {};
	const bool read = set && ReadEndpointFormat(handle, applied, error);
	if (!set || !read)
	{
		CloseHandle(handle);
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}

	std::printf("%s: endpoint format set to %s.\n", DeviceLabel(device).c_str(),
				EndpointFormatText(applied).c_str());
	if (applied.sampleRate[codec] != 0)
	{
		std::printf("note: while %s runs, this is the only format the endpoint offers, so it is also the\r\n"
					"only entry in the Windows format list. Windows rebuilds the shared-mode stream to\r\n"
					"it; a WASAPI exclusive-mode player is limited to it as well.\r\n",
					CodecName(static_cast<uint32_t>(codec)));
	}
	else
	{
		std::printf("note: %s plays every format it can again; Windows uses the first one the endpoint\r\n"
					"lists.\r\n",
					CodecName(static_cast<uint32_t>(codec)));
	}
	CloseHandle(handle);
	return 0;
}

std::string AddressDigits(const std::string& text)
{
	std::string digits;
	for (const char character : text)
	{
		if (character == ':' || character == '-' || character == ' ')
		{
			continue;
		}
		if (isxdigit(static_cast<unsigned char>(character)) == 0)
		{
			return {};
		}
		digits += static_cast<char>(toupper(static_cast<unsigned char>(character)));
	}
	return digits.size() == 12 ? digits : std::string();
}

// Shows or changes which A2DP source driver the sink's BTHENUM node is bound to. Unlike the
// other commands this one never opens the control device: while the sink is on BthA2dp there is
// no control device to open, which is exactly the state it is here to get out of.
int CommandDriver(const std::vector<Device>& devices, const std::string& spec, const std::string& targetArg)
{
	const std::string choice = Lower(targetArg);
	SinkDriver target = SinkDriver::Unknown;
	if (choice == "opena2dp")
	{
		target = SinkDriver::OpenA2dp;
	}
	else if (choice == "windows" || choice == "btha2dp")
	{
		target = SinkDriver::Windows;
	}
	else if (!choice.empty())
	{
		std::fprintf(stderr, "driver takes opena2dp or windows\n");
		return 2;
	}

	// Which sink: the usual selection, a bare address, or the only sink there is. The address
	// form is what makes a sink on BthA2dp reachable, because it has no control device to pick.
	std::string reference;
	std::string error;
	if (!spec.empty())
	{
		size_t index = 0;
		if (FindDevice(devices, spec, index, error))
		{
			reference = devices[index].reference;
		}
		else
		{
			reference = AddressDigits(spec);
			if (reference.empty())
			{
				std::fprintf(stderr, "%s\n", error.c_str());
				return 2;
			}
		}
	}

	std::vector<SinkNode> nodes;
	if (!EnumerateSinkNodes(nodes, error))
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}
	if (reference.empty())
	{
		if (nodes.size() == 1)
		{
			reference = nodes.front().reference;
		}
		else
		{
			if (nodes.empty())
			{
				std::printf("no A2DP sink is connected: pair and connect one, then try again.\n");
				return 1;
			}
			std::printf("%u A2DP sinks; name one with --device <address>:\n",
						static_cast<unsigned>(nodes.size()));
			for (const SinkNode& node : nodes)
			{
				// The paired device's own name, so a sink on another driver is still recognisable.
				std::printf("  %s  %s  %s\n", FormatAddress(node.reference).c_str(),
						node.name.empty() ? "(no name)" : node.name.c_str(), SinkDriverName(node.driver));
			}
			return 0;
		}
	}

	SinkDriverState state;
	if (!ReadSinkDriver(reference, state, error))
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}

	if (target == SinkDriver::Unknown)
	{
		std::printf("%s: %s%s\n", FormatAddress(reference).c_str(), SinkDriverName(state.current),
					state.restartPending ? " (installed, waiting for the node to restart)" : "");
		std::printf("  node      %s\n", state.instanceId.c_str());
		std::printf("  switch    %s\n",
					state.switchable ? "`driver opena2dp` or `driver windows` moves this sink"
									 : state.problem.c_str());
		return 0;
	}

	if (state.current == target && !state.restartPending)
	{
		if (!state.running)
		{
			// The right driver on a node that is not running plays nothing; "nothing to change"
			// would hide exactly the silence the user is asking about.
			std::fprintf(stderr,
						 "%s: %s is installed on the sink's A2DP node but the node is not running; "
						 "reconnect the sink or restart its device\n",
						 FormatAddress(reference).c_str(), SinkDriverName(target));
			return 1;
		}
		std::printf("%s: already on %s, nothing to change.\n", FormatAddress(reference).c_str(),
					SinkDriverName(target));
		return 0;
	}

	SwitchReport report;
	const SwitchOutcome outcome = SwitchSinkDriver(reference, target, report, error);
	if (!report.pausedPlayer.empty())
	{
		std::printf("paused %s, which was rendering to the sink\n", report.pausedPlayer.c_str());
	}
	if (outcome != SwitchOutcome::Switched)
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return outcome == SwitchOutcome::PlaysAudio ? 3 : 1;
	}
	std::printf("%s: %s installed on the sink's A2DP node.\n", FormatAddress(reference).c_str(),
				SinkDriverName(target));

	// The node restarts as part of the install; reading it back says what Windows settled on.
	SinkDriverState applied;
	if (ReadSinkDriver(reference, applied, error))
	{
		std::printf("  node      %s\n  driver    %s\n", applied.instanceId.c_str(),
					SinkDriverName(applied.current));
	}
	else
	{
		std::printf("  the node is restarting: %s\n", error.c_str());
	}
	return 0;
}
// Starts a new measurement window: the counters status reports are cleared and nothing else is
// touched, so the sink keeps playing and the report printed afterwards is the one that follows
// the reset.
int CommandResetCounters(const std::vector<Device>& devices, const std::string& spec)
{
	size_t index = 0;
	std::string error;
	if (!FindDevice(devices, spec, index, error))
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 2;
	}
	const Device& device = devices[index];
	const HANDLE handle = OpenControl(device, error);
	if (handle == INVALID_HANDLE_VALUE)
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}

	Ioctl::Status status = {};
	Ioctl::Preference preference = {};
	const bool reset = ResetCounters(handle, error);
	const bool read = reset && ReadStatus(handle, status, error) && ReadPreference(handle, preference, error);
	if (!reset || !read)
	{
		CloseHandle(handle);
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}

	std::printf("%s: counters reset; the stream was not touched.\n\n", DeviceLabel(device).c_str());
	PrintStatus(device, handle, status, preference, false);
	CloseHandle(handle);
	return 0;
}

int CommandReset(const std::vector<Device>& devices, const std::string& spec)
{
	size_t index = 0;
	std::string error;
	if (!FindDevice(devices, spec, index, error))
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 2;
	}
	const Device& device = devices[index];
	const HANDLE handle = OpenControl(device, error);
	if (handle == INVALID_HANDLE_VALUE)
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}

	// Every field at its default: the automatic codec order and an endpoint that offers every
	// format the sink advertises. Each SET is a change for the driver, so a running stream
	// renegotiates once.
	Ioctl::EndpointFormat format = {};
	Ioctl::Preference preference = {};
	const bool formatSet = WriteEndpointFormat(handle, format, error);
	const bool preferenceSet = formatSet && WritePreference(handle, preference, error);
	Ioctl::Status status = {};
	Ioctl::Preference applied = {};
	Ioctl::EndpointFormat appliedFormat = {};
	const bool read = preferenceSet && ReadStatus(handle, status, error) &&
					  ReadPreference(handle, applied, error) && ReadEndpointFormat(handle, appliedFormat, error);
	if (!formatSet || !preferenceSet || !read)
	{
		CloseHandle(handle);
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}

	const bool forced = (applied.flags & Ioctl::kPreferenceForceCodec) != 0;
	std::printf("%s: codec preference reset to %s, endpoint format reset to %s.\n",
			DeviceLabel(device).c_str(),
			!forced ? "auto (LDAC > aptX HD > aptX > AAC > SBC)"
				   : applied.codec == Ioctl::kCodecAptxHd ? "aptX HD"
				   : applied.codec == Ioctl::kCodecAptx ? "aptX"
				   : applied.codec == Ioctl::kCodecAac     ? "AAC"
																	 : "SBC",
			EndpointFormatText(appliedFormat).c_str());
	if (status.mediaState == Ioctl::MediaState::Streaming)
	{
		std::printf("\nnote: the active stream renegotiates to apply this (the status above may lag "
					"until the sink answers).\n");
	}
	PrintStatus(device, handle, status, applied, false);
	CloseHandle(handle);
	return 0;
}

} // namespace OpenA2dp::Cli
