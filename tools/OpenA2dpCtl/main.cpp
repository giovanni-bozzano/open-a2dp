// OpenA2dpCtl.exe - diagnostic CLI for the OpenA2dp A2DP source driver.
//
// Enumerates the per-device control interfaces (one per sink) and uses the
// IOCTLs in common/include/OpenA2dp/Ioctl.h to report the negotiated codec and
// to set the codec preference. The tool is the diagnostic and script path; the
// end-user path is the settings window (tools/OpenA2dpConfig), which shows the
// same report through tools/common/StatusReport.

#include "CliInternal.h"

#include <OpenA2dp/Ioctl.h>

#include "common/ControlDevice.h"
#include "common/SinkDriver.h"
#include "common/StatusReport.h"
#include "common/Text.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <io.h>
#include <string>
#include <vector>

using namespace OpenA2dp;
using namespace OpenA2dp::Tools;
using namespace OpenA2dp::Cli;

namespace {

constexpr const char* kUsage = R"(OpenA2dpCtl - inspect and configure the OpenA2DP A2DP source driver.

Usage:
  OpenA2dpCtl [status] [--device <mac|index>] [--verbose]
                       [--watch [--interval <ms>]]
  OpenA2dpCtl list
  OpenA2dpCtl codec [<auto|sbc|aac|aptx|aptxll|aptxhd|ldac>] [--bitrate <bps>]
                     [--bitpool <n>] [--blocks <4|8|12|16>] [--subbands <4|8>]
                     [--allocation <loudness|snr>] [--preroll <ms>] [--pause-grace <ms>]
                     [--frames <n>] [--ldac-quality <high|standard|mobile>]
                     [--hd-depth <16|24>]
                     [--device <mac|index>]
  OpenA2dpCtl format [<codec> [<auto|16000|32000|44100|48000|88200|96000> [<1|2>]]] [--device <mac|index>]
  OpenA2dpCtl driver [<opena2dp|windows>] [--device <mac|index>]
  OpenA2dpCtl reset [--device <mac|index>]
  OpenA2dpCtl reset-counters [--device <mac|index>]
  OpenA2dpCtl version [--device <mac|index>]
  OpenA2dpCtl help

Commands:
  status    Show the AVDTP/media state, codec, preference and counters (default).
  list      List the present OpenA2DP devices.
  codec     Set the codec preference, stored for this sink and restored
            when the device starts. If a stream is active it is renegotiated
            immediately; otherwise the preference applies at the next AVDTP
            negotiation. "auto" prefers LDAC, then aptX HD, then aptX, then AAC
            while an encoder service is registered, then SBC. --bitrate and
            --bitpool cap the AAC bitrate and the SBC bitpool; --blocks,
            --subbands and --allocation pin the SBC frame shape; --preroll shortens
            the lead that codec's stream is sent ahead of the clock and --frames
            caps how many SBC frames one packet carries, which lowers latency while
            the sink still buffers reliably; --pause-grace sets how long a paused
            stream of that codec is kept before it is suspended, so a short break
            resumes without a START; --ldac-quality picks LDAC's 990, 660 or
            330 kbps mode; --hd-depth feeds aptX HD from 16-bit (the default,
            expanded exactly in the encoder) or from a packed 24-bit endpoint
            stream. 0 restores the driver default
            (--allocation default), and the sink's advertised limits still apply.
            Without a codec name the stored selection is kept and only the
            flags given are applied.
            Codec settings never narrow the supported endpoint format list.
  format    Show or set the PCM format each codec's streams are played at.
            Without arguments every codec's entry is printed. Each codec keeps
            its own: "auto" offers every format that codec can play, a rate and
            a channel count pin it to that one format, which is then the only
            entry in the Windows format list while that codec runs. Windows
            plays the first format the endpoint lists and ignores the pick,
            so pinning is the only way to force one; the sink has to advertise
            it. Pinning also limits WASAPI exclusive-mode players to it.
  driver    Show which A2DP source driver this sink is bound to, or move it to
            the other one: `driver opena2dp` takes the sink over from the inbox
            BthA2dp, `driver windows` hands it back. Only this sink's BTHENUM
            A2DP node is rebound, so other sinks keep their driver; the node
            restarts and any open stream goes with it. A program that renders
            to the sink holds the node open, so it is paused first: Windows
            cannot restart the node while a stream is open. A program that
            cannot be paused makes the switch refuse (exit 3) and nothing is
            changed. The OpenA2DP package has to be deployed once
            (scripts/deploy.ps1) for the forward switch, and the inbox
            driver has to still be a candidate for the node for the way back.
  reset     Clear this sink's stored codec preference and endpoint format, so
            the automatic codec order and every sink-supported PCM format
            apply again.
  reset-counters
            Clear every counter status reports - packets, drops, underruns, send
            failures, trimmed audio, refused streams, jack flaps, the latency
            peak and the worst gaps - so a measurement window starts from zero.
            They otherwise accumulate across streams; the stream and its
            settings are untouched, so this can be done while the sink is
            playing.
  version   Show the driver ABI and version.

Options:
  --device <spec>   Select a device by Bluetooth address (AA:BB:CC:DD:EE:FF),
                    1-based list index, or a partial address.
  --bitrate <bps>   AAC bitrate cap for `codec` (0 = driver default).
  --bitpool <n>     SBC bitpool cap for `codec`, 0 or 2..250 (0 = driver
                    default). The sink's minimum and maximum still win.
  --ldac-quality <q>
                    LDAC mode for `codec`: high (990 kbps), standard (660) or
                    mobile (330). It is not negotiated, so both ends just use it.
  --preroll <ms>    Pacing lead for the codec this command names (the codec in
                    use when it names none), 0 (default, 60 ms) or 20..200.
                    aptX LL has a fixed lead and refuses this option.
                    That codec's stream is sent this far ahead of the media
                    clock; a shorter lead is less latency but less margin
                    against the sink running dry.
  --pause-grace <ms>
                    How long a paused stream of the codec this command names (the
                    codec in use when it names none) is kept before it is
                    suspended, 0 (default, 3000 ms) or 1000..60000. A pause
                    shorter than this resumes at once; a longer one pays for a
                    START.
  --hd-depth <d>    aptX HD's input depth: 16 (default) keeps the 16-bit
                    endpoint Windows creates reliably and expands each sample
                    exactly to the 24-bit word the encoder takes; 24 makes the
                    endpoint list packed 24-bit instead. 0 restores the default.
  --frames <n>      SBC frames per media packet for `codec`, 0 (fill the
                    packet) or 1..15. Fewer frames is a shorter packet, less
                    audio buffered per packet and more packets per second.
                    AAC and aptX send one access unit per packet regardless.
  --watch           Refresh status until interrupted.
  --interval <ms>   Refresh period for --watch (default 1000).
  --verbose         Append every Status and Preference field with its decimal
                    and hex value. The settings window shows the same report,
                    and its Copy button puts this text on the clipboard.

The tool must run elevated: the control device only allows SYSTEM and
Administrators.
)";

} // namespace

int main(int argc, char** argv)
{
	std::vector<std::string> args(argv + 1, argv + argc);
	std::string command = "status";
	std::string deviceSpec;
	std::string codecArg;
	std::string formatCodecArg;
	std::string formatRateArg;
	std::string formatChannelsArg;
	std::string driverArg;
	PreferenceOverrides overrides;
	bool watch = false;
	bool verbose = false;
	unsigned interval = 1000;
	size_t position = 0;

	if (!args.empty() && !args[0].empty() && args[0][0] != '-')
	{
		command = args[0];
		position = 1;
	}
	if (command == "codec" && position < args.size() && args[position][0] != '-')
	{
		codecArg = args[position];
		++position;
	}
	if (command == "driver" && position < args.size() && args[position][0] != '-')
	{
		driverArg = args[position];
		++position;
	}
	if (command == "format" && position < args.size() && args[position][0] != '-')
	{
		formatCodecArg = args[position];
		++position;
		if (position < args.size() && args[position][0] != '-')
		{
			formatRateArg = args[position];
			++position;
			if (position < args.size() && args[position][0] != '-')
			{
				formatChannelsArg = args[position];
				++position;
			}
		}
	}

	for (; position < args.size(); ++position)
	{
		const std::string& arg = args[position];
		if (arg == "--device" && position + 1 < args.size())
		{
			deviceSpec = args[++position];
		}
		else if (arg == "--bitrate" && position + 1 < args.size())
		{
			const std::string& value = args[++position];
			const unsigned long parsed = IsDecimal(value) ? std::strtoul(value.c_str(), nullptr, 10) : 1000001;
			if (!IsDecimal(value) || parsed > 1000000)
			{
				std::fprintf(stderr, "--bitrate takes bits per second, 0 to restore the default\n");
				return 2;
			}
			overrides.hasBitrate = true;
			overrides.bitrate = static_cast<uint32_t>(parsed);
		}
		else if (arg == "--bitpool" && position + 1 < args.size())
		{
			const std::string& value = args[++position];
			if (!IsDecimal(value))
			{
				std::fprintf(stderr, "--bitpool takes 0 (default) or %u..%u\n", Ioctl::kSbcMinBitpool,
						Ioctl::kSbcMaxBitpool);
				return 2;
			}
			const unsigned long parsed = std::strtoul(value.c_str(), nullptr, 10);
			if (parsed != 0 && (parsed < Ioctl::kSbcMinBitpool || parsed > Ioctl::kSbcMaxBitpool))
			{
				std::fprintf(stderr, "--bitpool takes 0 (default) or %u..%u\n", Ioctl::kSbcMinBitpool,
						Ioctl::kSbcMaxBitpool);
				return 2;
			}
			overrides.hasBitpool = true;
			overrides.bitpool = static_cast<uint32_t>(parsed);
		}
		else if (arg == "--ldac-quality" && position + 1 < args.size())
		{
			const std::string& value = args[++position];
			if (value != "high" && value != "standard" && value != "mobile")
			{
				std::fprintf(stderr, "--ldac-quality takes high, standard or mobile\n");
				return 2;
			}
			overrides.hasLdacQuality = true;
			overrides.ldacQuality =
				value == "high" ? 0u : value == "standard" ? 1u : 2u;
		}
		else if (arg == "--hd-depth" && position + 1 < args.size())
		{
			const std::string& value = args[++position];
			if (value != "0" && value != "16" && value != "24")
			{
				std::fprintf(stderr, "--hd-depth takes 0 (default, 16-bit), 16 or 24\n");
				return 2;
			}
			overrides.hasHdDepth = true;
			overrides.hdDepth = value == "0" ? 0u : value == "16" ? 16u : 24u;
		}
		else if (arg == "--preroll" && position + 1 < args.size())
		{
			const std::string& value = args[++position];
			if (!IsDecimal(value))
			{
				std::fprintf(stderr, "--preroll takes 0 (default) or %u..%u ms\n", Ioctl::kMinPrerollMs,
						Ioctl::kMaxPrerollMs);
				return 2;
			}
			const unsigned long parsed = std::strtoul(value.c_str(), nullptr, 10);
			if (parsed != 0 && (parsed < Ioctl::kMinPrerollMs || parsed > Ioctl::kMaxPrerollMs))
			{
				std::fprintf(stderr, "--preroll takes 0 (default) or %u..%u ms\n", Ioctl::kMinPrerollMs,
						Ioctl::kMaxPrerollMs);
				return 2;
			}
			overrides.hasPreroll = true;
			overrides.preroll = static_cast<uint32_t>(parsed);
		}
		else if (arg == "--pause-grace" && position + 1 < args.size())
		{
			const std::string& value = args[++position];
			if (!IsDecimal(value))
			{
				std::fprintf(stderr, "--pause-grace takes 0 (default) or %u..%u ms\n",
						Ioctl::kMinPauseGraceMs, Ioctl::kMaxPauseGraceMs);
				return 2;
			}
			const unsigned long parsed = std::strtoul(value.c_str(), nullptr, 10);
			if (parsed != 0 && (parsed < Ioctl::kMinPauseGraceMs || parsed > Ioctl::kMaxPauseGraceMs))
			{
				std::fprintf(stderr, "--pause-grace takes 0 (default) or %u..%u ms\n",
						Ioctl::kMinPauseGraceMs, Ioctl::kMaxPauseGraceMs);
				return 2;
			}
			overrides.hasPauseGrace = true;
			overrides.pauseGrace = static_cast<uint32_t>(parsed);
		}
		else if (arg == "--frames" && position + 1 < args.size())
		{
			const std::string& value = args[++position];
			if (!IsDecimal(value))
			{
				std::fprintf(stderr, "--frames takes 0 (fill the packet) or %u..%u\n",
						Ioctl::kSbcMinFramesPerPacket, Ioctl::kSbcMaxFramesPerPacket);
				return 2;
			}
			const unsigned long parsed = std::strtoul(value.c_str(), nullptr, 10);
			if (parsed != 0 &&
				(parsed < Ioctl::kSbcMinFramesPerPacket || parsed > Ioctl::kSbcMaxFramesPerPacket))
			{
				std::fprintf(stderr, "--frames takes 0 (fill the packet) or %u..%u\n",
						Ioctl::kSbcMinFramesPerPacket, Ioctl::kSbcMaxFramesPerPacket);
				return 2;
			}
			overrides.hasFrames = true;
			overrides.frames = static_cast<uint32_t>(parsed);
		}
		else if (arg == "--blocks" && position + 1 < args.size())
		{
			const std::string& value = args[++position];
			const unsigned long parsed = IsDecimal(value) ? std::strtoul(value.c_str(), nullptr, 10) : 1;
			if (!IsDecimal(value) ||
				(parsed != 0 && parsed != 4 && parsed != 8 && parsed != 12 && parsed != 16))
			{
				std::fprintf(stderr, "--blocks takes 0 (default) or 4, 8, 12 or 16\n");
				return 2;
			}
			overrides.hasBlocks = true;
			overrides.blocks = static_cast<uint32_t>(parsed);
		}
		else if (arg == "--subbands" && position + 1 < args.size())
		{
			const std::string& value = args[++position];
			const unsigned long parsed = IsDecimal(value) ? std::strtoul(value.c_str(), nullptr, 10) : 1;
			if (!IsDecimal(value) || (parsed != 0 && parsed != 4 && parsed != 8))
			{
				std::fprintf(stderr, "--subbands takes 0 (default), 4 or 8\n");
				return 2;
			}
			overrides.hasSubbands = true;
			overrides.subbands = static_cast<uint32_t>(parsed);
		}
		else if (arg == "--allocation" && position + 1 < args.size())
		{
			const std::string& value = args[++position];
			uint32_t allocation = 0;
			if (value == "loudness")
			{
				allocation = Ioctl::kSbcAllocationLoudness;
			}
			else if (value == "snr")
			{
				allocation = Ioctl::kSbcAllocationSnr;
			}
			else if (value != "default")
			{
				std::fprintf(stderr, "--allocation takes default, loudness or snr\n");
				return 2;
			}
			overrides.hasAllocation = true;
			overrides.allocation = allocation;
		}
		else if (arg == "--rate" || arg == "--channels")
		{
			std::fprintf(stderr, "%s was removed; use `format <rate> <channels>` to pin the endpoint "
				"format instead.\n", arg.c_str());
			return 2;
		}
		else if (arg == "--watch")
		{
			watch = true;
		}
		else if (arg == "--verbose")
		{
			verbose = true;
		}
		else if (arg == "--interval" && position + 1 < args.size())
		{
			const unsigned long value = std::strtoul(args[++position].c_str(), nullptr, 10);
			interval = value != 0 ? static_cast<unsigned>(value) : 1000;
		}
		else if (arg == "--help" || arg == "-h")
		{
			command = "help";
		}
		else
		{
			std::fprintf(stderr, "unknown argument '%s'\n\n%s", arg.c_str(), kUsage);
			return 2;
		}
	}

	if (command == "help")
	{
		std::printf("%s", kUsage);
		return 0;
	}
	if (command != "list" && command != "status" && command != "codec" && command != "version" &&
		command != "format" && command != "driver" && command != "reset" &&
		command != "reset-counters")
	{
		std::fprintf(stderr, "unknown command '%s'\n\n%s", command.c_str(), kUsage);
		return 2;
	}
	if (command == "codec" && codecArg.empty() && !overrides.ParameterChange())
	{
		std::fprintf(stderr, "codec needs a codec (auto, sbc or aac) or at least one parameter flag\n\n%s", kUsage);
		return 2;
	}
	if (command != "codec" && overrides.ParameterChange())
	{
		std::fprintf(stderr, "the parameter flags apply to `codec`\n\n%s", kUsage);
		return 2;
	}

	std::string error;
	const std::vector<Device> devices = EnumerateDevices(error);
	if (!error.empty())
	{
		std::fprintf(stderr, "%s\n", error.c_str());
		return 1;
	}

	if (command == "list")
	{
		return CommandList(devices);
	}
	if (command == "version")
	{
		return CommandVersion(devices, deviceSpec);
	}
	if (command == "codec")
	{
		return CommandCodec(devices, deviceSpec, codecArg, overrides);
	}
	if (command == "format")
	{
		return CommandFormat(devices, deviceSpec, formatCodecArg, formatRateArg, formatChannelsArg);
	}
	if (command == "driver")
	{
		return CommandDriver(devices, deviceSpec, driverArg);
	}
	if (command == "reset")
	{
		return CommandReset(devices, deviceSpec);
	}
	if (command == "reset-counters")
	{
		return CommandResetCounters(devices, deviceSpec);
	}
	return CommandStatus(devices, deviceSpec, watch, interval, verbose);
}
