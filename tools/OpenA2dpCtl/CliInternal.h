#pragma once

// The command implementations the CLI dispatches to, and the helpers they share. main.cpp
// owns the argument grammar and the usage text; keeping the commands here leaves one place
// for parsing and one for what each command does.

#include <OpenA2dp/Ioctl.h>

#include "common/ControlDevice.h"

#include <windows.h>

#include <string>
#include <vector>

namespace OpenA2dp::Cli {

using Tools::Device;

// The parameters a `codec` command names; anything it leaves out keeps its stored value.
struct PreferenceOverrides
{
	bool hasBitrate = false;
	uint32_t bitrate = 0;
	bool hasBitpool = false;
	uint32_t bitpool = 0;
	bool hasBlocks = false;
	uint32_t blocks = 0;
	bool hasSubbands = false;
	uint32_t subbands = 0;
	bool hasAllocation = false;
	uint32_t allocation = 0;
	bool hasPreroll = false;
	uint32_t preroll = 0;
	bool hasPauseGrace = false;
	uint32_t pauseGrace = 0;
	bool hasFrames = false;
	uint32_t frames = 0;
	bool hasLdacQuality = false;
	uint32_t ldacQuality = 0;
	bool hasHdDepth = false;
	uint32_t hdDepth = 0;

	bool ParameterChange() const
	{
		return hasBitrate || hasBitpool || hasBlocks || hasSubbands || hasAllocation || hasPreroll ||
			   hasFrames || hasLdacQuality || hasPauseGrace || hasHdDepth;
	}
};

bool IsDecimal(const std::string& text);
std::string DeviceLabel(const Device& device);
bool FindDevice(const std::vector<Device>& devices, const std::string& spec, size_t& index,
				std::string& error);
std::string EndpointFormatText(const Ioctl::EndpointFormat& format);
int CodecIndexOf(const std::string& name);
void PrintStatus(const Device& device, HANDLE handle, const Ioctl::Status& status,
				 const Ioctl::Preference& preference, bool verbose);

int CommandStatus(const std::vector<Device>& devices, const std::string& spec, bool watch,
				  unsigned interval, bool verbose);
int CommandList(const std::vector<Device>& devices);
int CommandVersion(const std::vector<Device>& devices, const std::string& spec);
int CommandCodec(const std::vector<Device>& devices, const std::string& spec,
				 const std::string& codecArg, const PreferenceOverrides& overrides);
int CommandFormat(const std::vector<Device>& devices, const std::string& spec,
				  const std::string& codecArg, const std::string& rateArg,
				  const std::string& channelsArg);
int CommandDriver(const std::vector<Device>& devices, const std::string& spec,
				  const std::string& targetArg);
int CommandResetCounters(const std::vector<Device>& devices, const std::string& spec);
int CommandReset(const std::vector<Device>& devices, const std::string& spec);

} // namespace OpenA2dp::Cli
