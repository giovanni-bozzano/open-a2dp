#include "SinkDriver.h"

#include "ControlDevice.h"
#include "SinkMatch.h"
#include "SinkPlayback.h"
#include "Text.h"

#include <windows.h>

#include <cfgmgr32.h>
#include <newdev.h>
#include <setupapi.h>

#include <algorithm>
#include <cwchar>
#include <cwctype>
#include <string>
#include <utility>
#include <vector>

namespace OpenA2dp::Tools {
namespace {

std::wstring InstanceIdOf(HDEVINFO set, SP_DEVINFO_DATA& dev)
{
	DWORD required = 0;
	(void)SetupDiGetDeviceInstanceIdW(set, &dev, nullptr, 0, &required);
	if (required == 0)
	{
		return {};
	}
	std::vector<wchar_t> buffer(required, L'\0');
	if (!SetupDiGetDeviceInstanceIdW(set, &dev, buffer.data(), required, nullptr))
	{
		return {};
	}
	return std::wstring(buffer.data());
}

// The first string of a registry property: every property this file reads is a single string
// of a multi-string, and the first one is the one that identifies the device or its service.
std::wstring StringProperty(HDEVINFO set, SP_DEVINFO_DATA& dev, DWORD property)
{
	DWORD type = 0;
	DWORD required = 0;
	if (SetupDiGetDeviceRegistryPropertyW(set, &dev, property, &type, nullptr, 0, &required) ||
		GetLastError() != ERROR_INSUFFICIENT_BUFFER || required < sizeof(wchar_t))
	{
		return {};
	}
	std::vector<UCHAR> buffer(required + sizeof(wchar_t), 0);
	if (!SetupDiGetDeviceRegistryPropertyW(set, &dev, property, &type, buffer.data(), required, nullptr))
	{
		return {};
	}
	return std::wstring(reinterpret_cast<const wchar_t*>(buffer.data()));
}

// The INF a driver entry installs from. The driver store reports these as bare names
// ("oem12.inf", "bth.inf"), and the install API wants a path.
std::wstring FullInfPath(const std::wstring& inf)
{
	if (inf.size() > 2 && inf[1] == L':')
	{
		return inf;
	}
	wchar_t windows[MAX_PATH] = {};
	const UINT length = GetWindowsDirectoryW(windows, MAX_PATH);
	if (length == 0 || length >= MAX_PATH)
	{
		return inf;
	}
	return std::wstring(windows) + L"\\INF\\" + inf;
}

struct DriverEntry
{
	// SetupAPI owns the block this points into, so the driver list has to stay alive until the
	// entry has been installed.
	SP_DRVINFO_DATA_W info;
	std::wstring infPath;
	// The hardware id this entry matched. One INF describes several devices, so this is what
	// tells the model for this node's service from the rest of the package.
	std::wstring hardwareId;
	bool ours = false;
};

// The driver packages this node could bind, and which of them is this project's: the INF's
// manufacturer is the one identifier a package carries that does not depend on its oemNN name.
// The caller destroys the driver list, because SetupAPI owns the entries' blocks.
bool CollectDriverEntries(HDEVINFO set, SP_DEVINFO_DATA& dev, std::vector<DriverEntry>& entries)
{
	if (!SetupDiBuildDriverInfoList(set, &dev, SPDIT_COMPATDRIVER))
	{
		return false;
	}
	for (DWORD index = 0;; ++index)
	{
		SP_DRVINFO_DATA_W driver = {};
		driver.cbSize = sizeof(driver);
		if (!SetupDiEnumDriverInfoW(set, &dev, SPDIT_COMPATDRIVER, index, &driver))
		{
			break;
		}
		// The detail structure ends in a variable-length field, so it is given room to spare.
		std::vector<UCHAR> buffer(sizeof(SP_DRVINFO_DETAIL_DATA_W) + MAX_PATH * sizeof(wchar_t) + 512, 0);
		auto* detail = reinterpret_cast<SP_DRVINFO_DETAIL_DATA_W*>(buffer.data());
		detail->cbSize = sizeof(*detail);
		DWORD required = 0;
		if (!SetupDiGetDriverInfoDetailW(set, &dev, &driver, detail, static_cast<DWORD>(buffer.size()),
										 &required) ||
			detail->InfFileName[0] == L'\0')
		{
			continue;
		}
		DriverEntry entry = {};
		entry.info = driver;
		entry.infPath = FullInfPath(detail->InfFileName);
		entry.hardwareId = detail->HardwareID;
		entry.ours = ContainsNoCase(driver.MfgName, L"OpenA2dp");
		entries.push_back(entry);
	}
	return true;
}

// The driver store keeps every package that was ever deployed, and SetupAPI lists each version
// that matches the node. A switch has to install the newest one, which is the package Windows
// itself prefers: entries that match a node equally well are settled by their DriverVer.
bool NewerPackage(const SP_DRVINFO_DATA_W& candidate, const SP_DRVINFO_DATA_W& current)
{
	const int byDate = CompareFileTime(&candidate.DriverDate, &current.DriverDate);
	return byDate != 0 ? byDate > 0 : candidate.DriverVersion > current.DriverVersion;
}

// Opens the A2DP node for a sink. `error` is set only when the enumeration itself fails.
bool FindNode(const std::string& reference, HDEVINFO& set, SP_DEVINFO_DATA& dev, std::string& error)
{
	set = SetupDiGetClassDevsW(nullptr, L"BTHENUM", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
	if (set == INVALID_HANDLE_VALUE)
	{
		error = Win32Error("SetupDiGetClassDevs", GetLastError());
		return false;
	}
	for (DWORD index = 0;; ++index)
	{
		dev = {};
		dev.cbSize = sizeof(dev);
		if (!SetupDiEnumDeviceInfo(set, index, &dev))
		{
			break;
		}
		const std::wstring instanceId = InstanceIdOf(set, dev);
		if (instanceId.empty() || !ContainsNoCase(instanceId, kA2dpNodeMarker) ||
			!MatchesSinkAddress(instanceId, reference))
		{
			continue;
		}
		return true;
	}
	SetupDiDestroyDeviceInfoList(set);
	set = INVALID_HANDLE_VALUE;
	error = "no A2DP source node carries " + FormatAddress(reference) +
			". Pair and connect the sink, then try again.";
	return false;
}

// Installs one of the node's compatible packages on that node and no other one.
//
// UpdateDriverForPlugAndPlayDevices cannot do this job. Both packages match the same generic A2DP
// hardware id, so by hardware id it would install on every sink, and with INSTALLFLAG_FORCE it
// installs the INF's first model even when none of that INF's models matches the device - for the
// inbox INF that is a different Bluetooth profile driver, which leaves the node without an A2DP
// driver instead of putting BthA2dp on it. DiInstallDevice installs the entry SetupAPI found
// compatible with this node and restarts that node.
bool InstallDriverEntry(HDEVINFO set, SP_DEVINFO_DATA& dev, const DriverEntry& entry,
						bool& rebootRequired, std::string& error)
{
	SP_DRVINFO_DATA_W info = entry.info;
	BOOL reboot = FALSE;
	if (!DiInstallDevice(nullptr, set, &dev, &info, DIIDFLAG_NOFINISHINSTALLUI, &reboot))
	{
		const DWORD code = GetLastError();
		error = code == ERROR_ACCESS_DENIED
				? "switching a sink's driver needs an elevated prompt"
				: Win32Error("DiInstallDevice", code);
		return false;
	}
	rebootRequired = reboot != FALSE;
	return true;
}

// Stops the node so the driver installed on it can be replaced. A restart asks every holder of
// the node for its consent first, and the audio engine refuses while it plays to the sink, which
// is what left a switch half applied; disabling does not consult anybody. Returns false and
// changes nothing when a holder refuses anyway.
bool StopNode(SP_DEVINFO_DATA& dev, std::string& error)
{
	const CONFIGRET status = CM_Disable_DevNode(dev.DevInst, CM_DISABLE_UI_NOT_OK);
	if (status == CR_SUCCESS)
	{
		return true;
	}
	error = status == CR_REMOVE_VETOED
			? std::string("the sink's A2DP node is still in use, so it was not restarted; close the "
						  "audio device and try again")
			: "the sink's A2DP node could not be stopped (CONFIGRET " + std::to_string(status) + ")";
	return false;
}

// Starts the node again, on the driver that is installed on it now.
bool StartNode(SP_DEVINFO_DATA& dev, std::string& error)
{
	const CONFIGRET status = CM_Enable_DevNode(dev.DevInst, 0);
	if (status == CR_SUCCESS)
	{
		return true;
	}
	// Never leave the node stopped: that takes the sink out of the stack entirely.
	(void)CM_Enable_DevNode(dev.DevInst, 0);
	error = "the sink's A2DP node was stopped but did not start again (CONFIGRET " +
			std::to_string(status) + "); reconnect the sink";
	return false;
}

// Restarts the node so the driver installed on it binds now.
bool RestartNode(SP_DEVINFO_DATA& dev, std::string& error)
{
	return StopNode(dev, error) && StartNode(dev, error);
}

// True when the node carries a driver it has not loaded yet: an install whose restart was refused.
bool NeedsRestart(const SP_DEVINFO_DATA& dev)
{
	ULONG status = 0;
	ULONG problem = 0;
	if (CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0) != CR_SUCCESS)
	{
		return false;
	}
	return (status & DN_NEED_RESTART) != 0 || problem == CM_PROB_NEED_RESTART ||
		   problem == CM_PROB_DRIVER_FAILED_PRIOR_UNLOAD;
}

// True when the node is running a function driver rather than sitting in a problem state - a
// package can install and bind a driver that never starts, which reads as success to the install
// call and as silence to the listener.
bool NodeRunning(SP_DEVINFO_DATA& dev)
{
	ULONG status = 0;
	ULONG problem = 0;
	if (CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0) != CR_SUCCESS)
	{
		return false;
	}
	// No problem code is CM_PROB_NONE, which cfgmgr32.h does not spell out.
	return (status & DN_HAS_PROBLEM) == 0 && problem == 0;
}

// Installs one package's A2DP entry on the node, then asks the node what it ended up running.
//
// The confirmation is the point. DiInstallDevice succeeding means the package was accepted, not
// that the sink has a working A2DP source: a package that installs and loses the bind - the
// enumerator's `_GENERIC` catch-all is one way, which is what once left a node with no A2DP driver
// - or that binds a driver which fails to start leaves the sink with nothing, and only the node
// itself can be asked about that. The compatible driver list is built and released here, so a
// caller can apply twice (the switch, then its rollback) with the same device information set.
bool ApplyPackage(HDEVINFO set, SP_DEVINFO_DATA& dev, const std::string& infPath, SinkDriver target,
				  std::string& error)
{
	bool applied = false;
	std::vector<DriverEntry> entries;
	if (!CollectDriverEntries(set, dev, entries))
	{
		error = Win32Error("SetupDiBuildDriverInfoList", GetLastError());
	}
	else
	{
		// Within the package it has to be the model matched by the A2DP service id: the node also
		// lists the enumerator's catch-all, and installing that is not installing an A2DP source.
		const std::wstring wanted = Widen(infPath);
		const DriverEntry* chosen = nullptr;
		for (const DriverEntry& entry : entries)
		{
			if (_wcsicmp(entry.infPath.c_str(), wanted.c_str()) != 0)
			{
				continue;
			}
			if (IsA2dpServiceId(entry.hardwareId))
			{
				chosen = &entry;
				break;
			}
		}
		if (chosen == nullptr)
		{
			error = "the package in the driver store has no A2DP source driver for this node; "
					"deploy the driver, then reconnect the sink and try again";
		}
		else
		{
			bool rebootRequired = false;
			applied = InstallDriverEntry(set, dev, *chosen, rebootRequired, error);
			// SetupAPI asks for a reboot when the node's restart was refused. The driver is on the
			// node already, so restarting the node ourselves finishes the switch now.
			if (applied && rebootRequired)
			{
				applied = RestartNode(dev, error);
			}
			if (applied)
			{
				const std::wstring bound = StringProperty(set, dev, SPDRP_SERVICE);
				if (DriverOfServiceName(bound) != target)
				{
					error = bound.empty() ? std::string("the sink's A2DP node bound no driver")
										 : "the sink's A2DP node is still on " + Utf8(bound);
					applied = false;
				}
				else if (!NodeRunning(dev))
				{
					error = "the sink's A2DP node did not start on " +
							std::string(SinkDriverName(target));
					applied = false;
				}
			}
		}
	}
	(void)SetupDiDestroyDriverInfoList(set, &dev, SPDIT_COMPATDRIVER);
	return applied;
}

} // namespace

const char* SinkDriverName(SinkDriver driver)
{
	switch (driver)
	{
	case SinkDriver::Windows:
		return "BthA2dp";
	case SinkDriver::OpenA2dp:
		return "OpenA2DP";
	default:
		return "unknown";
	}
}

SinkDriver OtherDriver(SinkDriver driver)
{
	switch (driver)
	{
	case SinkDriver::Windows:
		return SinkDriver::OpenA2dp;
	case SinkDriver::OpenA2dp:
		return SinkDriver::Windows;
	default:
		return SinkDriver::Unknown;
	}
}

namespace {

} // namespace

bool ReadSinkDriver(const std::string& reference, SinkDriverState& state, std::string& error)
{
	state = {};
	error.clear();

	HDEVINFO set = INVALID_HANDLE_VALUE;
	SP_DEVINFO_DATA dev = {};
	if (!FindNode(reference, set, dev, error))
	{
		return false;
	}

	std::vector<DriverEntry> entries;
	(void)CollectDriverEntries(set, dev, entries);
	(void)SetupDiDestroyDriverInfoList(set, &dev, SPDIT_COMPATDRIVER);
	const std::wstring instanceId = InstanceIdOf(set, dev);
	const std::wstring service = StringProperty(set, dev, SPDRP_SERVICE);
	state.restartPending = NeedsRestart(dev);
	state.running = NodeRunning(dev);
	SetupDiDestroyDeviceInfoList(set);

	state.instanceId = Utf8(instanceId);
	state.current = DriverOfServiceName(service);
	// Only the entry matched by the service id is the A2DP source driver. A package the node
	// also lists through `..._GENERIC` is the enumerator's catch-all, and installing it is not a
	// move to the Windows driver, so it is not offered as one.
	const DriverEntry* newest = nullptr;
	for (const DriverEntry& entry : entries)
	{
		if (entry.ours)
		{
			// The store can hold several deployed versions of this package; the newest is the one
			// a switch installs, so a sink never moves to an older build than the one in the store.
			if (newest == nullptr || NewerPackage(entry.info, newest->info))
			{
				newest = &entry;
			}
		}
		else if (IsA2dpServiceId(entry.hardwareId) && state.windowsInf.empty())
		{
			state.windowsInf = Utf8(entry.infPath);
		}
	}
	if (newest != nullptr)
	{
		state.openA2dpInf = Utf8(newest->infPath);
	}

	// The reader is told what stands in the way, in the terms of the sink in front of them.
	if (state.current == SinkDriver::Unknown)
	{
		state.problem = "the node's service is neither BthA2dp nor OpenA2DP";
	}
	else if (state.current == SinkDriver::OpenA2dp && state.windowsInf.empty())
	{
		state.problem = "the inbox A2DP driver is not a candidate for this node";
	}
	else if (state.current == SinkDriver::Windows && state.openA2dpInf.empty())
	{
		state.problem = "the OpenA2DP package is not in the driver store; deploy it first";
	}
	else
	{
		state.switchable = true;
	}
	return true;
}

bool EnumerateSinkNodes(std::vector<SinkNode>& nodes, std::string& error)
{
	nodes.clear();
	error.clear();
	HDEVINFO set = SetupDiGetClassDevsW(nullptr, L"BTHENUM", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
	if (set == INVALID_HANDLE_VALUE)
	{
		error = Win32Error("SetupDiGetClassDevs", GetLastError());
		return false;
	}
	// The sink's Bluetooth name lives on the paired device's own node, which Windows enumerates
	// next to the profile nodes for the same address. The A2DP node's name cannot stand in for
	// it: a function driver names the profile there (this driver appends " (OpenA2DP)", the
	// inbox INF names the source), so a sink on another driver would read as the profile rather
	// than as the headset the user paired.
	std::vector<std::pair<std::string, std::wstring>> deviceNames;
	for (DWORD index = 0;; ++index)
	{
		SP_DEVINFO_DATA dev = {};
		dev.cbSize = sizeof(dev);
		if (!SetupDiEnumDeviceInfo(set, index, &dev))
		{
			break;
		}
		const std::wstring instanceId = InstanceIdOf(set, dev);
		if (instanceId.empty())
		{
			continue;
		}
		if (ContainsNoCase(instanceId, L"\\Dev_"))
		{
			const std::string address = AddressInInstanceId(instanceId);
			if (!address.empty())
			{
				deviceNames.emplace_back(address, StringProperty(set, dev, SPDRP_FRIENDLYNAME));
			}
			continue;
		}
		if (!ContainsNoCase(instanceId, kA2dpNodeMarker))
		{
			continue;
		}
		SinkNode node;
		node.reference = AddressInInstanceId(instanceId);
		if (node.reference.empty())
		{
			continue;
		}
		node.driver = DriverOfServiceName(StringProperty(set, dev, SPDRP_SERVICE));
		node.instanceId = Utf8(instanceId);
		nodes.push_back(node);
	}
	SetupDiDestroyDeviceInfoList(set);
	for (SinkNode& node : nodes)
	{
		for (const auto& deviceName : deviceNames)
		{
			if (deviceName.first == node.reference)
			{
				node.name = Utf8(deviceName.second);
				break;
			}
		}
	}
	std::sort(nodes.begin(), nodes.end(),
			  [](const SinkNode& first, const SinkNode& second) { return first.reference < second.reference; });
	return true;
}

// True while the driver reports a stream of its own on this sink. Only a sink on OpenA2dp has a
// control device to ask; on the inbox driver the audio session is the only signal.
bool DriverStreams(const std::string& reference)
{
	std::string error;
	for (const Device& device : EnumerateDevices(error))
	{
		if (device.reference != reference)
		{
			continue;
		}
		const HANDLE handle = OpenControl(device, error);
		if (handle == INVALID_HANDLE_VALUE)
		{
			return false;
		}
		Ioctl::Status status = {};
		const bool read = ReadStatus(handle, status, error);
		CloseHandle(handle);
		return read && (status.mediaState == Ioctl::MediaState::Streaming ||
						status.mediaState == Ioctl::MediaState::WaitingForEncoder);
	}
	return false;
}

// How long the audio engine may take to close the node's pin after the program that rendered to
// it stops. Nothing reports that moment - the pin belongs to the engine, and PnP has no event
// for it - so it is waited out in short steps instead of the restart being vetoed.
constexpr int kSinkReleaseTimeoutMs = 3000;
constexpr int kSinkReleaseStepMs = 100;

bool SinkIdle(const std::string& reference, const std::string& instanceId)
{
	SinkPlayback playback;
	const bool sessionSays = ReadSinkPlayback(instanceId, playback);
	return (!sessionSays || !playback.playing) && !DriverStreams(reference);
}

bool WaitForSinkRelease(const std::string& reference, const std::string& instanceId)
{
	for (int waited = 0;; waited += kSinkReleaseStepMs)
	{
		if (SinkIdle(reference, instanceId))
		{
			return true;
		}
		if (waited >= kSinkReleaseTimeoutMs)
		{
			return false;
		}
		Sleep(kSinkReleaseStepMs);
	}
}

// "spotify.exe", "spotify.exe and chrome.exe": the programs a refusal has to name.
std::string PlayerNames(const std::vector<std::string>& players)
{
	std::string names;
	for (const std::string& player : players)
	{
		names += names.empty() ? player : " and " + player;
	}
	return names;
}

// Whether the node can be restarted right now, pausing the program that holds it when one does.
//
// The audio engine keeps the node's pin open for as long as a program renders to the sink, so
// pausing that program is the only way to release the node without ending its stream. Both
// signals are needed: the audio session covers either driver, while the driver still reports
// Streaming for the moment after a player stops, before it suspends.
bool EnsureSinkIdle(const std::string& reference, const std::string& instanceId, std::string& paused,
					std::string& error)
{
	SinkPlayback playback;
	const bool sessionSays = ReadSinkPlayback(instanceId, playback);
	if ((!sessionSays || !playback.playing) && !DriverStreams(reference))
	{
		return true;
	}
	const bool rendering = sessionSays && playback.playing;
	std::string pauseError;
	const bool asked = rendering && PauseSinkPlayback(playback.players, paused, pauseError);
	if ((!rendering || asked) && WaitForSinkRelease(reference, instanceId))
	{
		return true;
	}
	const std::string names = PlayerNames(playback.players);
	error.clear();
	const std::string holder = names.empty() ? std::string("a program") : names;
	if (!rendering)
	{
		error = "the sink is playing (" + holder + ") and the driver is still streaming to it";
	}
	else if (asked)
	{
		error = "the sink is playing (" + holder + ") and it did not let go after being paused";
	}
	else
	{
		error = "the sink is playing (" + holder + ") and it could not be paused" +
				(pauseError.empty() ? std::string() : ": " + pauseError);
	}
	error += ", so Windows cannot restart its A2DP node. Nothing was changed: stop playback, "
			 "then try again.";
	return false;
}

SwitchOutcome SwitchSinkDriver(const std::string& reference, SinkDriver target, SwitchReport& report,
							   std::string& error, bool force)
{
	report = {};
	SinkDriverState state;
	if (!ReadSinkDriver(reference, state, error))
	{
		return SwitchOutcome::Failed;
	}
	if (target == SinkDriver::Unknown)
	{
		error = "choose opena2dp or windows";
		return SwitchOutcome::Failed;
	}
	if (state.current == target)
	{
		// Already installed, but possibly not loaded: a previous switch whose restart was refused
		// finishes here, without a reboot.
		HDEVINFO set = INVALID_HANDLE_VALUE;
		SP_DEVINFO_DATA dev = {};
		if (!FindNode(reference, set, dev, error))
		{
			return SwitchOutcome::Failed;
		}
		SwitchOutcome outcome = SwitchOutcome::Switched;
		if (NeedsRestart(dev))
		{
			if (force)
			{
				if (!RestartNode(dev, error))
				{
					outcome = SwitchOutcome::Failed;
				}
				else if (!NodeRunning(dev))
				{
					error = "the sink's A2DP node did not start on " +
							std::string(SinkDriverName(target));
					outcome = SwitchOutcome::Failed;
				}
			}
			else
			{
				std::string paused;
				const bool idle = EnsureSinkIdle(reference, state.instanceId, paused, error);
				report.pausedPlayer = paused;
				if (!idle)
				{
					outcome = SwitchOutcome::PlaysAudio;
				}
				else if (!RestartNode(dev, error))
				{
					outcome = SwitchOutcome::Failed;
				}
				else if (!NodeRunning(dev))
				{
					error = "the sink's A2DP node did not start on " +
							std::string(SinkDriverName(target));
					outcome = SwitchOutcome::Failed;
				}
			}
		}
		else if (!NodeRunning(dev))
		{
			// The service name alone does not mean the node works: a node that failed to start or
			// was disabled carries the right driver and still plays nothing, so reporting success
			// would hide exactly the silence the switch was asked to fix.
			error = "the sink's A2DP node is on " + std::string(SinkDriverName(target)) +
					" but is not running; reconnect the sink or restart its device";
			outcome = SwitchOutcome::Failed;
		}
		SetupDiDestroyDeviceInfoList(set);
		return outcome;
	}
	const std::string& inf = target == SinkDriver::OpenA2dp ? state.openA2dpInf : state.windowsInf;
	if (inf.empty())
	{
		error = state.problem.empty() ? "the driver package for that choice is not available" : state.problem;
		return SwitchOutcome::Failed;
	}
	if (!force)
	{
		std::string paused;
		if (!EnsureSinkIdle(reference, state.instanceId, paused, error))
		{
			report.pausedPlayer = paused;
			return SwitchOutcome::PlaysAudio;
		}
		report.pausedPlayer = paused;
	}
	HDEVINFO set = INVALID_HANDLE_VALUE;
	SP_DEVINFO_DATA dev = {};
	if (!FindNode(reference, set, dev, error))
	{
		return SwitchOutcome::Failed;
	}
	// The driver the sink is on now, which is what a failed switch has to be able to restore: a
	// sink left with no A2DP source at all is worse than a switch that did not happen.
	const SinkDriver previous = state.current;
	bool switched = ApplyPackage(set, dev, inf, target, error);
	if (!switched)
	{
		const std::string& previousInf = previous == SinkDriver::OpenA2dp	? state.openA2dpInf
										: previous == SinkDriver::Windows ? state.windowsInf
																	 : std::string();
		if (previous == SinkDriver::Unknown || previousInf.empty())
		{
			error += "; the sink has no A2DP driver now, so uninstall and reconnect it";
		}
		else
		{
			// The failed step may have been the restart, which leaves the node stopped: enabling
			// is idempotent and is the first thing the restore needs.
			(void)CM_Enable_DevNode(dev.DevInst, 0);
			std::string restoreError;
			if (ApplyPackage(set, dev, previousInf, previous, restoreError))
			{
				error += "; the sink was put back on " + std::string(SinkDriverName(previous));
			}
			else
			{
				error += "; putting it back on " + std::string(SinkDriverName(previous)) +
						 " failed too (" + restoreError +
						 ") - uninstall and reconnect the sink";
			}
		}
	}
	SetupDiDestroyDeviceInfoList(set);
	return switched ? SwitchOutcome::Switched : SwitchOutcome::Failed;
}

SwitchOutcome ReloadSinkDriver(const std::string& reference, SwitchReport& report, std::string& error,
							   bool force)
{
	report = {};
	SinkDriverState state;
	if (!ReadSinkDriver(reference, state, error))
	{
		return SwitchOutcome::Failed;
	}
	if (state.current != SinkDriver::OpenA2dp)
	{
		error = "the sink is not using OpenA2DP (it is on " + std::string(SinkDriverName(state.current)) +
				"); an update does not switch a sink that did not choose it";
		return SwitchOutcome::Failed;
	}
	if (state.openA2dpInf.empty())
	{
		error = "the OpenA2DP package is not in the driver store; deploy it first";
		return SwitchOutcome::Failed;
	}

	if (!force)
	{
		std::string paused;
		if (!EnsureSinkIdle(reference, state.instanceId, paused, error))
		{
			report.pausedPlayer = paused;
			return SwitchOutcome::PlaysAudio;
		}
		report.pausedPlayer = paused;
	}

	HDEVINFO set = INVALID_HANDLE_VALUE;
	SP_DEVINFO_DATA dev = {};
	if (!FindNode(reference, set, dev, error))
	{
		return SwitchOutcome::Failed;
	}
	const bool applied = ApplyPackage(set, dev, state.openA2dpInf, SinkDriver::OpenA2dp, error);
	if (!applied)
	{
		// ApplyPackage can leave the node stopped when the install was refused; never leave the
		// sink out of the stack.
		(void)CM_Enable_DevNode(dev.DevInst, 0);
	}
	SetupDiDestroyDeviceInfoList(set);
	return applied ? SwitchOutcome::Switched : SwitchOutcome::Failed;
}

} // namespace OpenA2dp::Tools
