// OpenA2dpConfig.exe - desktop settings window for the OpenA2dp A2DP source driver.
//
// One window for every sink the driver owns: it lists the control devices, shows the
// session and what the last negotiation produced, and stores the codec
// preference through SET_PREFERENCE. Status is re-read on a timer; a stored change is
// applied by the driver itself (an active stream renegotiates in place), so the window
// never has to wait or guess.

#include "StatusView.h"
#include "Theme.h"

#include "common/ControlDevice.h"
#include "common/SinkDriver.h"
#include "common/StatusReport.h"
#include "common/Text.h"

#include <OpenA2dp/AacConfig.h>
#include <OpenA2dp/Ioctl.h>
#include <OpenA2dp/Ldac.h>
#include <OpenA2dp/SbcConfig.h>

#include <windows.h>

#include <commctrl.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <windowsx.h>

#include <algorithm>

// The standard controls need the version 6 common controls, or they draw with the classic
// theme. The status panel paints itself and does not depend on it.
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

#include <cfgmgr32.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

namespace OpenA2dp::ConfigUi {
namespace {

// The control devices and the IOCTLs are the ones the CLI uses too; the window keeps the names
// its own code reads naturally with.
using Tools::Device;
using Tools::EnumerateDevices;
using Tools::FormatAddress;
using Tools::OpenControl;
using Tools::ReadEndpointFormat;
using Tools::ReadPreference;
using Tools::ReadStatus;
using Tools::ReadVersion;
using Tools::WriteEndpointFormat;
using Tools::WritePreference;
using Tools::EnumerateSinkNodes;
using Tools::ReadSinkDriver;
using Tools::SinkDriver;
using Tools::SinkDriverState;
using Tools::SinkNode;
using Tools::SwitchOutcome;
using Tools::SwitchReport;
using Tools::SwitchSinkDriver;

// Nothing here is shared with the driver; the control IDs are the only contract between
// the layout and the command handlers.
enum ControlId : int {
	kSinkCombo = 100,
	kRefreshButton,
	kCopyButton,
	kDetailsCheck,
	kStatusList,
	kCodecCombo,
	kCodecTabs,
	kFormatCombo,
	kBitrateCombo,
	kBitpoolCombo,
	kBlocksCombo,
	kSubbandsCombo,
	kAllocationCombo,
	kPacingLeadCombo,
	kPauseGraceCombo,
	kSbcFramesCombo,
	kLdacQualityCombo,
	kAptxHdDepthCombo,
	kApplyButton,
	kDriverButton,
	kRestoreButton,
	kResetCountersButton,
	kMessageLabel,
	kSwitchOverlay,
};

// The captions are constants because the layout measures them: the window is sized to the
// strings it shows instead of to fixed coordinates, so a larger system font or a longer
// caption cannot cut a control off.
constexpr wchar_t kSinkText[] = L"Sink";
constexpr wchar_t kRefreshText[] = L"Refresh";
constexpr wchar_t kCopyText[] = L"Copy";
constexpr wchar_t kDetailsText[] = L"Details";
constexpr wchar_t kApplyText[] = L"Apply";
constexpr wchar_t kRestoreText[] = L"Restore defaults";
// Beside the codec choice, because what it starts over is what a codec experiment produced.
constexpr wchar_t kResetCountersText[] = L"Reset counters";
// The switch names the driver the sink is not on, so the caption reads as the action.
constexpr wchar_t kUseWindowsText[] = L"Use Windows driver";
constexpr wchar_t kUseOpenA2dpText[] = L"Use OpenA2DP driver";
constexpr wchar_t kFinishSwitchText[] = L"Finish driver switch";
constexpr wchar_t kCodecText[] = L"Codec";
constexpr wchar_t kSbcTabText[] = L"SBC";
constexpr wchar_t kAacTabText[] = L"AAC";
constexpr wchar_t kAptxTabText[] = L"aptX";
constexpr wchar_t kAptxHdTabText[] = L"aptX HD";
constexpr wchar_t kAptxLlTabText[] = L"aptX LL";
constexpr wchar_t kLdacTabText[] = L"LDAC";
constexpr wchar_t kAutomaticText[] = L"Automatic (the best both ends support)";
// The widest sample-rate entry any tab can hold, so the columns do not move when the list is
// rebuilt for another codec.
constexpr wchar_t kWidestFormatText[] = L"96000 Hz, 2 ch";
// The sink picker holds whatever name a sink reports, which the driver may change while a
// stream runs. The window is measured from this sample instead of the live list, so a rename
// cannot resize it; the picker itself takes the space the header's buttons leave.
constexpr wchar_t kSinkPickerText[] = L"Headphones (00:00:00:00:00:00)";
// The widest entry each field's list can hold, keyed by control. The sample rate list is rebuilt
// for the open codec and the bitrate list is cut by the link, so a live measurement would move
// the columns and resize the window on every tab switch; this is what the lists can grow to, so
// the window is the same size whatever is open. Every number a stored value can add is shorter
// than the "Default (...)" entries here.
struct WidestField
{
	int id;
	const wchar_t* text;
};
constexpr WidestField kWidestFields[] = {
	{kFormatCombo, kWidestFormatText},
	{kBitrateCombo, L"320 kbps"},
	{kBitpoolCombo, L"Automatic (sink's choice)"},
	{kBlocksCombo, L"Default (16)"},
	{kSubbandsCombo, L"Default (8)"},
	{kAllocationCombo, L"Default (loudness)"},
	{kPacingLeadCombo, L"Default (60 ms)"},
	{kPauseGraceCombo, L"Default (3 s)"},
	{kSbcFramesCombo, L"Default (fill the packet)"},
	{kLdacQualityCombo, L"High (990 kbps)"},
	{kAptxHdDepthCombo, L"24-bit (needs 24-bit stream)"},
};

// A combo box is created with the height of its drop-down list, which is never resized.
constexpr int kComboListHeight = 320;
// The loading bar in the driver switch overlay: the width it reads best at, the height the
// themed control draws its track at, the margin it keeps from a narrow window's edge, and how
// fast the marquee moves.
constexpr int kSwitchBarWidth = 260;
constexpr int kSwitchBarHeight = 16;
constexpr int kSwitchBarMargin = 40;
constexpr UINT kSwitchBarStepMs = 30;
// Rows the session panel shows when the screen has room for them; it scrolls itself for the
// rows that do not fit, so the window never has to scroll as a whole.
constexpr int kMinPanelRows = 6;
constexpr int kMaxPanelRows = 16;

// One table per codec, one tab each and all of them always there, so any codec's settings can
// be read without choosing that codec for the sink: the tabs are the view and the codec choice
// is the drop-down above them.
enum class CodecTab {
	Sbc,
	Aac,
	Aptx,
	AptxLl,
	AptxHd,
	Ldac,
	Count,
};
constexpr int kTabCount = static_cast<int>(CodecTab::Count);

// A row every tab shows. The sample rate, the pacing lead and the pause grace are the open
// tab's codec's own entries, so switching tabs shows that codec's values.
constexpr int kAllTabs = -1;

struct TabInfo
{
	const wchar_t* caption;
};

constexpr TabInfo kTabInfo[] = {
	{kSbcTabText},
	{kAacTabText},
	{kAptxTabText},
	{kAptxLlTabText},
	{kAptxHdTabText},
	{kLdacTabText},
};
static_assert(ARRAYSIZE(kTabInfo) == static_cast<size_t>(kTabCount),
			  "a caption for every codec tab");
// The combo's entry for a stored choice: 0 is automatic, otherwise the codec's tab plus one,
// because SBC's own value would be 0 too.
uint32_t CodecEntryValue(bool automatic, int tab)
{
	return automatic ? 0u : static_cast<uint32_t>(tab) + 1u;
}

// The codec the driver pins the endpoint format for, which is the one whose settings Apply
// writes: the last negotiation's, else the one the stream runs. This mirrors the driver's own
// rule, so the table never shows settings that a rate change would store for another codec -
// which is what made switching the rate move nothing.
uint32_t EndpointCodec(const Ioctl::Status& status)
{
	if (status.negotiatedCodec > 0 && status.negotiatedCodec < Ioctl::kCodecCount)
	{
		return status.negotiatedCodec;
	}
	return status.codec < Ioctl::kCodecCount ? status.codec : 0;
}

// A label and the control it describes, in one of the two columns of the table body.
struct Field
{
	HWND label;
	HWND control;
	int tab;    // CodecTab, or kAllTabs for a row every tab shows
	int column; // 0 = left, 1 = right
	int row;    // row inside the body
};
std::vector<Field> Fields;

constexpr DWORD kWindowStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;

int MaxOf(int first, int second)
{
	return first > second ? first : second;
}
constexpr int kStatusTimerId = 1;
constexpr int kStatusRefreshMs = 1000;
// Posted from the interface notification thread; the list is re-enumerated on the UI thread.
constexpr UINT kDeviceChangeMessage = WM_APP + 1;
// Posted from the switch thread when the install has finished; the window joins it and reads
// the outcome on the UI thread.
constexpr UINT kSwitchDoneMessage = WM_APP + 2;

// The endpoint format combo carries the whole format in its item data: 0 is automatic,
// otherwise rate * 10 + channels (480001 = 48000 Hz mono). One selection, one setting.
constexpr uint32_t FormatComboValue(uint32_t sampleRate, uint32_t channels)
{
	return sampleRate == 0 ? 0u : sampleRate * 10 + channels;
}

// What a sink is doing as far as the window can tell. The driver keeps a sink's control
// device only while the link is up, so a sink with one is connected; a node without one is
// listed by its driver, and a running stream is what makes it playing.
enum class DeviceState {
	Connected,
	Playing,
	Suspended,      // a stream the driver suspended because Windows paused the endpoint
	Unavailable,    // a control link that exists but cannot be read right now
	WindowsDriver,  // an A2DP node the inbox driver owns: listed, but with no control device
	OpenA2dpDriver, // an A2DP node this driver owns but has not started: no control device yet
};

// What the sink list says about one report. A configured stream Windows paused is its own state,
// not "connected": pressing play on this PC resumes it where it left off.
DeviceState DeviceStateOf(const Ioctl::Status& status)
{
	switch (status.mediaState)
	{
	case Ioctl::MediaState::Streaming:
		return DeviceState::Playing;
	case Ioctl::MediaState::Suspended:
		return DeviceState::Suspended;
	default:
		return DeviceState::Connected;
	}
}

// One group of controls: the frame the window draws and the caption on its top line. A
// system group box cannot be used, because it draws itself from the system colours, which
// stay light in a process that has only opted into the dark theme.
struct GroupFrame
{
	RECT rect = {};
	std::wstring caption; // empty: a frame with no caption line
};

struct SinkState
{
	std::vector<Device> devices;
	// One entry per device, so the list is only relabelled when the state really changed.
	std::vector<DeviceState> deviceStates;
	// The name each sink reported, read with the state above. It cannot change while the
	// device exists, so it is cached with the list.
	std::vector<std::wstring> deviceNames;
	size_t selected = 0;
	HANDLE control = INVALID_HANDLE_VALUE;
	bool open = false;
	// The sink-codec mask the codec drop-down was last built from: a discovery changes what the
	// sink advertises, and the entries say which codecs it found.
	uint32_t codecChoices = 0;
	std::string reference;
	// Which A2DP source driver owns the selected sink: it decides what the switch offers, and
	// a sink on the inbox driver has no control device to open at all.
	SinkDriver driver = SinkDriver::Unknown;
	bool driverSwitchable = false;
	// The driver is installed on the node but its restart was refused; the button finishes it.
	bool driverRestartPending = false;
	std::wstring driverProblem;
	Ioctl::Status status = {};
	Ioctl::Preference preference = {};
	Ioctl::EndpointFormat endpointFormat = {};
	Ioctl::VersionInfo version = {};
	std::wstring message; // the outcome of the last action, shown under the controls
	HFONT font = nullptr;  // the window's font, owned by the window
	bool details = false;  // show every field, including the ones the formatted lines hide
	HCMNOTIFICATION notify = nullptr; // control-device arrival/removal
	HWND sinkLabel = nullptr;
	HWND sessionPanel = nullptr;
	// The codec whose table the pane shows, and whether the stored choice lets the driver pick
	// rather than naming a codec. The two are independent: the tabs are the view.
	int tab = 0;
	bool automatic = true;
	HWND codecLabel = nullptr;
	// Covers the window while a driver switch runs, so the install cannot be started twice and
	// the window reads as working. The bar inside it is the loading animation.
	HWND switchOverlay = nullptr;
	HWND switchProgress = nullptr;
	bool switching = false;
	// The switch runs on its own thread, because the install blocks for seconds and the bar has
	// to keep moving while it does. The thread writes these and then posts the message that
	// ends the switch; the window reads them once it has joined the thread.
	HANDLE switchThread = nullptr;
	std::wstring switchTitle;
	SinkDriver switchTarget = SinkDriver::Unknown;
	SwitchOutcome switchOutcome = SwitchOutcome::Failed;
	SwitchReport switchReport;
	std::string switchError;
	// Owns the one tooltip window the fields share; a child of the frame, so it goes with it.
	HWND tooltip = nullptr;
	// The full text of the sink list item under the pointer, while the list cuts it off; the
	// tooltip control keeps the pointer, so the string has to outlive the message.
	std::wstring sinkItemTip;
	int sinkItemTipIndex = -1;
	// The client size the layout settled on. Both only grow, so a measurement that changes with
	// the shown codec or with a sink the driver renames cannot resize the window under the
	// user's hand.
	int laidOutWidth = 0;
	int laidOutHeight = 0;
	// The window has been sized once, which is also when it is centered; resizing for a longer
	// message afterwards keeps the corner the user has it at.
	bool placed = false;
	std::vector<GroupFrame> groups; // filled by ApplyLayout, drawn by WM_PAINT
};

// Relabels a sink in the list and re-reads every sink's state; defined with the sink list
// code below, which the status refresh calls into.
void UpdateDeviceItemLabel(HWND hwnd, size_t device, DeviceState state);
void RefreshDeviceLabels(HWND hwnd);
// The window's layout; the tab code below rebuilds lists and then asks for it.
void ApplyLayout(HWND hwnd);
// Puts the window in front of whatever the user was looking at when it opens.
void BringToFront(HWND hwnd);
// "name (address)", which the list, the message line and the report share.
std::wstring SinkTitle(const std::string& reference, const std::wstring& name);

std::wstring Format(const wchar_t* format, ...)
{
	wchar_t text[512];
	va_list args;
	va_start(args, format);
	(void)_vsnwprintf_s(text, ARRAYSIZE(text), _TRUNCATE, format, args);
	va_end(args);
	return text;
}

// The same report OpenA2dpCtl prints, so the two surfaces can never disagree; the window
// only adds the CRLF line endings a multiline edit control needs.
std::wstring ReportText(const SinkState& state)
{
	if (!state.open)
	{
		return state.message;
	}
	Tools::StatusReportInput input;
	input.title = Tools::Utf8(Format(L"Sink %s", Tools::Widen(FormatAddress(state.reference)).c_str()));
	input.status = &state.status;
	input.preference = &state.preference;
	input.version = &state.version;
	input.verbose = state.details;
	const std::wstring report = Tools::Widen(Tools::BuildStatusReport(input));
	std::wstring text;
	text.reserve(report.size() + 32);
	for (const wchar_t character : report)
	{
		if (character == L'\n')
		{
			text += L"\r\n";
		}
		else
		{
			text += character;
		}
	}
	return text;
}

SinkState* StateOf(HWND hwnd)
{
	return reinterpret_cast<SinkState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

// The message is a sentence that wraps to the window's width, so a longer one makes the window
// taller rather than being cut; the layout reads it from the state, which is also what the report
// prints.
void SetMessage(HWND hwnd, const std::wstring& message)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr)
	{
		return;
	}
	state->message = message;
	SetWindowTextW(GetDlgItem(hwnd, kMessageLabel), message.c_str());
	// The line's height is the layout's answer, so the window is resized for the new sentence -
	// either way, because a shorter one should give the room back instead of leaving a band.
	state->laidOutHeight = 0;
	ApplyLayout(hwnd);
}

int TextWidth(HDC dc, const wchar_t* text)
{
	SIZE size = {};
	if (dc == nullptr || text == nullptr || *text == L'\0' ||
		GetTextExtentPoint32W(dc, text, static_cast<int>(wcslen(text)), &size) == FALSE)
	{
		return 0;
	}
	return size.cx;
}

// Height a sentence needs at the given width, so a long message wraps onto more lines
// instead of being cut; the string is what decides, not a fixed control height.
int TextHeight(HDC dc, const wchar_t* text, int width)
{
	if (dc == nullptr || text == nullptr || *text == L'\0' || width <= 0)
	{
		return 0;
	}
	RECT rect = {0, 0, width, 0};
	DrawTextW(dc, text, -1, &rect, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
	return rect.bottom - rect.top;
}

// The widest item in a combo, which is what its width has to fit.
// The widest entry a list can hold, or null for a control this window does not size that way.
const wchar_t* WidestFieldText(int id)
{
	for (const WidestField& field : kWidestFields)
	{
		if (field.id == id)
		{
			return field.text;
		}
	}
	return nullptr;
}

int ComboContentWidth(HDC dc, HWND combo)
{
	int widest = 0;
	const LRESULT count = SendMessageW(combo, CB_GETCOUNT, 0, 0);
	for (LRESULT index = 0; index < count; ++index)
	{
		const LRESULT length = SendMessageW(combo, CB_GETLBTEXTLEN, static_cast<WPARAM>(index), 0);
		if (length == CB_ERR || length <= 0)
		{
			continue;
		}
		std::wstring text(static_cast<size_t>(length) + 1, L'\0');
		if (SendMessageW(combo, CB_GETLBTEXT, static_cast<WPARAM>(index),
						 reinterpret_cast<LPARAM>(text.data())) == CB_ERR)
		{
			continue;
		}
		widest = MaxOf(widest, TextWidth(dc, text.c_str()));
	}
	return widest;
}

int WorkAreaHeight(HWND hwnd)
{
	MONITORINFO monitor = {};
	monitor.cbSize = sizeof(monitor);
	if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &monitor))
	{
		return monitor.rcWork.bottom - monitor.rcWork.top;
	}
	return 720;
}

// Places one control. A combo is given the height it was created with, because that height is
// its drop-down list and not the row it occupies.
void Place(HWND control, int x, int y, int width, int height)
{
	SetWindowPos(control, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
}

// The loading bar sits in the middle of the overlay, whatever the window's size.
void PlaceSwitchBar(HWND bar, int width, int height)
{
	if (bar == nullptr)
	{
		return;
	}
	int barWidth = width - kSwitchBarMargin * 2;
	if (barWidth > kSwitchBarWidth)
	{
		barWidth = kSwitchBarWidth;
	}
	Place(bar, (width - barWidth) / 2, (height - kSwitchBarHeight) / 2, barWidth,
		  kSwitchBarHeight);
}

// Which section of the list a report line belongs to, or null for the raw field dump, whose
// section the report marks itself.
const wchar_t* SectionForLabel(const std::string& label)
{
	if (label == "AVDTP" || label == "media" || label == "codec" || label == "media MTU" ||
		label == "latency" || label == "latency peak" || label == "underruns" ||
		label == "trimmed" || label == "in flight")
	{
		return L"Session";
	}
	if (label == "sink name" || label == "sink formats")
	{
		return L"Sink";
	}
	if (label == "endpoint format" || label == "preference" || label == "SBC bitpool" ||
		label == "AAC bitrate" || label == "SBC frame" || label == "listed formats" ||
		label == "refused streams")
	{
		return L"Endpoint";
	}
	if (label == "encoder" || label == "rings" || label == "counters" || label == "last error" ||
		label == "pacing lead" || label == "buffered" || label == "capacity")
	{
		return L"Service";
	}
	return label == "ABI" || label == "driver" ? L"Version" : nullptr;
}

// A value that reports a failure is coloured, so a glance is enough; the label keeps the
// report's casing for the acronyms and gets a leading capital for the rest.
RowTone ToneForLabel(const std::string& label, const std::string& value)
{
	if (label == "last error")
	{
		return value == "none" ? RowTone::Normal : RowTone::Error;
	}
	if ((label == "ABI" || label == "driver") && value.find("not match") != std::string::npos)
	{
		return RowTone::Error;
	}
	// A stream that lost audio to a short lead is a warning, not a failure: it plays, but the
	// listener heard the gap. The counts cover the window since the last reset, so the tone
	// says this headset has lost audio and the count says whether it still is: a number that
	// stopped growing is a fault that stopped.
	if ((label == "underruns" || label == "trimmed" || label == "not copied" ||
		 label == "service silence") &&
		!value.empty() && value[0] != '0')
	{
		return RowTone::Warning;
	}
	if (label == "media" || label == "AVDTP")
	{
		if (value == "Failed")
		{
			return RowTone::Error;
		}
		if (value == "Streaming")
		{
			return RowTone::Good;
		}
		if (value == "Suspended")
		{
			return RowTone::Warning;
		}
	}
	if (label == "encoder")
	{
		return value == "Registered" ? RowTone::Good : RowTone::Error;
	}
	return RowTone::Normal;
}

std::wstring RowLabel(const std::string& label)
{
	if (label.empty() || label[0] < 'a' || label[0] > 'z')
	{
		return Tools::Widen(label);
	}
	std::string capital = label;
	capital[0] = static_cast<char>(capital[0] - 'a' + 'A');
	return Tools::Widen(capital);
}

// What a session row means, shown when the pointer rests on it. Every explanation says what the
// value is, what normal looks like and what to change when it is not, in plain language for the
// person using the headset. The labels are the ones BuildStatusReport prints, so the text lives
// beside the row it explains instead of in a help file that would drift. A row with no entry is
// left unexplained - the raw fields exist to be copied into a bug report rather than read.
struct RowTip
{
	const char* label;
	const wchar_t* text;
};

constexpr RowTip kRowTips[] = {
	{"AVDTP",
	 L"Where the Bluetooth audio connection is. A2DP is the audio streaming standard; AVDTP "
	 L"is the channel that sets it up. The normal values, in order:\n\n"
	 L"IDLE - not connected; nothing is negotiated.\n"
	 L"DISCOVERING - asking the headset what audio it supports.\n"
	 L"GETTINGCAPABILITIES - reading one of its audio endpoints.\n"
	 L"CONFIGURING - asking it to accept a codec and settings.\n"
	 L"CONFIGURED - accepted; the channel that carries audio opens next.\n"
	 L"OPENING - opening that channel.\n"
	 L"OPEN - ready to start.\n"
	 L"STARTING - asking the headset to play.\n"
	 L"STREAMING - sound is flowing.\n"
	 L"SUSPENDING - pausing while keeping the connection for a quick resume.\n"
	 L"CLOSING - ending playback cleanly.\n"
	 L"ABORTING - tearing down after an error or timeout.\n"
	 L"FAILED - the connection broke or the headset refused.\n\n"
	 L"If it never reaches STREAMING, the problem is the connection or codec support; no "
	 L"audio setting can fix FAILED. Reconnect the headset and check the logs."},
	{"media",
	 L"What the audio path on this PC is doing. Every value:\n\n"
	 L"IDLE - no stream is running.\n"
	 L"WAITINGFORENCODER - the stream is set up and waiting for the encoder helper (the "
	 L"service that compresses AAC, aptX or LDAC) to deliver its first frame.\n"
	 L"STREAMING - audio is flowing.\n"
	 L"SUSPENDED - ready but paused because Windows paused the endpoint.\n"
	 L"FAILED - the stream hit an error and stopped.\n\n"
	 L"SUSPENDED while a player is running means the player or Windows paused the endpoint, "
	 L"not that Bluetooth dropped. FAILED starts a new stream on the next playback; check "
	 L"Last error and the logs."},
	{"endpoint",
	 L"Whether Windows is sending audio to this endpoint. Every value:\n\n"
	 L"RUNNING - a player has the endpoint open and is clocking it, so the Bluetooth stream "
	 L"follows it.\n"
	 L"PAUSED - nothing is playing, or the player paused. The stream is suspended after the "
	 L"pause grace, or kept running so a quick resume skips START.\n\n"
	 L"PAUSED is normal when music is stopped, so check this before blaming the driver. A player "
	 L"that plays nothing while this says RUNNING is worth a look at AVDTP and Media."},
	{"link",
	 L"The power state of the Bluetooth link to the headset, and how long the driver's last "
	 L"request to wake it took. Every value:\n\n"
	 L"ACTIVE - the link is fully on and packets can go at any time. Normal while audio runs.\n"
	 L"HOLD - the link is briefly parked; rare while audio runs.\n"
	 L"SNIFF - the link sleeps and listens only in short slots, which saves the headset's "
	 L"battery and is normal while paused. A start on a sniff link waits for the next slot, "
	 L"which is heard as a moment of silence before the first sound.\n"
	 L"PARK - the link is almost off and takes longer to wake.\n"
	 L"NOT READ - the stack did not answer, usually because the headset is disconnected.\n\n"
	 L"The last wake is the request the driver makes just before it starts a stream. A few "
	 L"milliseconds means the link was already awake; a long wake matches the delay you hear "
	 L"at the start. Nothing is disabled: the Bluetooth stack puts the link back to sleep on its "
	 L"own once audio stops."},
	{"sink jack",
	 L"Windows reports the headphone jack as unplugged while it rebuilds the endpoint.\n\n"
	 L"This happens for a moment after a format change. No player can open a stream until "
	 L"the jack returns, so expect a short silence and let the player resume. If it stays "
	 L"unplugged, check Listed formats and Refused streams."},
	{"latency",
	 L"Delay added by the driver: the pacing lead plus the audio currently buffered.\n\n"
	 L"The headset adds its own delay, which Bluetooth does not report, so the real "
	 L"click-to-ear delay is higher than this. Lower feels snappier; too low causes gaps. "
	 L"Watch this while tuning Pacing lead - it is the number that changes as the buffer "
	 L"fills."},
	{"latency peak",
	 L"The highest driver-side latency seen since the last counter reset.\n\n"
	 L"It catches a short stall that is already over. A little above the pacing lead is "
	 L"normal; far above it means something held up the PC or the link for a moment, even if "
	 L"you did not hear it. A new stream does not clear it - press Reset counters to start a "
	 L"fresh measurement."},
	{"worst gaps",
	 L"The longest interruption each stage saw since the last counter reset.\n\n"
	 L"Render is the audio engine delivering PCM late; frames is the encoder service falling "
	 L"behind; send is one Bluetooth send taking too long. If a gap is larger than the pacing "
	 L"lead, it explains the underruns or trimmed audio - raise the lead. If every gap is "
	 L"smaller, the lead has enough margin.\n\n"
	 L"The send figure also shows two parts: time in the Bluetooth transport, and time until "
	 L"the driver's background work ran. A large first part is the link or headset; a large "
	 L"second part means this PC was busy. Reset counters starts the window over."},
	{"in flight",
	 L"Media packets the Bluetooth transport holds right now, and how many it can hold.\n\n"
	 L"This is a live number, not a setting: a stream normally has one or two packets out, "
	 L"more at a start and after a stall. The first number is the moment of this report, so it "
	 L"is often zero; the peak is the most seen at once since Reset counters. A peak that stays "
	 L"at the maximum means the link or the headset is not completing sends, which shows up as "
	 L"trimmed or late audio. Compare it with Worst gaps and the send failure count."},
	{"not copied",
	 L"Audio Windows handed over too late, or while the driver's buffer was full, so it "
	 L"could not be copied.\n\n"
	 L"You hear a skip. Unlike trimming, nothing extra was buffered to trade away - the PC "
	 L"missed the deadline. If this grows while Underruns does not, the cause is usually the "
	 L"PC: a busy processor, a long interrupt or power saving, not the headset. Audio "
	 L"deliberately discarded at a stream start or format change is not counted."},
	{"service silence",
	 L"Audio the encoder service replaced with silence because its input held less than one "
	 L"frame.\n\n"
	 L"You hear a small gap. A little at startup is harmless; a count that keeps growing "
	 L"means the service is late, was restarted, or the PC is too busy to feed it. Check the "
	 L"service before blaming the headset."},
	{"underruns",
	 L"Packets the driver filled with silence because the audio it needed arrived late.\n\n"
	 L"Each is a tiny gap or click. A growing count means the pacing lead is too short for "
	 L"this headset or link - raise it. A number that stopped is history; press Reset "
	 L"counters to start a clean measurement. Compare with Worst gaps: a send gap larger than "
	 L"the lead points at Bluetooth, not the codec."},
	{"trimmed",
	 L"Old audio the driver dropped to catch back up with live sound after a backlog.\n\n"
	 L"You hear a skip instead of a growing delay. A small amount after a link stall is "
	 L"normal; if it keeps growing, check Worst gaps and raise Pacing lead. Reset counters "
	 L"starts the count over."},
	{"codec",
	 L"The codec, sample rate, channel count and bitrate of the running stream.\n\n"
	 L"This is what decides sound quality: LDAC and aptX HD usually beat AAC, and AAC "
	 L"usually beats SBC; a low bitrate can make any of them sound flat. If SBC is running "
	 L"when you expected better, check Preference, Encoder and Sink formats - the headset or "
	 L"the encoder service may not offer the better codec."},
	{"media MTU",
	 L"The largest media packet the headset accepts on this connection, and the AAC bitrate "
	 L"one packet can carry.\n\n"
	 L"MTU means maximum transmission unit. The headset grants it when the audio channel "
	 L"opens; this driver accepts up to 1562 bytes, where any AAC frame fits. Most headsets "
	 L"grant 895, which carries AAC at 160 kbps at 44.1 kHz and 192 kbps at 48 kHz. Before the "
	 L"channel opens, a stream is set up for 895 and corrected once the real size is known. "
	 L"The headset sets this, not the codec setting: if AAC sounds worse than expected, "
	 L"compare this value with the AAC bitrate."},
	{"sink name",
	 L"The Bluetooth name the headset reported.\n\n"
	 L"It identifies which headset this window and report describe. It does not affect "
	 L"sound."},
	{"sink formats",
	 L"The sample rates, channel counts and codecs the headset advertised when it connected.\n\n"
	 L"A codec missing here cannot be used, whatever is forced. If the list looks stale or "
	 L"incomplete, disconnect and reconnect the headset. The rates listed here also limit "
	 L"what Endpoint format can offer."},
	{"listed formats",
	 L"The PCM formats the endpoint currently offers Windows.\n\n"
	 L"PCM is the uncompressed audio Windows sends. Windows can open a stream only in one of "
	 L"these formats; none means every player stays silent. Check Sink jack and Endpoint "
	 L"format. Automatic lists every format the codec can play; a pinned format leaves only "
	 L"that one."},
	{"refused streams",
	 L"Streams Windows tried to open in a format this endpoint does not offer, plus the last "
	 L"refused format.\n\n"
	 L"A growing count means a player is asking for something unavailable, so it may be "
	 L"silent. Check Endpoint format and Listed formats: a pinned format can exclude what the "
	 L"player wants. Press Reset counters after fixing the player to start the count over."},
	{"endpoint format",
	 L"Which PCM format the endpoint offers Windows: automatic, or one pinned format.\n\n"
	 L"Windows uses the first format in the list, and the Sound settings picker does not "
	 L"reach this driver, so pinning here is how you choose. Pinning also limits apps that "
	 L"open the output in exclusive mode and leaves only that format for the codec. It does "
	 L"not force the codec - use Preference for that. A change briefly unplugs and rebuilds "
	 L"the endpoint."},
	{"preference",
	 L"The saved codec choice for this headset.\n\n"
	 L"Automatic uses the best codec both ends support, in this order: LDAC, then aptX HD, "
	 L"aptX, AAC and SBC. aptX LL is never automatic: force it when its lower latency is "
	 L"worth its lower margin. Forcing one helps when testing or when Automatic chooses a codec "
	 L"that stutters; a codec the headset does not advertise is refused rather than replaced. "
	 L"The settings tabs do not change this choice, and it is stored per headset."},
	{"LDAC quality",
	 L"The saved LDAC quality mode: High, Standard or Mobile.\n\n"
	 L"High gives the best sound at the highest bitrate but needs a strong link; Standard "
	 L"and Mobile trade quality for range and stability. This is a local setting - the "
	 L"headset is not told which mode is used. It only applies when LDAC is running."},
	{"SBC bitpool",
	 L"The saved SBC bitpool: how many bits SBC uses per frame.\n\n"
	 L"Higher usually sounds better and makes larger packets. The value is clamped to the "
	 L"headset's range; the default is the headset's own choice, capped at 53. Raise it only "
	 L"if the headset stays stable, and lower it if audio stutters. Only SBC uses it."},
	{"AAC bitrate",
	 L"The saved AAC bitrate target, capped by the headset and the media packet.\n\n"
	 L"Higher gives better sound and uses more of the link. The default is the highest the "
	 L"link can carry, which is right for most cases; lower it if high-quality AAC stutters. "
	 L"The stream may run below the stored value when the packet is small. Only AAC uses it."},
	{"pacing lead",
	 L"How far ahead of Windows' audio clock the driver sends sound, after applying the "
	 L"codec's minimum.\n\n"
	 L"This is the main latency/stability trade-off. Raise it if Underruns or Trimmed grows; "
	 L"lower it for less delay if playback stays clean. The Latency line is this lead plus "
	 L"Buffered. A new value is used when the next stream starts."},
	{"SBC frames",
	 L"The saved limit on SBC frames per packet; 0 fills the packet.\n\n"
	 L"Fewer frames make a shorter packet and reduce delay, but need more packets per second "
	 L"and can stutter on a weak link. It works with Pacing lead: a shorter lead may need "
	 L"fewer frames. Only SBC uses it."},
	{"SBC frame",
	 L"The saved SBC frame shape: blocks, subbands and bit allocation.\n\n"
	 L"These control how SBC packs sound into a frame. The defaults - 16 blocks, 8 subbands, "
	 L"loudness - are the usual best choice. Shorter frames reduce delay but can sound worse, "
	 L"and the headset must support the shape. It works together with Bitpool and Frames per "
	 L"packet."},
	{"ABI",
	 L"The driver interface version this tool speaks.\n\n"
	 L"The driver, encoder service and tools must come from the same build. A mismatch means "
	 L"settings and numbers cannot be trusted - reinstall all of them together."},
	{"driver",
	 L"The driver build version.\n\n"
	 L"A different version is informational while the ABI matches; the ABI row says whether "
	 L"the tool and driver are from the same build."},
	{"encoder",
	 L"Whether the encoder service has registered the codecs that need it: AAC, aptX, aptX "
	 L"HD and LDAC. Every value:\n\n"
	 L"REGISTERED - the service is running, so those codecs can be negotiated.\n"
	 L"NOT REGISTERED - it is stopped, crashed, or from another build, so those codecs cannot "
	 L"be used and the driver falls back to SBC, which usually sounds worse.\n\n"
	 L"Check that the OpenA2DP service is running and from the same build as the driver. SBC "
	 L"does not need the service."},
	{"buffered",
	 L"Audio the driver's buffers hold right now, in milliseconds and bytes.\n\n"
	 L"Small and steady is healthy. If it keeps climbing, audio is piling up and the driver "
	 L"will trim older sound to return to live - you hear a skip instead of growing delay. "
	 L"Compare with Pacing lead and Worst gaps."},
	{"capacity",
	 L"The maximum each driver buffer can hold, and the largest encoded frame it accepts.\n\n"
	 L"This is a safety limit, not a target. Buffered normally stays well below it; reaching "
	 L"it means something stalled, and the excess audio is trimmed."},
	{"counters",
	 L"A compact summary: packets sent, dropped records, underruns, failed sends and trimmed "
	 L"bytes.\n\n"
	 L"Use Details or Copy for a bug report. The counts cover the window since the last Reset "
	 L"counters. A count that is growing matters more than a large one: a number that stopped "
	 L"means the fault stopped."},
	{"last error",
	 L"The Windows error code from the most recent failed media operation, or none when "
	 L"healthy.\n\n"
	 L"A code means a send or buffer operation failed; the stream may have recovered or "
	 L"fallen back to another codec. Include it in a bug report and check the driver log. It "
	 L"stays until another failure replaces it; Reset counters clears counters, not this "
	 L"record."},
};

const wchar_t* RowTipFor(const std::string& label)
{
	for (const RowTip& tip : kRowTips)
	{
		if (label == tip.label)
		{
			return tip.text;
		}
	}
	return nullptr;
}

std::vector<StatusRow> BuildStatusRows(const SinkState& state)
{
	std::vector<StatusRow> rows;
	if (!state.open)
	{
		return rows;
	}
	Tools::StatusReportInput input;
	input.status = &state.status;
	input.preference = &state.preference;
	input.version = &state.version;
	input.verbose = state.details;
	const std::string report = Tools::BuildStatusReport(input);

	std::wstring section;
	bool rawFields = false;
	size_t begin = 0;
	while (begin < report.size())
	{
		const size_t end = report.find('\n', begin);
		const std::string line = report.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
		begin = end == std::string::npos ? report.size() : end + 1;
		if (line.find("-- raw fields --") != std::string::npos)
		{
			rawFields = true;
			rows.push_back({true, L"Raw fields", std::wstring(), RowTone::Normal});
			continue;
		}
		std::string label;
		std::string value;
		if (!Tools::SplitReportLine(line, rawFields ? 28 : 16, label, value))
		{
			continue;
		}
		if (!rawFields)
		{
			const wchar_t* const next = SectionForLabel(label);
			if (next != nullptr && section != next)
			{
				section = next;
				rows.push_back({true, next, std::wstring(), RowTone::Normal});
			}
		}
		StatusRow row;
		row.label = RowLabel(label);
		row.value = Tools::Widen(value);
		row.tone = ToneForLabel(label, value);
		if (const wchar_t* const tip = RowTipFor(label))
		{
			row.tip = tip;
		}
		rows.push_back(std::move(row));
	}
	return rows;
}

void RefreshStatusView(HWND hwnd)
{
	const SinkState* state = StateOf(hwnd);
	if (state == nullptr)
	{
		return;
	}
	const std::wstring empty = state->message.empty() ? L"No OpenA2DP device is available." : state->message;
	UpdateStatusView(hwnd, kStatusList, BuildStatusRows(*state), empty);
}

HWND CreateChild(HWND parent, const wchar_t* className, const wchar_t* text, DWORD style, int x, int y,
				 int width, int height, int id, HFONT font)
{
	const HWND child = CreateWindowExW(0, className, text, WS_CHILD | WS_VISIBLE | style, x, y, width, height,
									   parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
									   GetModuleHandleW(nullptr), nullptr);
	if (child != nullptr && font != nullptr)
	{
		SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
	}
	return child;
}

// What a field changes, how it affects the sound and how it works with the other settings, shown
// when the pointer rests on its box. The descriptions live here, next to the fields they
// describe, rather than in a help file that would drift from the code.
struct FieldTip
{
	int id;
	const wchar_t* text;
};

constexpr FieldTip kFieldTips[] = {
	{kSinkCombo,
	 L"The headset this window controls.\n\n"
	 L"Settings are stored separately for each headset, so changing this one never alters "
	 L"another. Switching also reloads every field below from that headset's saved settings. "
	 L"Reset counters clears the selected headset's counters only."},
	{kCodecCombo,
	 L"Which codec the Bluetooth stream may use.\n\n"
	 L"Automatic is the normal choice: the driver uses the best codec both the headset and "
	 L"this PC support, in the order LDAC, aptX HD, aptX, AAC, SBC. Force a codec only to "
	 L"test one or when Automatic picks one that stutters; a codec the headset does not "
	 L"advertise is refused instead of being replaced. The tabs below show settings and do "
	 L"not change this choice."},
	{kBitrateCombo,
	 L"The AAC quality target, in kilobits per second.\n\n"
	 L"Higher gives cleaner sound but uses more Bluetooth bandwidth. The headset's maximum "
	 L"and the size of one media packet cap it, so the stream may run below this number. "
	 L"Leave it on the default for the best the link can carry; lower it only if "
	 L"high-quality AAC stutters. It has no effect unless AAC is the codec in use."},
	{kBitpoolCombo,
	 L"SBC's main quality control: how many bits it uses per frame.\n\n"
	 L"Higher usually means better sound and larger packets. The headset sets a minimum and "
	 L"maximum, so the value is clamped to its range. The default takes the headset's own "
	 L"preference; if you raise it, watch for stutter or growing counters, because the extra "
	 L"bits can crowd the link. Only SBC uses it."},
	{kBlocksCombo,
	 L"How many audio blocks make up one SBC frame.\n\n"
	 L"More blocks make a longer frame: fewer packets per second, but more audio in each and "
	 L"a little more delay. 16 is the usual choice; 4 or 8 can shorten the frame and reduce "
	 L"delay, but may reduce quality or compatibility. It works with Frames per packet - "
	 L"together they decide how much audio one Bluetooth packet carries."},
	{kSubbandsCombo,
	 L"How finely SBC divides the audio band.\n\n"
	 L"8 subbands separate high and low sounds more precisely than 4 and are the default, "
	 L"usually giving cleaner treble. 4 can be slightly easier to encode but sounds duller. "
	 L"The choice also affects the bitpool range SBC can use, and the headset must support "
	 L"it."},
	{kAllocationCombo,
	 L"How SBC decides where to spend its bits.\n\n"
	 L"Loudness follows how the ear hears and usually gives the fullest sound; SNR "
	 L"(signal-to-noise ratio) spreads the bits evenly and can make quiet details clearer. "
	 L"Loudness is the default and the better choice for music. It only matters while SBC is "
	 L"in use."},
	{kLdacQualityCombo,
	 L"How much data LDAC sends: High (990 kbps), Standard (660 kbps) or Mobile "
	 L"(330 kbps).\n\n"
	 L"High gives the best sound but needs a strong link. Use Standard or Mobile if audio "
	 L"stutters or the headset is far away. This is a local setting - the headset is not told "
	 L"which mode is in use - and it applies the next time an LDAC stream starts."},
	{kAptxHdDepthCombo,
	 L"How aptX HD is fed: 16-bit (default) or 24-bit.\n\n"
	 L"16-bit keeps the endpoint on the format Windows creates reliably; each sample is "
	 L"expanded exactly to the 24-bit word aptX HD encodes, so nothing the source carried is "
	 L"lost. 24-bit makes the endpoint list a packed 24-bit stream instead, so Windows hands "
	 L"the encoder its full 24-bit samples. The change applies at the next stream start."},
	{kPacingLeadCombo,
	 L"How far ahead of Windows' audio clock the driver sends this codec's sound. This is the "
	 L"main latency control for that codec. The value belongs to the codec whose tab is open, "
	 L"and aptX LL has a fixed lead and does not use this setting.\n\n"
	 L"A longer lead gives the PC and Bluetooth more time to recover from delays, so audio is "
	 L"more stable but reaches the headset later. A shorter lead feels snappier and raises the "
	 L"risk of gaps; the driver never goes below one packet of the codec. Start at "
	 L"60 ms. Raise it if Underruns or Trimmed grows; lower it one step at a time if playback "
	 L"stays clean. The Latency line is this lead plus Buffered."},
	{kPauseGraceCombo,
	 L"How long a paused stream of this codec is kept before it is suspended. The value belongs "
	 L"to the codec whose tab is open.\n\n"
	 L"A pause shorter than this resumes at once, without an AVDTP START round trip; a longer "
	 L"one suspends the stream and the next play pays for START. Raising it makes short breaks "
	 L"- a seek, a notification, a video pausing - start instantly, at the cost of a silent "
	 L"stream staying up while nothing plays. Lowering it saves the sink's battery. The default "
	 L"is 3 seconds."},
	{kSbcFramesCombo,
	 L"How many SBC frames one Bluetooth packet carries.\n\n"
	 L"Automatic fills the packet, which is the most efficient. Fewer frames make the packet "
	 L"shorter and reduce delay, but need more packets per second and can overload a weak "
	 L"link. If you lower the pacing lead, fewer frames can help; if sound stutters, go back "
	 L"to Automatic. Only SBC uses it."},
	{kFormatCombo,
	 L"The PCM format Windows may use for the selected codec: sample rate and channels.\n\n"
	 L"Automatic offers every format the codec and headset support. Pinning one makes it the "
	 L"only format offered, so Windows uses it; the Sound settings picker does not reach this "
	 L"driver, which is why the choice lives here. Pinning also limits apps that open the "
	 L"output in exclusive mode. It does not force the codec - use the Codec box for that. "
	 L"Changing it briefly interrupts audio while Windows rebuilds the endpoint; a format "
	 L"this codec cannot play "
	 L"is refused."},
};

const wchar_t* TipFor(int id)
{
	for (const FieldTip& tip : kFieldTips)
	{
		if (tip.id == id)
		{
			return tip.text;
		}
	}
	return nullptr;
}

// The id of the tooltip's tracking tool for a sink list item; the controls use their HWND.
constexpr UINT_PTR kSinkItemTipId = 1;

// Adds one control to the shared tooltip. The tooltip control keeps its own copy of the text,
// and TTF_SUBCLASS is what makes it watch the control's mouse without a message hook.
void AddTooltip(HWND tooltip, HWND parent, HWND control, const wchar_t* text)
{
	if (tooltip == nullptr || control == nullptr || text == nullptr)
	{
		return;
	}
	TTTOOLINFOW tool = {};
	tool.cbSize = sizeof(tool);
	tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
	tool.hwnd = parent;
	tool.uId = reinterpret_cast<UINT_PTR>(control);
	tool.lpszText = const_cast<LPWSTR>(text);
	SendMessageW(tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
}

// The tooltip every field box shares: one window, one delay, so hovering any of them behaves
// the same. Created once, with the first set of controls.
HWND EnsureTooltip(HWND hwnd, SinkState* state)
{
	if (state == nullptr)
	{
		return nullptr;
	}
	if (state->tooltip == nullptr)
	{
		state->tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
										 WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT,
										 CW_USEDEFAULT, CW_USEDEFAULT, hwnd, nullptr,
										 GetModuleHandleW(nullptr), nullptr);
		if (state->tooltip != nullptr)
		{
			SetWindowPos(state->tooltip, HWND_TOPMOST, 0, 0, 0, 0,
						 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
			// Long enough that moving across the window does not flash tips, short enough that
			// resting on a box answers without a wait.
			SendMessageW(state->tooltip, TTM_SETDELAYTIME, TTDT_INITIAL, 400);
			// Wrap long explanations instead of running them across the screen; the fields keep
			// their own line breaks for the sentence boundary.
			SendMessageW(state->tooltip, TTM_SETMAXTIPWIDTH, 0, 360);
			// A tracking tool for the sink list items, which the list subclass shows only when
			// an item is wider than its field. Unlike the tools above, it is positioned by hand.
			TTTOOLINFOW item = {};
			item.cbSize = sizeof(item);
			item.uFlags = TTF_TRACK | TTF_ABSOLUTE;
			item.hwnd = hwnd;
			item.uId = kSinkItemTipId;
			item.lpszText = const_cast<LPWSTR>(L"");
			SendMessageW(state->tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&item));
		}
	}
	return state->tooltip;
}

// A label and its field, which the layout sizes from the label text and the combo contents.
void CreateField(HWND hwnd, const wchar_t* text, int id, int tab, int column, int row, HFONT font)
{
	const HWND label = CreateChild(hwnd, L"STATIC", text, SS_LEFT, 0, 0, 10, 10, 0, font);
	const HWND control = CreateChild(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, 0,
									 10, kComboListHeight, id, font);
	Fields.push_back({label, control, tab, column, row});

	SinkState* state = StateOf(hwnd);
	if (state != nullptr)
	{
		AddTooltip(state->tooltip, hwnd, control, TipFor(id));
	}
}

void AddComboItem(HWND hwnd, int id, const wchar_t* text, uint32_t value)
{
	const HWND combo = GetDlgItem(hwnd, id);
	if (combo == nullptr)
	{
		return;
	}
	const LRESULT index = SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text));
	if (index == CB_ERR)
	{
		return;
	}
	SendMessageW(combo, CB_SETITEMDATA, static_cast<WPARAM>(index), static_cast<LPARAM>(value));
}

uint32_t ComboValue(HWND hwnd, int id)
{
	const HWND combo = GetDlgItem(hwnd, id);
	if (combo == nullptr)
	{
		return 0;
	}
	const LRESULT index = SendMessageW(combo, CB_GETCURSEL, 0, 0);
	if (index == CB_ERR)
	{
		return 0;
	}
	const LRESULT value = SendMessageW(combo, CB_GETITEMDATA, static_cast<WPARAM>(index), 0);
	return value == CB_ERR ? 0u : static_cast<uint32_t>(value);
}

void SelectComboValue(HWND hwnd, int id, uint32_t value)
{
	const HWND combo = GetDlgItem(hwnd, id);
	if (combo == nullptr)
	{
		return;
	}
	const LRESULT count = SendMessageW(combo, CB_GETCOUNT, 0, 0);
	for (LRESULT i = 0; i < count; ++i)
	{
		if (SendMessageW(combo, CB_GETITEMDATA, static_cast<WPARAM>(i), 0) == static_cast<LRESULT>(value))
		{
			SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(i), 0);
			return;
		}
	}
	SendMessageW(combo, CB_SETCURSEL, 0, 0);
}

// Selects a stored value that the list may not offer (a bitpool this tool does not list), so
// reading a setting back never silently replaces it with the first item.
void SelectComboValueOrAdd(HWND hwnd, int id, uint32_t value)
{
	const HWND combo = GetDlgItem(hwnd, id);
	if (combo == nullptr)
	{
		return;
	}
	const LRESULT count = SendMessageW(combo, CB_GETCOUNT, 0, 0);
	for (LRESULT i = 0; i < count; ++i)
	{
		if (SendMessageW(combo, CB_GETITEMDATA, static_cast<WPARAM>(i), 0) == static_cast<LRESULT>(value))
		{
			SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(i), 0);
			return;
		}
	}
	AddComboItem(hwnd, id, Format(L"%u", value).c_str(), value);
	SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(count), 0);
}

// The tick box of an owner-drawn check box and the gap after it: the layout sizes the
// control with them and the window paints it with them, so the caption is never cut off.
int CheckSide(int textHeight)
{
	return textHeight - 4;
}
int CheckTextGap(int textHeight)
{
	return textHeight / 2;
}

// The tab of a codec, and the codec of a tab; -1 when the value is not one of them.
int TabOfCodec(uint32_t codec)
{
	switch (codec)
	{
	case Ioctl::kCodecSbc:
		return static_cast<int>(CodecTab::Sbc);
	case Ioctl::kCodecAac:
		return static_cast<int>(CodecTab::Aac);
	case Ioctl::kCodecAptx:
		return static_cast<int>(CodecTab::Aptx);
	case Ioctl::kCodecAptxHd:
		return static_cast<int>(CodecTab::AptxHd);
	case Ioctl::kCodecLdac:
		return static_cast<int>(CodecTab::Ldac);
	case Ioctl::kCodecAptxLl:
		return static_cast<int>(CodecTab::AptxLl);
	default:
		return -1;
	}
}

uint32_t CodecOfTab(int tab)
{
	switch (static_cast<CodecTab>(tab))
	{
	case CodecTab::Sbc:
		return Ioctl::kCodecSbc;
	case CodecTab::Aac:
		return Ioctl::kCodecAac;
	case CodecTab::Aptx:
		return Ioctl::kCodecAptx;
	case CodecTab::AptxHd:
		return Ioctl::kCodecAptxHd;
	case CodecTab::AptxLl:
		return Ioctl::kCodecAptxLl;
	default:
		return Ioctl::kCodecLdac;
	}
}

// The sink-codec bit a codec value stands for, so the drop-down can say which codecs this
// connection's discovery found in the sink's advertisement.
uint32_t SinkCodecBit(uint32_t codec)
{
	switch (codec)
	{
	case Ioctl::kCodecSbc:
		return Ioctl::kSinkCodecSbc;
	case Ioctl::kCodecAac:
		return Ioctl::kSinkCodecAac;
	case Ioctl::kCodecAptx:
		return Ioctl::kSinkCodecAptx;
	case Ioctl::kCodecAptxHd:
		return Ioctl::kSinkCodecAptxHd;
	case Ioctl::kCodecAptxLl:
		return Ioctl::kSinkCodecAptxLl;
	case Ioctl::kCodecLdac:
		return Ioctl::kSinkCodecLdac;
	default:
		return 0;
	}
}

// What a codec entry in the drop-down reads: its caption, marked when the sink's last discovery
// did not list that codec, which is what choosing it would be refused for. Before the first
// discovery the mask is 0 and every entry reads plainly.
constexpr wchar_t kNotAdvertisedText[] = L" (not advertised)";

std::wstring CodecChoiceText(int tab, uint32_t sinkCodecs)
{
	const std::wstring caption = kTabInfo[tab].caption;
	const uint32_t bit = SinkCodecBit(CodecOfTab(tab));
	return sinkCodecs != 0 && bit != 0 && (sinkCodecs & bit) == 0 ? caption + kNotAdvertisedText
																	  : caption;
}

// The codec drop-down: automatic, then every codec the window has settings for, with the ones
// the sink did not advertise marked. Rebuilt rather than relabelled, keeping the selection: the
// item values are the selection's, so a rebuild never changes what Apply would store. Caller has
// updated the sink state the entries are built from.
void BuildCodecChoices(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	const HWND combo = GetDlgItem(hwnd, kCodecCombo);
	if (combo == nullptr)
	{
		return;
	}
	const uint32_t sinkCodecs = state != nullptr ? state->status.sinkCodecs : 0;
	const uint32_t selected = ComboValue(hwnd, kCodecCombo);
	SendMessageW(combo, CB_RESETCONTENT, 0, 0);
	AddComboItem(hwnd, kCodecCombo, kAutomaticText, 0);
	for (int tab = 0; tab < kTabCount; ++tab)
	{
		AddComboItem(hwnd, kCodecCombo, CodecChoiceText(tab, sinkCodecs).c_str(),
					 CodecEntryValue(false, tab));
	}
	SendMessageW(combo, CB_SETCURSEL, selected, 0);
	if (state != nullptr)
	{
		state->codecChoices = sinkCodecs;
	}
}

// The codec the table opens on: the stored choice when one is forced, otherwise the codec the
// stream runs or the last negotiation chose, so the window starts on what is actually in use.
int TabForState(const SinkState& state)
{
	if ((state.preference.flags & Ioctl::kPreferenceForceCodec) != 0)
	{
		const int forced = TabOfCodec(state.preference.codec);
		if (forced >= 0)
		{
			return forced;
		}
	}
	const int running = TabOfCodec(EndpointCodec(state.status));
	return running >= 0 ? running : static_cast<int>(CodecTab::Sbc);
}

// The sample rates one codec can play, in the order the endpoint prefers them, and the channel
// counts it can carry as a mask (1 = mono, 2 = stereo). Every rate the endpoint offers is
// measured against the codec's own limit; SBC's is the one advertisement the status reports per
// codec, so that tab is narrowed to what the sink itself listed.
int TabFormats(int tab, const Ioctl::Status& status, uint32_t* rates, uint32_t& channelMask)
{
	int count = 0;
	channelMask = 3;
	for (uint32_t i = 0; i < Ioctl::kEndpointRateCount; ++i)
	{
		const uint32_t rate = Ioctl::kEndpointRates[i];
		bool plays = false;
		if (static_cast<CodecTab>(tab) == CodecTab::Sbc)
		{
			plays = status.sinkRates == 0 ||
					(status.sinkRates & SbcConfig::AdvertisedRateBit(rate)) != 0;
		}
		else if (static_cast<CodecTab>(tab) == CodecTab::Aac)
		{
			plays = AacConfig::EncoderSupportsRate(rate);
		}
		else if (static_cast<CodecTab>(tab) == CodecTab::Ldac)
		{
			// LDAC runs stereo only, so its 88.2 and 96 kHz fit where the lower rates do.
			plays = Ldac::RateBit(rate) != 0;
			channelMask = 2;
		}
		else
		{
			// aptX and aptX HD are 44.1 and 48 kHz stereo and have no other rate.
			plays = rate == 44100 || rate == 48000;
			channelMask = 2;
		}
		if (plays)
		{
			rates[count++] = rate;
		}
	}
	if (static_cast<CodecTab>(tab) == CodecTab::Sbc && status.sinkChannels != 0)
	{
		channelMask = status.sinkChannels;
	}
	// Worst to best, so the list reads as a ladder rather than following the endpoint's own
	// preference order, which leads with 44.1 kHz because Windows plays the first entry.
	std::sort(rates, rates + count);
	return count;
}

// Builds the lists whose entries depend on the codec and on the link: the sample rates this
// codec can play, and the AAC bitrates one media packet can carry. A value the codec cannot use
// is never offered, so the table only shows what Apply can actually store.
void RebuildTabLists(HWND hwnd)
{
	const SinkState* state = StateOf(hwnd);
	if (state == nullptr)
	{
		return;
	}
	uint32_t rates[8] = {};
	uint32_t channelMask = 3;
	const int count = TabFormats(state->tab, state->status, rates, channelMask);
	SendMessageW(GetDlgItem(hwnd, kFormatCombo), CB_RESETCONTENT, 0, 0);
	AddComboItem(hwnd, kFormatCombo, L"Automatic (every format this codec plays)", 0);
	for (int i = 0; i < count; ++i)
	{
		const uint32_t rate = rates[i];
		if ((channelMask & 1) != 0)
		{
			AddComboItem(hwnd, kFormatCombo, Format(L"%u Hz, 1 ch", rate).c_str(),
						 FormatComboValue(rate, 1));
		}
		if ((channelMask & 2) != 0)
		{
			AddComboItem(hwnd, kFormatCombo, Format(L"%u Hz, 2 ch", rate).c_str(),
						 FormatComboValue(rate, 2));
		}
	}

	SendMessageW(GetDlgItem(hwnd, kBitrateCombo), CB_RESETCONTENT, 0, 0);
	AddComboItem(hwnd, kBitrateCombo, L"Highest the sink accepts", 0);
	for (size_t i = 0; i < AacConfig::kSupportedBitrateCount; ++i)
	{
		const uint32_t bitrate = AacConfig::kSupportedBitrates[i];
		if (state->status.bitrateLimit != 0 && bitrate > state->status.bitrateLimit)
		{
			continue;
		}
		AddComboItem(hwnd, kBitrateCombo, Format(L"%u kbps", bitrate / 1000).c_str(), bitrate);
	}
}

// Shows the stored values in the controls. The sample rate falls back to the automatic entry
// when the pinned format is not one the open codec can play, which is the only line of the
// table whose stored value a codec can rule out.
void SelectPreferenceValues(HWND hwnd)
{
	const SinkState* state = StateOf(hwnd);
	if (state == nullptr)
	{
		return;
	}
	const Ioctl::Preference& preference = state->preference;
	// The format array is indexed by codec value, not tab: the tab order is the window's.
	const int tab = state->tab >= 0 && state->tab < kTabCount ? state->tab : 0;
	const uint32_t codec = CodecOfTab(tab);
	SelectComboValue(hwnd, kBitrateCombo, preference.aacBitrate);
	SelectComboValue(hwnd, kBlocksCombo, preference.sbcBlocks);
	SelectComboValue(hwnd, kSubbandsCombo, preference.sbcSubbands);
	SelectComboValue(hwnd, kAllocationCombo, preference.sbcAllocation);
	SelectComboValueOrAdd(hwnd, kBitpoolCombo, preference.sbcBitpool);
	// The lead and the grace are the open codec's own entries, like its sample rate.
	SelectComboValueOrAdd(hwnd, kPacingLeadCombo, preference.prerollMs[codec]);
	SelectComboValueOrAdd(hwnd, kPauseGraceCombo, preference.pauseGraceMs[codec]);
	SelectComboValueOrAdd(hwnd, kSbcFramesCombo, preference.sbcFramesPerPacket);
	SelectComboValue(hwnd, kLdacQualityCombo, preference.ldacQuality);
	SelectComboValueOrAdd(hwnd, kAptxHdDepthCombo, preference.aptxHdBitDepth);
	SelectComboValue(hwnd, kFormatCombo,
					 FormatComboValue(state->endpointFormat.sampleRate[codec],
									  state->endpointFormat.channels[codec]));
}

// Shows one codec's table. The tabs only say what the pane shows: the codec the sink runs is
// the drop-down's business, so looking at AAC's settings never forces AAC.
void ShowCodecTable(HWND hwnd, int tab)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr || tab < 0 || tab >= kTabCount)
	{
		return;
	}
	state->tab = tab;
	const HWND tabs = GetDlgItem(hwnd, kCodecTabs);
	if (tabs != nullptr)
	{
		SendMessageW(tabs, TCM_SETCURSEL, static_cast<WPARAM>(tab), 0);
		// The strip's shared bottom row lies outside the item rectangles the control
		// invalidates on a selection change. Without this, the row cleared under the
		// previous tab stays cleared after another tab opens.
		InvalidateRect(tabs, nullptr, TRUE);
	}
	RebuildTabLists(hwnd);
	SelectPreferenceValues(hwnd);
	ApplyLayout(hwnd);
	// The body's rows are replaced, so the whole client area is repainted.
	InvalidateRect(hwnd, nullptr, TRUE);
}

// Sizes and places every control from the strings it holds. The window has no scroll bar of
// its own: it is made as large as its contents need, and the session panel - the one part
// whose length the driver decides - scrolls itself for the rows that do not fit.
void ApplyLayout(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr)
	{
		return;
	}
	const HFONT font = state->font != nullptr ? state->font
											 : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
	const HDC dc = CreateCompatibleDC(nullptr);
	const HGDIOBJ previous = font != nullptr ? SelectObject(dc, font) : nullptr;
	TEXTMETRICW metrics = {};
	GetTextMetricsW(dc, &metrics);
	const int textHeight = metrics.tmHeight > 0 ? metrics.tmHeight : 16;
	const int gap = textHeight / 2 + 2;
	const int margin = gap;
	// Room between the settings pane's frame and the rows it holds. The session pane has none:
	// its panel reaches the frame so its rows run the full width of the pane.
	const int inset = gap;
	const int rowHeight = textHeight + 10;
	const int arrow = GetSystemMetrics(SM_CXVSCROLL) + 6;

	// Each column is as wide as its widest label plus its widest combo content. The other
	// codecs' rows count too, so the columns do not move when another tab is opened.
	int labelWidth[2] = {0, 0};
	int fieldWidth[2] = {0, 0};
	for (const Field& field : Fields)
	{
		wchar_t text[256] = {};
		GetWindowTextW(field.label, text, ARRAYSIZE(text));
		labelWidth[field.column] = MaxOf(labelWidth[field.column], TextWidth(dc, text));
		// The widest entry the list can hold, not the entries it holds now: measuring the live
		// list would size the column to the open codec's own rates.
		const wchar_t* widest = WidestFieldText(GetDlgCtrlID(field.control));
		const int content =
				widest != nullptr ? TextWidth(dc, widest) : ComboContentWidth(dc, field.control);
		fieldWidth[field.column] = MaxOf(fieldWidth[field.column], content + arrow);
	}
	const int columnGap = gap * 3;
	const int columnWidth[2] = {labelWidth[0] + gap + fieldWidth[0], labelWidth[1] + gap + fieldWidth[1]};
	const int contentWidth = columnWidth[0] + columnGap + columnWidth[1];

	// The header row: the sink picker and the three buttons.
	const int sinkLabelWidth = TextWidth(dc, kSinkText);
	const int sinkComboWidth = TextWidth(dc, kSinkPickerText) + arrow;
	const int refreshWidth = TextWidth(dc, kRefreshText) + gap * 2;
	const int copyWidth = TextWidth(dc, kCopyText) + gap * 2;
	const int detailsWidth =
			CheckSide(textHeight) + CheckTextGap(textHeight) + TextWidth(dc, kDetailsText) + 4;
	const int headerWidth = margin + sinkLabelWidth + gap + sinkComboWidth + gap + refreshWidth + gap +
							copyWidth + gap + detailsWidth + margin;

	// The bottom row holds the driver switch and Apply, and the message above them keeps the whole
	// width, so the switch cannot squeeze the outcome of the last action out of view. The three
	// buttons share the row, so the widest of them sets the least the window can be.
	const int applyWidth = TextWidth(dc, kApplyText) + gap * 4;
	const int applyHeight = rowHeight + 4;
	const int driverWidth = MaxOf(MaxOf(TextWidth(dc, kUseWindowsText), TextWidth(dc, kUseOpenA2dpText)),
								  TextWidth(dc, kFinishSwitchText)) + gap * 4;
	const int restoreWidth = TextWidth(dc, kRestoreText) + gap * 4;
	const int buttonMinWidth = MaxOf(applyWidth, MaxOf(driverWidth, restoreWidth));
	const int bottomWidth = margin * 2 + gap * 2 + buttonMinWidth * 3;

	// The codec choice is a drop-down above the pane, as wide as its widest entry, and the pane's
	// own tabs have to fit side by side.
	const int codecLabelWidth = TextWidth(dc, kCodecText);
	int codecWidth = TextWidth(dc, kAutomaticText);
	int stripWidth = 0;
	for (int tab = 0; tab < kTabCount; ++tab)
	{
		// The drop-down can show a caption with the "not advertised" mark, which is wider.
		const std::wstring choice = std::wstring(kTabInfo[tab].caption) + kNotAdvertisedText;
		codecWidth = MaxOf(codecWidth, TextWidth(dc, choice.c_str()));
		stripWidth += TextWidth(dc, kTabInfo[tab].caption) + gap * 3;
	}
	const int codecComboMinWidth = codecWidth + arrow;
	// The codec row fills the pane: its label, the drop-down, and a reset button as wide as one of
	// the buttons under it. That button is a third of the row, so the window has to be wide enough
	// for the drop-down's widest entry beside it.
	const int selectorWidth =
			margin * 2 + gap * 2 + (3 * (codecComboMinWidth + codecLabelWidth) + 1) / 2;

	int width = contentWidth + (margin + inset) * 2;
	if (headerWidth > width)
	{
		width = headerWidth;
	}
	if (bottomWidth > width)
	{
		width = bottomWidth;
	}
	if (selectorWidth > width)
	{
		width = selectorWidth;
	}
	if (stripWidth + margin * 2 > width)
	{
		width = stripWidth + margin * 2;
	}
	// The width only grows: a transient measurement must not move the window the user placed.
	if (width < state->laidOutWidth)
	{
		width = state->laidOutWidth;
	}
	else
	{
		state->laidOutWidth = width;
	}
	const int groupLeft = margin;
	const int groupWidth = width - margin * 2;
	const int innerLeft = groupLeft + inset;
	// The codec row fills the pane end to end: the drop-down takes what its label and the reset
	// button leave, and the button is exactly the width of one button in the row at the bottom.
	const int rowButtonWidth = (width - margin * 2 - gap * 2) / 3;
	const int resetWidth = rowButtonWidth;
	const int resetLeft = width - margin - resetWidth;
	const int codecComboWidth = resetLeft - gap - (margin + codecLabelWidth + gap);

	// The tab control's own height comes from its first item, so a larger system font or a
	// longer caption cannot cut the tabs off; the body frame starts under it.
	const HWND tabs = GetDlgItem(hwnd, kCodecTabs);
	RECT tabItem = {0, 0, 0, 0};
	int tabHeight = textHeight + gap * 2;
	if (tabs != nullptr && SendMessageW(tabs, TCM_GETITEMCOUNT, 0, 0) > 0 &&
		SendMessageW(tabs, TCM_GETITEMRECT, 0, reinterpret_cast<LPARAM>(&tabItem)) != FALSE)
	{
		// The item plus the row the shared line is drawn in: the strip's bottom row is the table
		// body's top edge, which is what makes the open tab part of its pane.
		tabHeight = (tabItem.bottom - tabItem.top) + 3;
	}

	// The body is as tall as the longest codec's table, so choosing another codec never
	// moves the window the user placed.
	int rows = 1;
	for (int tab = 0; tab < kTabCount; ++tab)
	{
		int tabRows = 1;
		for (const Field& field : Fields)
		{
			if ((field.tab == tab || field.tab == kAllTabs) && field.row + 1 > tabRows)
			{
				tabRows = field.row + 1;
			}
		}
		rows = MaxOf(rows, tabRows);
	}
	// The outcome of the last action is a line of its own above the buttons: beside them it was
	// cut to a few words, which is no use when it is the reason a setting did not apply. It wraps
	// rather than ending in an ellipsis, so the window is as tall as the sentence is long.
	const int messageHeight = MaxOf(TextHeight(dc, state->message.c_str(), width - margin * 2), textHeight);
	const int bottomHeight = messageHeight + gap + applyHeight;

	// The session panel takes as many rows as the screen can show and scrolls for the rest.
	const int statusRowHeight = MaxOf(StatusViewRowHeight(hwnd, kStatusList), 1);
	const int bodyHeight = inset + rows * rowHeight + gap;
	int fixedHeight = margin + rowHeight + gap + bottomHeight + margin;
	fixedHeight += rowHeight + gap + tabHeight + bodyHeight + gap;
	// The border and the title bar count too, or the window as a whole would hang off the
	// screen even though its client area fits.
	RECT frame = {0, 0, 100, 100};
	AdjustWindowRectEx(&frame, kWindowStyle, FALSE, 0);
	const int frameHeight = (frame.bottom - frame.top) - 100;
	const int available = WorkAreaHeight(hwnd) - frameHeight - fixedHeight - 24;
	int panelRows = available / statusRowHeight;
	if (panelRows > kMaxPanelRows)
	{
		panelRows = kMaxPanelRows;
	}
	if (panelRows < kMinPanelRows)
	{
		panelRows = kMinPanelRows;
	}
	const int panelHeight = panelRows * statusRowHeight;

	const int headerTop = margin;
	// The session frame keeps the same gap under the header row as every row below it, so the
	// pane reads as the next line of the form rather than a block of its own.
	const int sessionTop = headerTop + rowHeight + gap;
	// The panel reaches the frame's bottom line, so the last row ends where the pane does and
	// no empty band is left under it; the one extra pixel is the frame's own border.
	const int sessionHeight = panelHeight + 2;
	const int codecTop = sessionTop + sessionHeight + gap;
	const int bodyTop = codecTop + rowHeight + gap + tabHeight;
	// The control keeps a margin of its own above its tabs, which would make the space under the
	// codec choice read wider than the one above it. The strip is placed as high as that margin -
	// the tabs themselves start one gap under the row - and keeps its bottom on the body's frame.
	const int tabTopMargin = MaxOf(tabItem.top, 0);
	const int stripTop = bodyTop - tabHeight - tabTopMargin;
	const int stripHeight = tabHeight + tabTopMargin;
	const int bottomTop = bodyTop + bodyHeight + gap;
	// The height only grows for the same reason as the width.
	const int height = MaxOf(bottomTop + bottomHeight + margin, state->laidOutHeight);
	state->laidOutHeight = height;

	// Header row, with the sink picker filling the space the buttons leave.
	Place(state->sinkLabel, margin, headerTop + (rowHeight - textHeight) / 2, sinkLabelWidth, textHeight);
	const int detailsLeft = width - margin - detailsWidth;
	const int copyLeft = detailsLeft - gap - copyWidth;
	const int refreshLeft = copyLeft - gap - refreshWidth;
	const int sinkLeft = margin + sinkLabelWidth + gap;
	const HWND sinkCombo = GetDlgItem(hwnd, kSinkCombo);
	Place(sinkCombo, sinkLeft, headerTop, refreshLeft - gap - sinkLeft, kComboListHeight);
	// A drop-down combo is only as tall as its closed field, whatever height it is given, so
	// the controls beside it are given the height it settled at instead of a guessed one.
	RECT comboRect = {};
	const int controlHeight = GetWindowRect(sinkCombo, &comboRect) != FALSE && comboRect.bottom > comboRect.top
								  ? static_cast<int>(comboRect.bottom - comboRect.top)
								  : rowHeight;
	Place(GetDlgItem(hwnd, kDetailsCheck), detailsLeft, headerTop, detailsWidth, controlHeight);
	Place(GetDlgItem(hwnd, kCopyButton), copyLeft, headerTop, copyWidth, controlHeight);
	Place(GetDlgItem(hwnd, kRefreshButton), refreshLeft, headerTop, refreshWidth, controlHeight);

	// The session frame and the settings frame. The window draws them, so only the rectangles
	// are kept here; neither has a caption - the session is the pane above the choice, and the
	// settings pane is headed by its tab strip.
	state->groups.clear();
	state->groups.push_back(
			{groupLeft, sessionTop, groupLeft + groupWidth, sessionTop + sessionHeight, std::wstring()});
	// The settings pane has no caption of its own: the tab strip on its top edge is its head, so
	// the open tab reads as the head of the table under it.
	state->groups.push_back(
			{groupLeft, bodyTop - 1, groupLeft + groupWidth, bodyTop + bodyHeight, std::wstring()});
	// The panel reaches the frame's own edge, so its section bands and rows run the full width of
	// the pane they belong to instead of stopping at the table body's border.
	Place(state->sessionPanel, groupLeft + 1, sessionTop + 1, groupWidth - 2, panelHeight);

	// The codec choice, above the pane whose tabs are only what is being looked at; the pane
	// below it is the window's, which keeps its own frame and the palette's colours, and the tab
	// strip sits on that frame's top edge. Its label lines up with the sink row's.
	Place(state->codecLabel, margin, codecTop + (rowHeight - textHeight) / 2, codecLabelWidth,
		  textHeight);
	Place(GetDlgItem(hwnd, kCodecCombo), margin + codecLabelWidth + gap, codecTop, codecComboWidth,
		  kComboListHeight);
	// As tall as the drop-down beside it, so the two read as one row.
	Place(GetDlgItem(hwnd, kResetCountersButton), resetLeft, codecTop, resetWidth, controlHeight);
	if (tabs != nullptr)
	{
		// The strip spans the pane it heads, from the pane's own left edge: its first tab is flush
		// with the frame, and the opened tab's fill runs into the table under it. The rows keep
		// their inset, which leaves the tab text over the labels below.
		Place(tabs, groupLeft, stripTop, groupWidth, stripHeight);
	}

	// The top of the body is the same on every codec; the rows below it belong to the shown
	// codec, so the other codecs' controls are hidden rather than destroyed - their stored
	// values keep.
	const int contentTop = bodyTop + inset;
	// LL has no pacing lead setting, so its tab hides that row. The pause grace on the other
	// shared row stays, so the table does not move.
	const bool fixedLead = state->tab == static_cast<int>(CodecTab::AptxLl);
	const HWND pacingLead = GetDlgItem(hwnd, kPacingLeadCombo);
	for (const Field& field : Fields)
	{
		const bool visible = (field.tab == kAllTabs || field.tab == state->tab) &&
			!(fixedLead && field.control == pacingLead);
		ShowWindow(field.label, visible ? SW_SHOW : SW_HIDE);
		ShowWindow(field.control, visible ? SW_SHOW : SW_HIDE);
		if (!visible)
		{
			continue;
		}
		const int top = contentTop + field.row * rowHeight;
		const int left = innerLeft + (field.column == 0 ? 0 : columnWidth[0] + columnGap);
		Place(field.label, left, top + (rowHeight - textHeight) / 2, labelWidth[field.column], textHeight);
		Place(field.control, left + labelWidth[field.column] + gap, top, fieldWidth[field.column],
			  kComboListHeight);
	}
	if (state->switchOverlay != nullptr)
	{
		Place(state->switchOverlay, 0, 0, width, height);
		PlaceSwitchBar(state->switchProgress, width, height);
	}

	// The message keeps the whole width above the buttons, so a refusal reads in full; the buttons
	// share the width below it, one third each, so the row ends where the panes above do.
	Place(GetDlgItem(hwnd, kMessageLabel), margin, bottomTop, width - margin * 2, messageHeight);
	const int buttonsTop = bottomTop + messageHeight + gap;
	const int buttonWidth = rowButtonWidth;
	const int driverLeft = margin + buttonWidth + gap;
	const int applyLeft = driverLeft + buttonWidth + gap;
	Place(GetDlgItem(hwnd, kRestoreButton), margin, buttonsTop, buttonWidth, applyHeight);
	Place(GetDlgItem(hwnd, kDriverButton), driverLeft, buttonsTop, buttonWidth, applyHeight);
	// The last one takes the pixels the division leaves, so the row reaches the right edge.
	Place(GetDlgItem(hwnd, kApplyButton), applyLeft, buttonsTop, width - margin - applyLeft,
		  applyHeight);

	if (dc != nullptr)
	{
		if (previous != nullptr)
		{
			SelectObject(dc, previous);
		}
		DeleteDC(dc);
	}

	RECT rect = {0, 0, width, height};
	AdjustWindowRectEx(&rect, kWindowStyle, FALSE, 0);
	const int windowWidth = rect.right - rect.left;
	const int windowHeight = rect.bottom - rect.top;
	// The same strings measured again - every status tick used to do it - are the common case:
	// the window is already the size the layout asks for, so nothing is placed.
	RECT current = {};
	GetWindowRect(hwnd, &current);
	if (current.right - current.left == windowWidth && current.bottom - current.top == windowHeight)
	{
		return;
	}
	// A new size keeps the corner the window has: a longer message must not move it under the
	// pointer that just clicked the button which produced it.
	SetWindowPos(hwnd, nullptr, current.left, current.top, windowWidth, windowHeight,
				 SWP_NOZORDER | SWP_NOACTIVATE);
	if (state->placed)
	{
		return;
	}
	state->placed = true;
	// The size is known only now, so the window is centered here rather than left where the
	// default placement put it - which can hang off the bottom of a short screen.
	MONITORINFO monitor = {};
	monitor.cbSize = sizeof(monitor);
	if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &monitor) != FALSE)
	{
		const int left = monitor.rcWork.left +
						 MaxOf(0, (monitor.rcWork.right - monitor.rcWork.left - windowWidth) / 2);
		const int top = monitor.rcWork.top +
						MaxOf(0, (monitor.rcWork.bottom - monitor.rcWork.top - windowHeight) / 2);
		SetWindowPos(hwnd, nullptr, left, top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
	}
}

constexpr UINT_PTR kTabSubclassId = 1;
constexpr UINT_PTR kSwitchOverlaySubclassId = 2;
constexpr UINT_PTR kSinkListSubclassId = 3;

// The sink list cuts an item to the combo's width. When the item under the pointer does not
// fit, the same text is shown in the shared tooltip, so a long name is still readable there.
void SetSinkItemTip(HWND frame, SinkState* state, const std::wstring& text, POINT screen)
{
	if (state == nullptr || state->tooltip == nullptr)
	{
		return;
	}
	state->sinkItemTip = text;
	TTTOOLINFOW tool = {};
	tool.cbSize = sizeof(tool);
	tool.uFlags = TTF_TRACK | TTF_ABSOLUTE;
	tool.hwnd = frame;
	tool.uId = kSinkItemTipId;
	tool.lpszText = const_cast<LPWSTR>(state->sinkItemTip.c_str());
	SendMessageW(state->tooltip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&tool));
	SendMessageW(state->tooltip, TTM_TRACKPOSITION, 0, MAKELPARAM(screen.x, screen.y));
	SendMessageW(state->tooltip, TTM_TRACKACTIVATE, TRUE, reinterpret_cast<LPARAM>(&tool));
}

void HideSinkItemTip(HWND frame, SinkState* state)
{
	if (state == nullptr || state->tooltip == nullptr || state->sinkItemTipIndex < 0)
	{
		return;
	}
	TTTOOLINFOW tool = {};
	tool.cbSize = sizeof(tool);
	tool.uFlags = TTF_TRACK | TTF_ABSOLUTE;
	tool.hwnd = frame;
	tool.uId = kSinkItemTipId;
	SendMessageW(state->tooltip, TTM_TRACKACTIVATE, FALSE, reinterpret_cast<LPARAM>(&tool));
	state->sinkItemTipIndex = -1;
}

// The list part of a drop-down combo is a list box of its own, so the item under the pointer,
// and the width it needs, come from that window rather than from the closed field.
LRESULT CALLBACK SinkListSubclass(HWND list, UINT message, WPARAM wParam, LPARAM lParam,
								   UINT_PTR id, DWORD_PTR reference)
{
	UNREFERENCED_PARAMETER(id);
	const HWND frame = reinterpret_cast<HWND>(reference);
	SinkState* state = StateOf(frame);
	switch (message)
	{
	case WM_MOUSEMOVE:
	{
		if (state == nullptr)
		{
			break;
		}
		const POINT point = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
		const LRESULT hit = SendMessageW(list, LB_ITEMFROMPOINT, 0, MAKELPARAM(point.x, point.y));
		if (HIWORD(hit) != 0)
		{
			HideSinkItemTip(frame, state);
			break;
		}
		const int index = static_cast<int>(LOWORD(hit));
		if (index == state->sinkItemTipIndex)
		{
			break;
		}
		const LRESULT length = SendMessageW(list, LB_GETTEXTLEN, static_cast<WPARAM>(index), 0);
		if (length <= 0)
		{
			HideSinkItemTip(frame, state);
			break;
		}
		std::wstring text(static_cast<size_t>(length), L'\0');
		SendMessageW(list, LB_GETTEXT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(text.data()));
		const HDC dc = GetDC(list);
		const HFONT font = state->font != nullptr
				? state->font
				: reinterpret_cast<HFONT>(SendMessageW(list, WM_GETFONT, 0, 0));
		const HGDIOBJ previous = font != nullptr ? SelectObject(dc, font) : nullptr;
		const int width = TextWidth(dc, text.c_str());
		if (previous != nullptr)
		{
			SelectObject(dc, previous);
		}
		ReleaseDC(list, dc);
		RECT client = {};
		GetClientRect(list, &client);
		if (width <= client.right - client.left - 4)
		{
			HideSinkItemTip(frame, state);
			break;
		}
		// One leave notification is enough however far the pointer travels over the item.
		if (state->sinkItemTipIndex < 0)
		{
			TRACKMOUSEEVENT track = {sizeof(track), TME_LEAVE, list, 0};
			TrackMouseEvent(&track);
		}
		state->sinkItemTipIndex = index;
		POINT screen = point;
		ClientToScreen(list, &screen);
		screen.x += 16;
		screen.y += 20;
		SetSinkItemTip(frame, state, text, screen);
		break;
	}
	case WM_MOUSELEAVE:
	case WM_LBUTTONDOWN:
	case WM_KILLFOCUS:
	case WM_MOUSEWHEEL:
	case WM_KEYDOWN:
		HideSinkItemTip(frame, state);
		break;
	case WM_SHOWWINDOW:
		if (wParam == FALSE)
		{
			HideSinkItemTip(frame, state);
		}
		break;
	case WM_NCDESTROY:
		HideSinkItemTip(frame, state);
		RemoveWindowSubclass(list, SinkListSubclass, kSinkListSubclassId);
		break;
	default:
		break;
	}
	return DefSubclassProc(list, message, wParam, lParam);
}

// The tab strip heads the table, and the tab control has no dark part on this Windows: themed
// or not, it paints its items and the strip around them light. So the strip is painted from the
// palette here - the open tab in the window's own background, so it reads as part of the table
// below it, the others on the section colour - while the control keeps the items, the selection
// and the keyboard, which is what makes it a tab control and not a picture of one.
void PaintCodecTabs(HWND tab)
{
	PAINTSTRUCT paint = {};
	const HDC dc = BeginPaint(tab, &paint);
	RECT client = {};
	GetClientRect(tab, &client);
	FillRect(dc, &client, BackgroundBrush());
	if (dc != nullptr)
	{
		const Colors& colors = ThemeColors();
		const HFONT font = reinterpret_cast<HFONT>(SendMessageW(tab, WM_GETFONT, 0, 0));
		const HGDIOBJ previousFont = font != nullptr ? SelectObject(dc, font) : nullptr;
		const HPEN pen = CreatePen(PS_SOLID, 1, colors.border);
		const HGDIOBJ previousPen = SelectObject(dc, pen);
		const LRESULT selected = SendMessageW(tab, TCM_GETCURSEL, 0, 0);
		const int count = static_cast<int>(SendMessageW(tab, TCM_GETITEMCOUNT, 0, 0));
		RECT openTab = {0, 0, 0, 0};
		for (int index = 0; index < count; ++index)
		{
			RECT item = {};
			if (SendMessageW(tab, TCM_GETITEMRECT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(&item)) == FALSE)
			{
				continue;
			}
			// The control keeps a margin between its own edge and the first tab, which left the strip
			// a few pixels short of the pane's left border; the first tab is drawn from the strip's
			// edge so its border and the pane's are one line.
			if (index == 0)
			{
				item.left = client.left;
			}
			const bool open = index == selected;
			// The strip's bottom row is the shared line, so every face runs down to it: the open
			// tab carries the window's own background and joins the table under it, a closed tab
			// sits on the section colour with that one line beneath it.
			RECT face = item;
			face.bottom = client.bottom;
			if (open)
			{
				openTab = face;
			}
			SetDCBrushColor(dc, open ? colors.background : colors.section);
			FillRect(dc, &face, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));

			// A tab draws its left and top edges only: the neighbour's left edge is the separator
			// between them, so a right edge as well would make every boundary two pixels wide.
			// The last tab has nothing after it and draws its right edge.
			const int bottom = client.bottom - 1;
			MoveToEx(dc, item.left, bottom, nullptr);
			LineTo(dc, item.left, item.top);
			LineTo(dc, item.right - 1, item.top);
			if (index + 1 == count)
			{
				LineTo(dc, item.right - 1, bottom);
			}

			wchar_t text[64] = {};
			TCITEMW info = {};
			info.mask = TCIF_TEXT;
			info.pszText = text;
			info.cchTextMax = ARRAYSIZE(text);
			SendMessageW(tab, TCM_GETITEMW, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(&info));
			SetBkMode(dc, TRANSPARENT);
			SetTextColor(dc, open ? colors.text : colors.muted);
			// The face runs below the item rect to the shared line, so centering in the face
			// rather than the item keeps the caption in the middle of what is drawn.
			RECT label = face;
			label.left += 6;
			label.right -= 6;
			DrawTextW(dc, text, -1, &label, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
		}

		// The line the table body's top edge continues. Draw it first, then clear the open tab's
		// bottom row in its own colour: the one tab that joins the table must have no border
		// pixel under it, whichever tab it is. On the tabs after the first the left pixel stays,
		// because it is the separator from the previous tab; on the first tab it is the pane's
		// own edge, and leaving it makes the line look like it continues under SBC.
		const int line = client.bottom - 1;
		RECT border = {client.left, line, client.right, line + 1};
		SetDCBrushColor(dc, colors.border);
		FillRect(dc, &border, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
		const int gapLeft = selected == 0 ? openTab.left : openTab.left + 1;
		if (openTab.right > gapLeft)
		{
			RECT gap = {gapLeft, line, openTab.right, line + 1};
			SetDCBrushColor(dc, colors.background);
			FillRect(dc, &gap, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
		}

		SelectObject(dc, previousPen);
		DeleteObject(pen);
		if (previousFont != nullptr)
		{
			SelectObject(dc, previousFont);
		}
	}
	EndPaint(tab, &paint);
}

// The strip's painting is this window's; everything else - clicks, the keyboard, the selection
// a TCM_SETCURSEL moves - stays the control's.
LRESULT CALLBACK TabSubclass(HWND tab, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR id,
							 DWORD_PTR reference)
{
	UNREFERENCED_PARAMETER(wParam);
	UNREFERENCED_PARAMETER(lParam);
	UNREFERENCED_PARAMETER(id);
	UNREFERENCED_PARAMETER(reference);
	switch (message)
	{
	case WM_PAINT:
		PaintCodecTabs(tab);
		return 0;
	case WM_ERASEBKGND:
		return 1; // the paint fills every pixel
	case WM_NCDESTROY:
		RemoveWindowSubclass(tab, TabSubclass, kTabSubclassId);
		break;
	default:
		break;
	}
	return DefSubclassProc(tab, message, wParam, lParam);
}

// The switch overlay covers the client while the blocking driver install runs; its own cursor
// says the window is working even though the controls under it are disabled.
LRESULT CALLBACK SwitchOverlaySubclass(HWND overlay, UINT message, WPARAM wParam, LPARAM lParam,
									   UINT_PTR id, DWORD_PTR reference)
{
	UNREFERENCED_PARAMETER(lParam);
	UNREFERENCED_PARAMETER(reference);
	if (message == WM_SETCURSOR)
	{
		SetCursor(LoadCursorW(nullptr, IDC_WAIT));
		return TRUE;
	}
	if (message == WM_ERASEBKGND)
	{
		RECT client = {};
		GetClientRect(overlay, &client);
		FillRect(reinterpret_cast<HDC>(wParam), &client, BackgroundBrush());
		return 1;
	}
	if (message == WM_NCDESTROY)
	{
		RemoveWindowSubclass(overlay, SwitchOverlaySubclass, id);
	}
	return DefSubclassProc(overlay, message, wParam, lParam);
}

// Creates every control with a placeholder rect; ApplyLayout gives them their real ones, so
// the geometry comes from the measured strings and not from coordinates typed by hand.
void CreateControls(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	const HFONT font = state != nullptr && state->font != nullptr
						   ? state->font
						   : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
	Fields.clear();
	// The fields' tooltips come from one window, which has to exist before the fields do.
	EnsureTooltip(hwnd, state);

	if (state != nullptr)
	{
		state->sinkLabel = CreateChild(hwnd, L"STATIC", kSinkText, SS_LEFT, 0, 0, 10, 10, 0, font);
	}
	const HWND sinkCombo = CreateChild(hwnd, L"COMBOBOX", L"",
									  CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, 0, 10, kComboListHeight,
									  kSinkCombo, font);
	if (state != nullptr)
	{
		AddTooltip(state->tooltip, hwnd, sinkCombo, TipFor(kSinkCombo));
		COMBOBOXINFO info = {sizeof(info)};
		if (GetComboBoxInfo(sinkCombo, &info) && info.hwndList != nullptr)
		{
			SetWindowSubclass(info.hwndList, SinkListSubclass, kSinkListSubclassId,
							  reinterpret_cast<DWORD_PTR>(hwnd));
		}
	}
	CreateChild(hwnd, L"BUTTON", kRefreshText, BS_PUSHBUTTON | WS_TABSTOP, 0, 0, 10, 10, kRefreshButton,
				font);
	// The clipboard text is the report itself, so it can be pasted next to a CLI paste.
	CreateChild(hwnd, L"BUTTON", kCopyText, BS_PUSHBUTTON | WS_TABSTOP, 0, 0, 10, 10, kCopyButton, font);
	CreateChild(hwnd, L"BUTTON", kDetailsText, BS_AUTOCHECKBOX | WS_TABSTOP, 0, 0, 10, 10, kDetailsCheck,
				font);

	// The codec choice: automatic, or one of the five. The tab strip on the settings pane is a
	// separate thing - it only says which settings are being looked at.
	if (state != nullptr)
	{
		state->codecLabel = CreateChild(hwnd, L"STATIC", kCodecText, SS_LEFT, 0, 0, 10, 10, 0, font);
	}
	const HWND codecCombo = CreateChild(hwnd, L"COMBOBOX", L"",
									  CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, 0, 10, kComboListHeight,
									  kCodecCombo, font);
	BuildCodecChoices(hwnd);
	if (state != nullptr)
	{
		AddTooltip(state->tooltip, hwnd, codecCombo, TipFor(kCodecCombo));
	}
	// It clears the counters the report shows and nothing else, so it sits beside the choice
	// rather than with the buttons that change the stream.
	CreateChild(hwnd, L"BUTTON", kResetCountersText, BS_PUSHBUTTON | WS_TABSTOP, 0, 0, 10, 10,
				kResetCountersButton, font);
	EnableWindow(GetDlgItem(hwnd, kResetCountersButton), FALSE);

	// The settings pane's tab strip: one tab per codec, all of them always there, so any
	// codec's settings can be read without choosing that codec for the sink. The control owns
	// the items, the selection and the keyboard; only the strip's colours are the window's.
	const HWND tabs = CreateWindowExW(0, WC_TABCONTROLW, L"",
									  WS_CHILD | WS_VISIBLE | WS_TABSTOP | TCS_HOTTRACK, 0, 0, 10, 10, hwnd,
									  reinterpret_cast<HMENU>(static_cast<INT_PTR>(kCodecTabs)),
									  GetModuleHandleW(nullptr), nullptr);
	if (tabs != nullptr)
	{
		if (font != nullptr)
		{
			SendMessageW(tabs, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
		}
		for (int tab = 0; tab < kTabCount; ++tab)
		{
			TCITEMW item = {};
			item.mask = TCIF_TEXT;
			item.pszText = const_cast<LPWSTR>(kTabInfo[tab].caption);
			SendMessageW(tabs, TCM_INSERTITEMW, static_cast<WPARAM>(tab), reinterpret_cast<LPARAM>(&item));
		}
		SendMessageW(tabs, TCM_SETCURSEL, 0, 0);
		SetWindowSubclass(tabs, TabSubclass, kTabSubclassId, 0);
	}
	CreateStatusView(hwnd, kStatusList, 0, 0, 10, 10, font);
	if (state != nullptr)
	{
		state->sessionPanel = GetDlgItem(hwnd, kStatusList);
	}

	// The top of every table: the open codec's format, pause grace and pacing lead. The values
	// change with the tab; the rows below belong to the shown codec alone, so a box is only
	// offered where it changes something.
	CreateField(hwnd, L"Sample rate", kFormatCombo, kAllTabs, 0, 0, font);
	CreateField(hwnd, L"Pause grace", kPauseGraceCombo, kAllTabs, 1, 0, font);
	CreateField(hwnd, L"Pacing lead", kPacingLeadCombo, kAllTabs, 1, 1, font);
	CreateField(hwnd, L"Bitpool", kBitpoolCombo, static_cast<int>(CodecTab::Sbc), 0, 1, font);
	CreateField(hwnd, L"Subbands", kSubbandsCombo, static_cast<int>(CodecTab::Sbc), 0, 2, font);
	CreateField(hwnd, L"Allocation", kAllocationCombo, static_cast<int>(CodecTab::Sbc), 1, 2, font);
	CreateField(hwnd, L"Frames per packet", kSbcFramesCombo, static_cast<int>(CodecTab::Sbc), 0, 3, font);
	CreateField(hwnd, L"Blocks", kBlocksCombo, static_cast<int>(CodecTab::Sbc), 1, 3, font);
	CreateField(hwnd, L"Bitrate", kBitrateCombo, static_cast<int>(CodecTab::Aac), 0, 1, font);
	CreateField(hwnd, L"Quality", kLdacQualityCombo, static_cast<int>(CodecTab::Ldac), 0, 1, font);
	CreateField(hwnd, L"Input depth", kAptxHdDepthCombo, static_cast<int>(CodecTab::AptxHd), 0, 1, font);

	CreateChild(hwnd, L"BUTTON", kApplyText, BS_PUSHBUTTON | WS_TABSTOP, 0, 0, 10, 10, kApplyButton, font);
	CreateChild(hwnd, L"BUTTON", kUseOpenA2dpText, BS_PUSHBUTTON | WS_TABSTOP, 0, 0, 10, 10, kDriverButton,
				font);
	// The way back: the same two IOCTLs `OpenA2dpCtl reset` sends, so a setting that turned out
	// worse than expected is undone from the window it was made in.
	CreateChild(hwnd, L"BUTTON", kRestoreText, BS_PUSHBUTTON | WS_TABSTOP, 0, 0, 10, 10, kRestoreButton,
				font);
	// Wrapped, not cut: a long sentence makes the window taller instead of ending in an ellipsis.
	CreateChild(hwnd, L"STATIC", L"", SS_LEFT, 0, 0, 10, 10, kMessageLabel, font);
	if (state != nullptr)
	{
		state->switchOverlay = CreateChild(hwnd, L"STATIC", L"",
				SS_CENTER | SS_CENTERIMAGE | SS_NOPREFIX, 0, 0, 10, 10, kSwitchOverlay, font);
		if (state->switchOverlay != nullptr)
		{
			ShowWindow(state->switchOverlay, SW_HIDE);
			SetWindowSubclass(state->switchOverlay, SwitchOverlaySubclass, kSwitchOverlaySubclassId, 0);
			// The wait has no percentage to show, so it is a marquee bar: the control keeps the
			// track moving on its own, and the window only has to keep painting.
			state->switchProgress = CreateChild(state->switchOverlay, PROGRESS_CLASSW, L"",
												PBS_MARQUEE, 0, 0, 10, 10, 0, font);
			if (state->switchProgress != nullptr)
			{
				ShowWindow(state->switchProgress, SW_HIDE);
			}
		}
	}
	EnableWindow(GetDlgItem(hwnd, kDriverButton), FALSE);

	// The sample rate and AAC bitrate lists depend on the codec and on the link, so
	// RebuildTabLists builds them; the rest are fixed ladders.

	// A ladder of the values a sink is normally driven at; the sink clamps it to its own
	// range, and a stored value outside the ladder is added when the preference is loaded.
	AddComboItem(hwnd, kBitpoolCombo, L"Automatic (sink's choice)", 0);
	for (const uint32_t bitpool : {2u, 8u, 16u, 24u, 32u, 35u, 40u, 45u, 50u, 53u, 60u, 70u, 80u, 100u, 120u,
								  150u, 200u, 250u})
	{
		AddComboItem(hwnd, kBitpoolCombo, Format(L"%u", bitpool).c_str(), bitpool);
	}

	AddComboItem(hwnd, kBlocksCombo, L"Default (16)", 0);
	AddComboItem(hwnd, kBlocksCombo, L"4 blocks", 4);
	AddComboItem(hwnd, kBlocksCombo, L"8 blocks", 8);
	AddComboItem(hwnd, kBlocksCombo, L"12 blocks", 12);
	AddComboItem(hwnd, kBlocksCombo, L"16 blocks", 16);

	AddComboItem(hwnd, kSubbandsCombo, L"Default (8)", 0);
	AddComboItem(hwnd, kSubbandsCombo, L"4 subbands", 4);
	AddComboItem(hwnd, kSubbandsCombo, L"8 subbands", 8);

	AddComboItem(hwnd, kAllocationCombo, L"Default (loudness)", 0);
	AddComboItem(hwnd, kAllocationCombo, L"Loudness", Ioctl::kSbcAllocationLoudness);
	AddComboItem(hwnd, kAllocationCombo, L"SNR", Ioctl::kSbcAllocationSnr);

	// The lead the stream is sent ahead of the clock; the ladder skips 60 because that is the
	// default entry above it.
	AddComboItem(hwnd, kPacingLeadCombo, L"Default (60 ms)", 0);
	for (const uint32_t lead : {20u, 30u, 40u, 50u, 80u, 100u, 150u, 200u})
	{
		AddComboItem(hwnd, kPacingLeadCombo, Format(L"%u ms", lead).c_str(), lead);
	}

	// How long a paused stream is kept before it is suspended. A longer grace turns a short
	// break into a resume of the running stream instead of a START.
	AddComboItem(hwnd, kPauseGraceCombo, L"Default (3 s)", 0);
	AddComboItem(hwnd, kPauseGraceCombo, L"1 s", 1000);
	AddComboItem(hwnd, kPauseGraceCombo, L"2 s", 2000);
	AddComboItem(hwnd, kPauseGraceCombo, L"5 s", 5000);
	AddComboItem(hwnd, kPauseGraceCombo, L"10 s", 10000);
	AddComboItem(hwnd, kPauseGraceCombo, L"30 s", 30000);
	AddComboItem(hwnd, kPauseGraceCombo, L"60 s", 60000);

	// SBC frames per packet: fewer frames is a shorter packet with less audio in it.
	AddComboItem(hwnd, kSbcFramesCombo, L"Default (fill the packet)", 0);
	for (const uint32_t frames : {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u})
	{
		AddComboItem(hwnd, kSbcFramesCombo, Format(L"%u per packet", frames).c_str(), frames);
	}

	// LDAC's quality mode is local: it is not negotiated, so it is simply what this sink's
	// streams encode at.
	AddComboItem(hwnd, kLdacQualityCombo, L"High (990 kbps)", 0);
	AddComboItem(hwnd, kLdacQualityCombo, L"Standard (660 kbps)", 1);
	AddComboItem(hwnd, kLdacQualityCombo, L"Mobile (330 kbps)", 2);

	// The 16-bit entry is the stored default: it leaves the preference at zero, so an untouched
	// sink writes nothing and keeps the endpoint Windows creates reliably.
	AddComboItem(hwnd, kAptxHdDepthCombo, L"Default (16-bit)", 0);
	AddComboItem(hwnd, kAptxHdDepthCombo, L"24-bit (needs 24-bit stream)", Ioctl::kHdBitDepth24);

	for (const int id : {kBitpoolCombo, kBlocksCombo, kSubbandsCombo, kAllocationCombo, kPacingLeadCombo,
						 kPauseGraceCombo, kSbcFramesCombo, kLdacQualityCombo, kAptxHdDepthCombo})
	{
		SendMessageW(GetDlgItem(hwnd, id), CB_SETCURSEL, 0, 0);
	}
	// The first open rebuilds the codec-dependent lists from the sink's own advertisement.
	RebuildTabLists(hwnd);
	ApplyLayout(hwnd);
}

// The controls show the stored preference, so a value the driver refused or clamped is
// visible as soon as the window reads it back. The drop-down shows the choice and the pane's
// tabs open on the codec in use, which is what makes the window start on the settings the sink
// actually runs.
void LoadPreferenceIntoControls(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr)
	{
		return;
	}
	state->automatic = (state->preference.flags & Ioctl::kPreferenceForceCodec) == 0;
	const HWND tabs = GetDlgItem(hwnd, kCodecTabs);
	if (tabs != nullptr)
	{
		SendMessageW(tabs, TCM_SETCURSEL, static_cast<WPARAM>(state->tab), 0);
		// The strip paints its own shared bottom row, outside the item rectangles the
		// control invalidates when the selection moves, so the whole strip is repainted.
		InvalidateRect(tabs, nullptr, TRUE);
	}
	// The drop-down shows the stored choice, not the open tab. A stored codec this window has
	// no tab for reads as the automatic choice, which is what the driver does with it as well.
	const int forced = TabOfCodec(state->preference.codec);
	SelectComboValue(hwnd, kCodecCombo, CodecEntryValue(state->automatic || forced < 0, forced));
	RebuildTabLists(hwnd);
	SelectPreferenceValues(hwnd);
	ApplyLayout(hwnd);
	InvalidateRect(hwnd, nullptr, TRUE);
}

void CloseControl(SinkState& state)
{
	if (state.control != INVALID_HANDLE_VALUE)
	{
		CloseHandle(state.control);
		state.control = INVALID_HANDLE_VALUE;
	}
	state.open = false;
}

// The switch offers the driver the sink is not on, and only while the other package is there to
// move it to: a button that stays enabled would promise a switch that cannot happen.
void UpdateDriverButton(HWND hwnd)
{
	const SinkState* state = StateOf(hwnd);
	const HWND button = GetDlgItem(hwnd, kDriverButton);
	if (state == nullptr || button == nullptr)
	{
		return;
	}
	SetWindowTextW(button, state->driverRestartPending		   ? kFinishSwitchText
						   : state->driver == SinkDriver::OpenA2dp ? kUseWindowsText
																   : kUseOpenA2dpText);
	EnableWindow(button, state->driverSwitchable || state->driverRestartPending);
}

// Reads which driver owns the sink, and whether the other one is there to switch to.
void ReadSelectedDriver(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr)
	{
		return;
	}
	SinkDriverState driver;
	std::string error;
	if (ReadSinkDriver(state->reference, driver, error))
	{
		state->driver = driver.current;
		state->driverSwitchable = driver.switchable;
		state->driverRestartPending = driver.restartPending;
		state->driverProblem = Tools::Widen(driver.problem);
	}
	else
	{
		state->driver = SinkDriver::Unknown;
		state->driverSwitchable = false;
		state->driverRestartPending = false;
		state->driverProblem = Tools::Widen(error);
	}
	UpdateDriverButton(hwnd);
}

// Opens the selected device and reads everything the window shows.
void OpenSelected(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr)
	{
		return;
	}
	CloseControl(*state);
	EnableWindow(GetDlgItem(hwnd, kApplyButton), FALSE);
	EnableWindow(GetDlgItem(hwnd, kResetCountersButton), FALSE);
	if (state->selected >= state->devices.size())
	{
		state->driver = SinkDriver::Unknown;
		state->driverSwitchable = false;
		state->driverRestartPending = false;
		UpdateDriverButton(hwnd);
		state->message = L"No sink found: connect a paired A2DP sink, then press Refresh.";
		SetMessage(hwnd, state->message);
		RefreshStatusView(hwnd);
		return;
	}

	const Device& device = state->devices[state->selected];
	state->reference = device.reference;
	ReadSelectedDriver(hwnd);
	if (device.path.empty())
	{
		// Listed from its A2DP node: either driver can own it while no control device exists, so
		// there is nothing to read and the switch is the only thing this window can do with it.
		const std::wstring title = SinkTitle(device.reference, std::wstring());
		if (state->driver == SinkDriver::OpenA2dp)
		{
			state->message = title +
					(state->driverRestartPending
							 ? L" is bound to the OpenA2DP driver; its A2DP device is waiting for a "
							   L"restart, so finish the driver switch."
							 : L" is bound to the OpenA2DP driver, but its A2DP device is not "
							   L"running; reconnect the sink, then Refresh.");
		}
		else
		{
			state->message = title + L" runs the Windows A2DP driver; " +
					(state->driverSwitchable ? L"switch it to use these settings."
											 : state->driverProblem + L".");
		}
		SetMessage(hwnd, state->message);
		RefreshStatusView(hwnd);
		return;
	}
	std::string error;
	const HANDLE control = OpenControl(device, error);
	if (control == INVALID_HANDLE_VALUE)
	{
		state->message = Tools::Widen(error);
		SetMessage(hwnd, state->message);
		RefreshStatusView(hwnd);
		return;
	}
	state->control = control;

	if (!ReadVersion(control, state->version, error) || !ReadStatus(control, state->status, error) ||
		!ReadPreference(control, state->preference, error) ||
		!ReadEndpointFormat(control, state->endpointFormat, error))
	{
		CloseControl(*state);
		state->message = Tools::Widen(error);
		SetMessage(hwnd, state->message);
		RefreshStatusView(hwnd);
		return;
	}

	state->open = true;
	EnableWindow(GetDlgItem(hwnd, kApplyButton), TRUE);
	EnableWindow(GetDlgItem(hwnd, kResetCountersButton), TRUE);
	// A newly opened sink starts on the codec it runs; a later read-back leaves the open tab
	// where it is, because the user may be tuning a codec the sink does not use.
	state->tab = TabForState(*state);
	LoadPreferenceIntoControls(hwnd);
	const std::wstring name =
		state->status.sinkName[0] != L'\0' ? std::wstring(state->status.sinkName) : std::wstring();
	SetMessage(hwnd, L"Loaded " + SinkTitle(device.reference, name) + L".");
	RefreshStatusView(hwnd);
	UpdateDeviceItemLabel(hwnd, state->selected, DeviceStateOf(state->status));
}

// Puts the report on the clipboard: the same text the box shows, which is the text the CLI
// prints, so a window paste and a console paste can be compared line by line.
void CopyReport(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr)
	{
		return;
	}
	const std::wstring text = ReportText(*state);
	if (text.empty())
	{
		SetMessage(hwnd, L"There is no report to copy yet.");
		return;
	}
	if (!OpenClipboard(hwnd))
	{
		SetMessage(hwnd, L"Another program holds the clipboard; try Copy again.");
		return;
	}
	EmptyClipboard();
	const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
	bool copied = false;
	if (HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes); memory != nullptr)
	{
		if (void* buffer = GlobalLock(memory); buffer != nullptr)
		{
			std::memcpy(buffer, text.c_str(), bytes);
			GlobalUnlock(memory);
			copied = SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
		}
		if (!copied)
		{
			GlobalFree(memory);
		}
	}
	CloseClipboard();
	SetMessage(hwnd, copied ? L"Report copied to the clipboard." : L"Copying the report failed.");
}

void RefreshStatus(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr || !state->open)
	{
		return;
	}
	std::string error;
	Ioctl::Status status = {};
	if (!ReadStatus(state->control, status, error))
	{
		CloseControl(*state);
		EnableWindow(GetDlgItem(hwnd, kApplyButton), FALSE);
		EnableWindow(GetDlgItem(hwnd, kResetCountersButton), FALSE);
		state->message = Tools::Widen(error);
		SetMessage(hwnd, state->message);
		RefreshStatusView(hwnd);
		return;
	}
	state->status = status;
	// A discovery changes which codecs the sink advertises, so the drop-down's marks follow it.
	if (status.sinkCodecs != state->codecChoices)
	{
		BuildCodecChoices(hwnd);
	}
	RefreshStatusView(hwnd);
}

// Reads one sink's state, and its name when the sink reported one. False when the control
// device cannot be read right now, which is not the same as "connected": the caller shows
// the sink as unavailable instead of guessing.
bool TryReadDeviceState(const Device& device, DeviceState& deviceState, std::wstring* name = nullptr)
{
	std::string error;
	const HANDLE control = OpenControl(device, error);
	if (control == INVALID_HANDLE_VALUE)
	{
		return false;
	}
	Ioctl::Status status = {};
	const bool read = ReadStatus(control, status, error);
	CloseHandle(control);
	if (!read)
	{
		return false;
	}
	if (name != nullptr)
	{
		*name = status.sinkName[0] != L'\0' ? std::wstring(status.sinkName) : std::wstring();
	}
	deviceState = DeviceStateOf(status);
	return true;
}

// Refreshes what the sink list says about every sink, so a stream that starts on a sink other
// than the selected one appears without pressing Refresh. The selected sink is not opened
// again: its status comes from the read this refresh already did.
void RefreshDeviceLabels(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr || state->deviceStates.size() != state->devices.size())
	{
		return;
	}
	for (size_t device = 0; device < state->devices.size(); ++device)
	{
		DeviceState current = state->deviceStates[device];
		const bool selected = state->open && device == state->selected;
		if (selected)
		{
			current = DeviceStateOf(state->status);
		}
		else if (!TryReadDeviceState(state->devices[device], current))
		{
			current = DeviceState::Unavailable;
		}
		if (current != state->deviceStates[device])
		{
			state->deviceStates[device] = current;
			UpdateDeviceItemLabel(hwnd, device, current);
		}
	}
}

// "name (address)", or just the address when the sink reported no name.
std::wstring SinkTitle(const std::string& reference, const std::wstring& name)
{
	const std::wstring address = Tools::Widen(FormatAddress(reference));
	return name.empty() ? address : name + L" (" + address + L")";
}

// "<name> (<address>) - <state>".
std::wstring DeviceLabel(const std::string& reference, DeviceState state, const std::wstring& name)
{
	const wchar_t* const text = state == DeviceState::Playing   ? L" - playing"
								 : state == DeviceState::Suspended ? L" - suspended"
								 : state == DeviceState::Unavailable ? L" - unavailable"
								 : state == DeviceState::WindowsDriver ? L" - Windows driver"
								 : state == DeviceState::OpenA2dpDriver ? L" - OpenA2DP driver"
																		  : L" - connected";
	return SinkTitle(reference, name) + text;
}

// Relabels one sink in place, so the list shows the state of the one just opened or one whose
// stream started, without rebuilding the whole list and losing the user's selection.
void UpdateDeviceItemLabel(HWND hwnd, size_t device, DeviceState state)
{
	const SinkState* sink = StateOf(hwnd);
	const HWND combo = GetDlgItem(hwnd, kSinkCombo);
	if (sink == nullptr || combo == nullptr || device >= sink->devices.size())
	{
		return;
	}
	const LRESULT count = SendMessageW(combo, CB_GETCOUNT, 0, 0);
	for (LRESULT index = 0; index < count; ++index)
	{
		if (SendMessageW(combo, CB_GETITEMDATA, static_cast<WPARAM>(index), 0) != static_cast<LRESULT>(device))
		{
			continue;
		}
		const LRESULT selected = SendMessageW(combo, CB_GETCURSEL, 0, 0);
		const std::wstring name = device < sink->deviceNames.size() ? sink->deviceNames[device]
																			  : std::wstring();
		const std::wstring label = DeviceLabel(sink->devices[device].reference, state, name);
		SendMessageW(combo, CB_DELETESTRING, static_cast<WPARAM>(index), 0);
		const LRESULT added = SendMessageW(combo, CB_INSERTSTRING, static_cast<WPARAM>(index),
										 reinterpret_cast<LPARAM>(label.c_str()));
		if (added != CB_ERR)
		{
			SendMessageW(combo, CB_SETITEMDATA, static_cast<WPARAM>(added), static_cast<LPARAM>(device));
		}
		if (selected != CB_ERR)
		{
			SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(selected), 0);
		}
		return;
	}
}

// Points the sink list at a device index, which the items carry as their item data.
void SelectDeviceItem(HWND hwnd, size_t device)
{
	const HWND combo = GetDlgItem(hwnd, kSinkCombo);
	const LRESULT count = SendMessageW(combo, CB_GETCOUNT, 0, 0);
	for (LRESULT i = 0; i < count; ++i)
	{
		if (SendMessageW(combo, CB_GETITEMDATA, static_cast<WPARAM>(i), 0) == static_cast<LRESULT>(device))
		{
			SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(i), 0);
			return;
		}
	}
}

// The driver a node entry is bound to, for the label of a sink that has no control device.
SinkDriver NodeDriverOf(const std::vector<SinkNode>& nodes, const std::string& reference)
{
	for (const SinkNode& node : nodes)
	{
		if (node.reference == reference)
		{
			return node.driver;
		}
	}
	return SinkDriver::Unknown;
}

// The name of a sink that has no control device to report one, so a sink on another driver still
// reads as the headset instead of as its address.
const std::string* NodeNameOf(const std::vector<SinkNode>& nodes, const std::string& reference)
{
	for (const SinkNode& node : nodes)
	{
		if (node.reference == reference && !node.name.empty())
		{
			return &node.name;
		}
	}
	return nullptr;
}

// Lists the control devices the driver currently has, keeping the selection when that sink
// is still there.
void ReloadDevices(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr)
	{
		return;
	}
	// The sink the window was on stays selected across a reload, including the one it is on
	// after a driver switch, where the control device is gone but the sink is still there.
	const std::string previous = state->reference;
	std::string error;
	std::vector<Device> devices = EnumerateDevices(error);
	if (!error.empty())
	{
		SetMessage(hwnd, Tools::Widen(error));
		return;
	}

	// A sink with no control device is an A2DP node too: the inbox driver owns it, or this
	// driver owns it but the node has not started. List it, so the switch that fixes it is
	// reachable.
	std::vector<SinkNode> nodes;
	std::string nodeError;
	if (!EnumerateSinkNodes(nodes, nodeError))
	{
		SetMessage(hwnd, Tools::Widen(nodeError));
	}
	for (const SinkNode& node : nodes)
	{
		// An unrecognized service is not an A2DP source this window can switch; the sink still
		// appears in `OpenA2dpCtl driver`.
		if (node.driver == SinkDriver::Unknown)
		{
			continue;
		}
		const bool listed = std::any_of(devices.begin(), devices.end(), [&node](const Device& device) {
			return device.reference == node.reference;
		});
		if (!listed)
		{
			devices.push_back(Device{std::wstring(), node.reference});
		}
	}
	// One order whatever driver a sink is on, so the list does not reshuffle when it moves.
	std::sort(devices.begin(), devices.end(), [](const Device& left, const Device& right) {
		return left.reference < right.reference;
	});

	const HWND combo = GetDlgItem(hwnd, kSinkCombo);
	// What the list should show is read before the control is touched: refilling a combo that
	// already holds these entries is what made the header blink on every status tick.
	std::vector<DeviceState> states(devices.size(), DeviceState::Unavailable);
	std::vector<std::wstring> names(devices.size());
	std::vector<std::wstring> labels;
	labels.reserve(devices.size());
	// The sink the user already had stays selected; with none, the one that is playing is
	// the one the window opens, and only then the first of the list.
	size_t playing = devices.size();
	for (size_t i = 0; i < devices.size(); ++i)
	{
		DeviceState deviceState = DeviceState::Unavailable;
		if (devices[i].path.empty())
		{
			deviceState = NodeDriverOf(nodes, devices[i].reference) == SinkDriver::OpenA2dp
									? DeviceState::OpenA2dpDriver
									: DeviceState::WindowsDriver;
			if (const std::string* const name = NodeNameOf(nodes, devices[i].reference))
			{
				names[i] = Tools::Widen(*name);
			}
		}
		else
		{
			(void)TryReadDeviceState(devices[i], deviceState, &names[i]);
		}
		states[i] = deviceState;
		labels.push_back(DeviceLabel(devices[i].reference, deviceState, names[i]));
		if (playing == devices.size() && deviceState == DeviceState::Playing)
		{
			playing = i;
		}
	}
	const bool sameList =
			state->devices.size() == devices.size() && state->deviceStates == states &&
			state->deviceNames == names &&
			std::equal(devices.begin(), devices.end(), state->devices.begin(),
					[](const Device& left, const Device& right) {
						return left.reference == right.reference && left.path == right.path;
					});
	state->devices = std::move(devices);
	state->deviceStates = std::move(states);
	state->deviceNames = std::move(names);

	size_t selected = state->devices.size();
	for (size_t i = 0; i < state->devices.size(); ++i)
	{
		if (!previous.empty() && state->devices[i].reference == previous)
		{
			selected = i;
			break;
		}
	}
	if (selected == state->devices.size())
	{
		selected = playing != state->devices.size() || state->devices.empty() ? playing : 0;
	}
	const bool moved = state->selected != selected;
	state->selected = selected;
	if (sameList)
	{
		if (moved)
		{
			SelectDeviceItem(hwnd, state->selected);
		}
	}
	else if (combo != nullptr)
	{
		SendMessageW(combo, CB_RESETCONTENT, 0, 0);
		for (size_t i = 0; i < labels.size(); ++i)
		{
			const LRESULT index =
					SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(labels[i].c_str()));
			if (index != CB_ERR)
			{
				SendMessageW(combo, CB_SETITEMDATA, static_cast<WPARAM>(index), static_cast<LPARAM>(i));
			}
		}
		SelectDeviceItem(hwnd, state->selected);
		// The labels carry the sink names, which are only known now, so the window is measured
		// again: the picker is as wide as the longest "name (address)" the list holds.
		ApplyLayout(hwnd);
	}
	// Another sink arriving or leaving does not change the open one: keep its control device
	// and the settings the user may have changed but not applied yet.
	if (state->open && !previous.empty() && state->selected < state->devices.size() &&
		state->devices[state->selected].reference == previous)
	{
		return;
	}
	OpenSelected(hwnd);
}

// Runs on the interface notification thread, so it only wakes the window.
DWORD CALLBACK OnInterfaceChange(HCMNOTIFICATION notify, PVOID context, CM_NOTIFY_ACTION action,
								 PCM_NOTIFY_EVENT_DATA eventData, DWORD eventDataSize)
{
	UNREFERENCED_PARAMETER(notify);
	UNREFERENCED_PARAMETER(eventData);
	UNREFERENCED_PARAMETER(eventDataSize);
	if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL || action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL)
	{
		PostMessageW(static_cast<HWND>(context), kDeviceChangeMessage, 0, 0);
	}
	return ERROR_SUCCESS;
}

// The driver enables its control-device interface while the control device exists, so its
// arrival and removal are what a sink connecting or disconnecting looks like.
HCMNOTIFICATION RegisterInterfaceNotifications(HWND hwnd)
{
	CM_NOTIFY_FILTER filter = {};
	filter.cbSize = sizeof(filter);
	filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
	filter.u.DeviceInterface.ClassGuid = Ioctl::kControlArrivalInterface;
	HCMNOTIFICATION notify = nullptr;
	if (CM_Register_Notification(&filter, hwnd, OnInterfaceChange, &notify) != CR_SUCCESS)
	{
		return nullptr;
	}
	return notify;
}

// What storing one set of settings did, so the window can say it: the driver renegotiates only
// what moved, and a set that matches what it already reports moves nothing.
enum class StoreOutcome {
	Failed,
	Unchanged,
	Applied,
};

// The ABI fields are not settings, so they do not count as a difference.
bool SamePerCodec(const uint32_t (&first)[Ioctl::kCodecCount],
				   const uint32_t (&second)[Ioctl::kCodecCount])
{
	for (uint32_t codec = 0; codec < Ioctl::kCodecCount; ++codec)
	{
		if (first[codec] != second[codec])
		{
			return false;
		}
	}
	return true;
}

bool SamePreference(const Ioctl::Preference& first, const Ioctl::Preference& second)
{
	return first.flags == second.flags && first.codec == second.codec &&
		   first.aacBitrate == second.aacBitrate && first.sbcBitpool == second.sbcBitpool &&
		   first.sbcBlocks == second.sbcBlocks && first.sbcSubbands == second.sbcSubbands &&
		   first.sbcAllocation == second.sbcAllocation &&
		   first.sbcFramesPerPacket == second.sbcFramesPerPacket &&
		   first.ldacQuality == second.ldacQuality &&
		   first.aptxHdBitDepth == second.aptxHdBitDepth &&
		   SamePerCodec(first.prerollMs, second.prerollMs) &&
		   SamePerCodec(first.pauseGraceMs, second.pauseGraceMs);
}

bool SameEndpointFormat(const Ioctl::EndpointFormat& first, const Ioctl::EndpointFormat& second)
{
	for (uint32_t codec = 0; codec < Ioctl::kCodecCount; ++codec)
	{
		if (first.sampleRate[codec] != second.sampleRate[codec] ||
			first.channels[codec] != second.channels[codec])
		{
			return false;
		}
	}
	return true;
}

// Stores one whole set of settings and applies it. The preference goes first: the endpoint
// format write is the one that rebuilds the listed formats and makes a running stream
// renegotiate, so a single rebuild carries both instead of one per write. The driver clamps and
// refuses, so the result is read back and the window shows what it will actually use. A set that
// matches what the driver reports is not written at all: the driver would ignore it and restart
// nothing, which is not what a message about a renegotiation would say.
StoreOutcome StoreSettings(HWND hwnd, const Ioctl::Preference& preference,
						   const Ioctl::EndpointFormat& endpointFormat)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr || !state->open)
	{
		SetMessage(hwnd, L"No device is selected.");
		return StoreOutcome::Failed;
	}
	if (SamePreference(preference, state->preference) &&
		SameEndpointFormat(endpointFormat, state->endpointFormat))
	{
		return StoreOutcome::Unchanged;
	}
	std::string failure;
	if (!WritePreference(state->control, preference, failure) ||
		!WriteEndpointFormat(state->control, endpointFormat, failure))
	{
		SetMessage(hwnd, Tools::Widen(failure));
		return StoreOutcome::Failed;
	}
	Ioctl::Preference stored = {};
	if (ReadPreference(state->control, stored, failure))
	{
		state->preference = stored;
	}
	Ioctl::EndpointFormat storedFormat = {};
	if (ReadEndpointFormat(state->control, storedFormat, failure))
	{
		state->endpointFormat = storedFormat;
	}
	LoadPreferenceIntoControls(hwnd);
	RefreshStatus(hwnd);
	return StoreOutcome::Applied;
}

// Stores the settings the controls show. The driver applies them itself: a running stream
// renegotiates in place, and a codec change reconfigures the session.
void ApplySettings(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr || !state->open)
	{
		SetMessage(hwnd, L"No device is selected.");
		return;
	}

	// Start from the stored preference so a field the window does not expose is kept.
	Ioctl::Preference preference = state->preference;
	// The tab decides which codec's per-codec entries the shared controls show.
	const uint32_t codec = CodecOfTab(state->tab >= 0 && state->tab < kTabCount ? state->tab : 0);
	// The drop-down decides whether a codec is forced at all, and which one; the tab the pane
	// shows has nothing to say about it.
	const uint32_t choice = ComboValue(hwnd, kCodecCombo);
	preference.flags = choice == 0 ? 0 : Ioctl::kPreferenceForceCodec;
	preference.codec = choice == 0 ? 0 : CodecOfTab(static_cast<int>(choice) - 1);
	preference.aacBitrate = ComboValue(hwnd, kBitrateCombo);
	preference.sbcBitpool = ComboValue(hwnd, kBitpoolCombo);
	preference.sbcBlocks = ComboValue(hwnd, kBlocksCombo);
	preference.sbcSubbands = ComboValue(hwnd, kSubbandsCombo);
	preference.sbcAllocation = ComboValue(hwnd, kAllocationCombo);
	// The lead and the grace carry the open codec's entry; the other codecs keep their own.
	preference.prerollMs[codec] = ComboValue(hwnd, kPacingLeadCombo);
	preference.pauseGraceMs[codec] = ComboValue(hwnd, kPauseGraceCombo);
	preference.sbcFramesPerPacket = ComboValue(hwnd, kSbcFramesCombo);
	preference.ldacQuality = ComboValue(hwnd, kLdacQualityCombo);
	preference.aptxHdBitDepth = ComboValue(hwnd, kAptxHdDepthCombo);

	// The combo carries the format of the open codec; the other codecs keep their own entry.
	const uint32_t formatValue = ComboValue(hwnd, kFormatCombo);
	Ioctl::EndpointFormat endpointFormat = state->endpointFormat;
	endpointFormat.sampleRate[codec] = formatValue / 10;
	endpointFormat.channels[codec] = formatValue % 10;
	endpointFormat.abiVersion = Ioctl::kAbiVersion;
	if (!Ioctl::ValidEndpointFormat(endpointFormat))
	{
		SetMessage(hwnd, L"Choose a format from the list.");
		return;
	}

	switch (StoreSettings(hwnd, preference, endpointFormat))
	{
	case StoreOutcome::Failed:
		return;
	case StoreOutcome::Unchanged:
		SetMessage(hwnd, L"Nothing to apply: the sink already uses these settings.");
		return;
	case StoreOutcome::Applied:
		break;
	}
	// A setting that belongs to a codec the sink does not run is stored and nothing more: the
	// codec choice did not move, so the stream keeps playing and the message must not promise a
	// renegotiation it will not get. Only a codec the choice names is worth taking the stream down
	// for.
	const bool streaming = state->status.mediaState == Ioctl::MediaState::Streaming;
	const bool forcedDiffers =
			(choice != 0) != !state->automatic ||
			(choice != 0 && CodecOfTab(static_cast<int>(choice) - 1) != EndpointCodec(state->status));
	const bool streamCodecEdited = CodecOfTab(state->tab) == EndpointCodec(state->status);
	if (forcedDiffers)
	{
		SetMessage(hwnd, streaming ? L"Stored. The playing stream is reconfigured for the new codec."
								   : L"Stored. They apply when a stream next starts.");
		return;
	}
	if (streaming && !streamCodecEdited)
	{
		SetMessage(hwnd, L"Stored for " + std::wstring(kTabInfo[state->tab].caption) +
							L". The playing stream is left alone.");
		return;
	}
	SetMessage(hwnd, streaming ? L"Stored. The playing stream is renegotiated to apply them."
							   : L"Stored. They apply when a stream next starts.");
}

// Puts every setting back to the driver default: the automatic codec, every codec automatic and
// every parameter zero. The driver rewrites the sink's settings file from what it receives, so
// the file is what a fresh install would have written.
// Clears the counters the report shows, so the next measurement starts from zero without
// restarting the stream. Nothing else is touched, which is why it needs no confirmation.
void ResetCounters(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr || !state->open)
	{
		SetMessage(hwnd, L"No device is selected.");
		return;
	}
	std::string error;
	if (!Tools::ResetCounters(state->control, error))
	{
		state->message = Tools::Widen(error);
		SetMessage(hwnd, state->message);
		return;
	}
	// Read back, so the numbers the window shows are the driver's after the reset rather than
	// the ones it reported just before it.
	RefreshStatus(hwnd);
	SetMessage(hwnd, L"Counters reset: packets, drops, underruns, send failures, trims, the "
					  L"latency peak and the worst gaps start from zero, and the stream was not touched.");
}

void RestoreDefaults(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr || !state->open)
	{
		SetMessage(hwnd, L"No device is selected.");
		return;
	}
	Ioctl::Preference preference = {};
	preference.abiVersion = Ioctl::kAbiVersion;
	Ioctl::EndpointFormat endpointFormat = {};
	endpointFormat.abiVersion = Ioctl::kAbiVersion;
	// Nothing is restored on a sink that already uses the defaults, so there is nothing to
	// confirm and no stream to touch.
	if (SamePreference(preference, state->preference) &&
		SameEndpointFormat(endpointFormat, state->endpointFormat))
	{
		SetMessage(hwnd, L"Already using the driver defaults: nothing was stored and no stream was touched.");
		return;
	}
	if (MessageBoxW(hwnd,
					L"Restore every setting of this sink to the driver default?\n\nA playing stream is "
					L"renegotiated to them; the sink itself stays connected.",
					L"Restore defaults", MB_ICONQUESTION | MB_YESNO) != IDYES)
	{
		return;
	}
	switch (StoreSettings(hwnd, preference, endpointFormat))
	{
	case StoreOutcome::Failed:
		return;
	case StoreOutcome::Unchanged:
		SetMessage(hwnd, L"Already using the driver defaults: nothing was stored and no stream was touched.");
		return;
	case StoreOutcome::Applied:
		break;
	}
	// The write applies both halves the same way Apply does, so the message says what happens
	// rather than sending the user looking for an Apply.
	const bool streaming = state->status.mediaState == Ioctl::MediaState::Streaming;
	SetMessage(hwnd, streaming ? L"Defaults restored. The playing stream is renegotiated to them."
							   : L"Defaults restored. They apply when a stream next starts.");
}

// A themed static or button fills its own text background with the light theme's colour and
// draws the text in its own colour, whatever the window answers for WM_CTLCOLOR; taking them
// off the theme is what lets the palette reach the captions and the field labels.
BOOL CALLBACK UnthemeTextControl(HWND child, LPARAM context)
{
	UNREFERENCED_PARAMETER(context);
	wchar_t className[64] = {};
	GetClassNameW(child, className, ARRAYSIZE(className));
	if (lstrcmpiW(className, L"Static") == 0 || lstrcmpiW(className, L"Button") == 0)
	{
		SetWindowTheme(child, L"", L"");
	}
	return TRUE;
}

// The dark parts of the styled controls. The buttons and the check box are taken off the theme
// entirely and painted from the palette, the combos keep it and are given its dark parts, which
// is also what their drop-down lists ask the window to fill.
void ApplyDarkControls(HWND hwnd)
{
	if (!DarkTheme())
	{
		return;
	}
	EnumChildWindows(hwnd, UnthemeTextControl, 0);
	for (const int id : {kSinkCombo, kCodecCombo, kFormatCombo, kBitrateCombo, kBitpoolCombo, kBlocksCombo,
						 kSubbandsCombo, kAllocationCombo, kPacingLeadCombo, kPauseGraceCombo,
						 kSbcFramesCombo, kLdacQualityCombo, kAptxHdDepthCombo})
	{
		SetWindowTheme(GetDlgItem(hwnd, id), L"DarkMode_CFD", nullptr);
	}
	for (const int id : {kRefreshButton, kCopyButton, kApplyButton, kDriverButton, kRestoreButton,
						 kResetCountersButton, kDetailsCheck})
	{
		// Owner-drawn, because a themed or classic button paints its own face from the light
		// system colours; the window then keeps the check box's state itself.
		SendMessageW(GetDlgItem(hwnd, id), BM_SETSTYLE, BS_OWNERDRAW, TRUE);
	}
	InvalidateRect(hwnd, nullptr, TRUE);
}

// A button or the check box, drawn from the palette: its own drawing would use the light
// system colours whatever the window answers for WM_CTLCOLOR, so in the dark theme they are
// owner-drawn.
void PaintButton(const DRAWITEMSTRUCT& item)
{
	const HDC dc = item.hDC;
	const Colors& colors = ThemeColors();
	const bool checkbox = item.CtlID == kDetailsCheck;
	const bool pressed = (item.itemState & ODS_SELECTED) != 0;
	const bool disabled = (item.itemState & ODS_DISABLED) != 0;

	// The layout measured the control with the window's font, and a WM_DRAWITEM DC carries the
	// system font, so the button's own font is selected for both measuring and drawing.
	const HFONT font = reinterpret_cast<HFONT>(SendMessageW(item.hwndItem, WM_GETFONT, 0, 0));
	const HGDIOBJ previousFont = font != nullptr ? SelectObject(dc, font) : nullptr;
	TEXTMETRICW metrics = {};
	GetTextMetricsW(dc, &metrics);
	const int textHeight = metrics.tmHeight > 0 ? metrics.tmHeight : 16;

	wchar_t text[128] = {};
	GetWindowTextW(item.hwndItem, text, ARRAYSIZE(text));
	RECT box = item.rcItem;
	const HBRUSH face = CreateSolidBrush(pressed ? colors.section : colors.background);
	FillRect(dc, &box, face);
	DeleteObject(face);

	const HBRUSH border = CreateSolidBrush(colors.border);
	RECT textRect = box;
	if (checkbox)
	{
		// The tick box and the caption are the sizes the layout reserved; the state is the
		// window's, because an owner-drawn button keeps none of its own.
		bool checked = false;
		if (const SinkState* state = StateOf(GetParent(item.hwndItem)); state != nullptr)
		{
			checked = state->details;
		}
		const int side = CheckSide(textHeight);
		RECT glyph = {box.left, box.top + (box.bottom - box.top - side) / 2, box.left + side, 0};
		glyph.bottom = glyph.top + side;
		FrameRect(dc, &glyph, border);
		if (checked)
		{
			// A tick drawn with a pen, so it does not depend on a glyph the font may not have.
			const HPEN pen = CreatePen(PS_SOLID, 2, colors.text);
			const HGDIOBJ previousPen = SelectObject(dc, pen);
			MoveToEx(dc, glyph.left + 3, glyph.top + side / 2, nullptr);
			LineTo(dc, glyph.left + side / 2 - 1, glyph.bottom - 4);
			LineTo(dc, glyph.right - 3, glyph.top + 3);
			SelectObject(dc, previousPen);
			DeleteObject(pen);
		}
		textRect.left = glyph.right + CheckTextGap(textHeight);
	}
	else
	{
		FrameRect(dc, &box, border);
	}
	DeleteObject(border);

	SetBkMode(dc, TRANSPARENT);
	SetTextColor(dc, disabled ? colors.muted : colors.text);
	const UINT format = (checkbox ? DT_LEFT : DT_CENTER) | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX;
	DrawTextW(dc, text, -1, &textRect, format);
	if (!checkbox && (item.itemState & ODS_FOCUS) != 0)
	{
		// A button's frame is the caption it is drawn around. The check box draws none: a frame
		// around the whole control reads as a second border next to the tick box.
		RECT focus = textRect;
		InflateRect(&focus, -1, -1);
		DrawFocusRect(dc, &focus);
	}
	if (previousFont != nullptr)
	{
		SelectObject(dc, previousFont);
	}
}

LRESULT OnEraseBackground(HWND hwnd, HDC dc)
{
	RECT client = {};
	GetClientRect(hwnd, &client);
	FillRect(dc, &client, BackgroundBrush());
	return 1;
}

LRESULT OnColorStatic(WPARAM wParam, LPARAM lParam)
{
	UNREFERENCED_PARAMETER(lParam);
	const HDC dc = reinterpret_cast<HDC>(wParam);
	SetBkMode(dc, TRANSPARENT);
	SetTextColor(dc, ThemeColors().text);
	return reinterpret_cast<LRESULT>(BackgroundBrush());
}

// A combo's drop-down list is a list box of its own and asks the window for its colours; an
// opaque background is what stops the items from being drawn over the light list fill.
LRESULT OnColorListBox(WPARAM wParam)
{
	const HDC dc = reinterpret_cast<HDC>(wParam);
	SetBkMode(dc, OPAQUE);
	SetBkColor(dc, ThemeColors().background);
	SetTextColor(dc, ThemeColors().text);
	return reinterpret_cast<LRESULT>(BackgroundBrush());
}

// The group frames and their captions, in the palette's colours. The caption sits on the top
// line with the window's background behind it, which is what makes the line pass behind it.
void PaintGroups(HWND hwnd, HDC dc)
{
	const SinkState* state = StateOf(hwnd);
	if (state == nullptr || state->groups.empty())
	{
		return;
	}
	const Colors& colors = ThemeColors();
	if (state->font != nullptr)
	{
		SelectObject(dc, state->font);
	}
	TEXTMETRICW metrics = {};
	GetTextMetricsW(dc, &metrics);
	const int textHeight = metrics.tmHeight;

	const HPEN pen = CreatePen(PS_SOLID, 1, colors.border);
	const HGDIOBJ previousPen = SelectObject(dc, pen);
	const HGDIOBJ previousBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
	SetBkMode(dc, TRANSPARENT);
	SetTextColor(dc, colors.text);
	for (const GroupFrame& group : state->groups)
	{
		if (group.caption.empty())
		{
			Rectangle(dc, group.rect.left, group.rect.top, group.rect.right, group.rect.bottom);
			continue;
		}
		Rectangle(dc, group.rect.left, group.rect.top + textHeight / 2, group.rect.right, group.rect.bottom);
		SIZE size = {};
		GetTextExtentPoint32W(dc, group.caption.c_str(), static_cast<int>(group.caption.size()), &size);
		RECT caption = {group.rect.left + textHeight / 2, group.rect.top,
						group.rect.left + textHeight / 2 + size.cx, group.rect.top + textHeight + 2};
		FillRect(dc, &caption, BackgroundBrush());
		DrawTextW(dc, group.caption.c_str(), -1, &caption, DT_LEFT | DT_SINGLELINE | DT_TOP | DT_NOPREFIX);
	}
	SelectObject(dc, previousBrush);
	SelectObject(dc, previousPen);
	DeleteObject(pen);
}

// How the window names a driver in a sentence.
std::wstring DriverTitle(SinkDriver driver)
{
	return driver == SinkDriver::Windows	? L"the Windows A2DP driver"
		   : driver == SinkDriver::OpenA2dp ? L"the OpenA2DP driver"
											: L"no A2DP driver";
}

// Covers the window and disables it before the install starts; the overlay and its bar are
// painted before the window is disabled, so the wait is visible instead of a frozen frame.
void BeginDriverSwitch(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr)
	{
		return;
	}
	state->switching = true;
	if (state->switchOverlay != nullptr)
	{
		RECT client = {};
		GetClientRect(hwnd, &client);
		SetWindowPos(state->switchOverlay, HWND_TOP, 0, 0, client.right, client.bottom,
					 SWP_NOACTIVATE | SWP_SHOWWINDOW);
		PlaceSwitchBar(state->switchProgress, client.right, client.bottom);
		if (state->switchProgress != nullptr)
		{
			// Indeterminate: nothing reports how far the install is, so the bar only says that
			// the window is working.
			SendMessageW(state->switchProgress, PBM_SETMARQUEE, TRUE, kSwitchBarStepMs);
		}
		InvalidateRect(state->switchOverlay, nullptr, TRUE);
		UpdateWindow(state->switchOverlay);
	}
	SetCursor(LoadCursorW(nullptr, IDC_WAIT));
	EnableWindow(hwnd, FALSE);
}

void EndDriverSwitch(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr)
	{
		return;
	}
	state->switching = false;
	if (state->switchProgress != nullptr)
	{
		SendMessageW(state->switchProgress, PBM_SETMARQUEE, FALSE, 0);
		ShowWindow(state->switchProgress, SW_HIDE);
	}
	if (state->switchOverlay != nullptr)
	{
		ShowWindow(state->switchOverlay, SW_HIDE);
	}
	EnableWindow(hwnd, TRUE);
	SetCursor(LoadCursorW(nullptr, IDC_ARROW));
	BringToFront(hwnd);
}

// One switch, passed to the thread that runs it. The thread owns the job, writes the outcome
// into the window's state and posts the message that ends the switch.
struct SwitchJob
{
	HWND hwnd;
	SinkState* state;
	std::string reference;
	SinkDriver target;
};

DWORD WINAPI SwitchThreadProc(void* parameter)
{
	SwitchJob* job = static_cast<SwitchJob*>(parameter);
	std::string error;
	job->state->switchOutcome =
			SwitchSinkDriver(job->reference, job->target, job->state->switchReport, error);
	job->state->switchError = error;
	PostMessageW(job->hwnd, kSwitchDoneMessage, 0, 0);
	delete job;
	return 0;
}

// The switch's result, on the UI thread: the thread has exited, so its writes are visible and
// its handle can be closed. The sink list is read again, because the node restarted under the
// driver it settled on.
void FinishDriverSwitch(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr)
	{
		return;
	}
	if (state->switchThread != nullptr)
	{
		WaitForSingleObject(state->switchThread, INFINITE);
		CloseHandle(state->switchThread);
		state->switchThread = nullptr;
	}
	const std::wstring title = state->switchTitle;
	const SinkDriver target = state->switchTarget;
	ReloadDevices(hwnd);
	EndDriverSwitch(hwnd);
	if (state->switchOutcome != SwitchOutcome::Switched)
	{
		SetMessage(hwnd, Tools::Widen(state->switchError));
		return;
	}
	SetMessage(hwnd, L"Switched " + title + L" to " + DriverTitle(target) + L"." +
					   (state->switchReport.pausedPlayer.empty()
								? std::wstring()
								: L" " + Tools::Widen(state->switchReport.pausedPlayer) + L" was paused."));
}

// Moves the selected sink to the other A2DP source driver. The install restarts that sink's
// A2DP node, so its control device, endpoints and stream go with it: the list is read again
// afterwards and reopens the sink under whichever driver now owns it.
void SwitchSelectedDriver(HWND hwnd)
{
	SinkState* state = StateOf(hwnd);
	if (state == nullptr || state->switching || state->selected >= state->devices.size())
	{
		return;
	}
	// A switch whose restart was refused is finished on the driver already installed.
	const SinkDriver target =
		state->driverRestartPending ? state->driver : Tools::OtherDriver(state->driver);
	if (target == SinkDriver::Unknown)
	{
		SetMessage(hwnd, L"The A2DP node this sink is on was not found: reconnect it, then Refresh.");
		return;
	}

	const std::string reference = state->devices[state->selected].reference;
	const std::wstring title = SinkTitle(reference, state->deviceNames[state->selected]);
	const std::wstring prompt = L"Switch " + title + L" to " + DriverTitle(target) +
			L"?\n\nThe sink's A2DP device is restarted, so the audio stops for a moment; a program "
			L"playing to it is paused first. The switch needs administrator rights.";
	if (MessageBoxW(hwnd, prompt.c_str(), L"Switch driver", MB_ICONQUESTION | MB_YESNO) != IDYES)
	{
		return;
	}

	// A switch is a blocking install and node restart, so it runs on its own thread: the window
	// is covered and disabled, no control can start a second switch, and the bar keeps moving.
	state->switchTitle = title;
	state->switchTarget = target;
	BeginDriverSwitch(hwnd);
	// The window's own handle on the control device would keep the old OpenA2dp image loaded
	// after its node is gone, and a later switch back then fails until a reboot (problem 38).
	// It is closed before the node restarts, not after.
	CloseControl(*state);
	auto* job = new SwitchJob{hwnd, state, reference, target};
	state->switchThread = CreateThread(nullptr, 0, SwitchThreadProc, job, 0, nullptr);
	if (state->switchThread == nullptr)
	{
		delete job;
		EndDriverSwitch(hwnd);
		SetMessage(hwnd, L"The driver switch could not be started; nothing was changed.");
	}
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	switch (message)
	{
	case WM_CREATE:
	{
		SinkState* state = new SinkState();
		const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
		state->font = create != nullptr && create->lpCreateParams != nullptr
						  ? *static_cast<const HFONT*>(create->lpCreateParams)
						  : nullptr;
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
		CreateControls(hwnd);
		state->notify = RegisterInterfaceNotifications(hwnd);
		SetTimer(hwnd, kStatusTimerId, kStatusRefreshMs, nullptr);
		ReloadDevices(hwnd);
		return 0;
	}
	case WM_COMMAND:
	{
		const int id = LOWORD(wParam);
		const int notification = HIWORD(wParam);
		if (id == kRefreshButton && notification == BN_CLICKED)
		{
			ReloadDevices(hwnd);
			return 0;
		}
		if (id == kSinkCombo && notification == CBN_CLOSEUP)
		{
			HideSinkItemTip(hwnd, StateOf(hwnd));
			return 0;
		}
		if (id == kSinkCombo && notification == CBN_SELCHANGE)
		{
			SinkState* state = StateOf(hwnd);
			const LRESULT index = SendMessageW(GetDlgItem(hwnd, kSinkCombo), CB_GETCURSEL, 0, 0);
			if (state != nullptr && index != CB_ERR)
			{
				const LRESULT value = SendMessageW(GetDlgItem(hwnd, kSinkCombo), CB_GETITEMDATA,
												   static_cast<WPARAM>(index), 0);
				if (value != CB_ERR)
				{
					state->selected = static_cast<size_t>(value);
					OpenSelected(hwnd);
				}
			}
			return 0;
		}
		if (id == kCodecCombo && notification == CBN_SELCHANGE)
		{
			const uint32_t value = ComboValue(hwnd, kCodecCombo);
			SinkState* state = StateOf(hwnd);
			if (state != nullptr)
			{
				// The choice is what Apply stores: automatic, or the codec it names. A codec picked
				// here is also the one worth looking at, so the pane follows the choice; the
				// automatic entry leaves the pane where it is, because every tab is available.
				state->automatic = value == 0;
				if (value != 0)
				{
					ShowCodecTable(hwnd, static_cast<int>(value) - 1);
				}
				else
				{
					// Automatic can leave the pane where it is, but the shared rows still depend
					// on whether LL is the choice, so the layout has to run.
					ApplyLayout(hwnd);
				}
			}
			return 0;
		}
		if (id == kApplyButton && notification == BN_CLICKED)
		{
			ApplySettings(hwnd);
			return 0;
		}
		if (id == kRestoreButton && notification == BN_CLICKED)
		{
			RestoreDefaults(hwnd);
			return 0;
		}
		if (id == kResetCountersButton && notification == BN_CLICKED)
		{
			ResetCounters(hwnd);
			return 0;
		}
		if (id == kDriverButton && notification == BN_CLICKED)
		{
			SwitchSelectedDriver(hwnd);
			return 0;
		}
		if (id == kCopyButton && notification == BN_CLICKED)
		{
			CopyReport(hwnd);
			return 0;
		}
		if (id == kDetailsCheck && notification == BN_CLICKED)
		{
			SinkState* state = StateOf(hwnd);
			if (state != nullptr)
			{
				// The dark theme's check box is owner-drawn, and an owner-drawn button keeps no
				// check state of its own: the window's flag is the state both themes draw from.
				state->details = !state->details;
				InvalidateRect(GetDlgItem(hwnd, kDetailsCheck), nullptr, TRUE);
				RefreshStatusView(hwnd);
			}
			return 0;
		}
		break;
	}
	case WM_TIMER:
		if (wParam == kStatusTimerId)
		{
			const SinkState* state = StateOf(hwnd);
			// A switch installs over the node and restarts it, so every sink is left alone until
			// it ends: opening the control device now is what keeps the old driver image loaded
			// and makes the next switch fail until a reboot (problem 38).
			if (state != nullptr && state->switching)
			{
				return 0;
			}
			RefreshStatus(hwnd);
			// Another sink may have started or stopped streaming, which no device notification
			// reports, so the list is checked on the same tick as the status.
			RefreshDeviceLabels(hwnd);
			return 0;
		}
		break;
	case WM_NOTIFY:
	{
		const auto* header = reinterpret_cast<const NMHDR*>(lParam);
		if (header == nullptr)
		{
			break;
		}
		// The pane's tabs only say which settings are being looked at, so a click moves the
		// table and nothing else.
		if (header->idFrom == kCodecTabs && header->code == TCN_SELCHANGE)
		{
			ShowCodecTable(hwnd, static_cast<int>(SendMessageW(header->hwndFrom, TCM_GETCURSEL, 0, 0)));
			return 0;
		}
		break;
	}
	case kDeviceChangeMessage:
	{
		const SinkState* state = StateOf(hwnd);
		// The node's own restart is reported here; the list is read once the switch ends.
		if (state != nullptr && state->switching)
		{
			return 0;
		}
		ReloadDevices(hwnd);
		return 0;
	}
	case kSwitchDoneMessage:
		FinishDriverSwitch(hwnd);
		return 0;
	case WM_DRAWITEM:
		PaintButton(*reinterpret_cast<const DRAWITEMSTRUCT*>(lParam));
		return TRUE;
	case WM_PAINT:
	{
		PAINTSTRUCT paint = {};
		const HDC dc = BeginPaint(hwnd, &paint);
		PaintGroups(hwnd, dc);
		EndPaint(hwnd, &paint);
		return 0;
	}
	case WM_ERASEBKGND:
		return OnEraseBackground(hwnd, reinterpret_cast<HDC>(wParam));
	case WM_CTLCOLORSTATIC:
	case WM_CTLCOLORBTN:
		return OnColorStatic(wParam, lParam);
	case WM_CTLCOLORLISTBOX:
		return OnColorListBox(wParam);
	case WM_SETCURSOR:
	{
		const SinkState* state = StateOf(hwnd);
		if (state != nullptr && state->switching)
		{
			SetCursor(LoadCursorW(nullptr, IDC_WAIT));
			return TRUE;
		}
		break;
	}
	case WM_CLOSE:
	{
		const SinkState* state = StateOf(hwnd);
		if (state != nullptr && state->switching)
		{
			return 0;
		}
		DestroyWindow(hwnd);
		return 0;
	}
	case WM_DESTROY:
	{
		KillTimer(hwnd, kStatusTimerId);
		SinkState* state = StateOf(hwnd);
		if (state != nullptr)
		{
			// A switch in flight writes its outcome into this state, so it is joined before the
			// state goes; the install itself is bounded by its own timeouts.
			if (state->switchThread != nullptr)
			{
				WaitForSingleObject(state->switchThread, INFINITE);
				CloseHandle(state->switchThread);
				state->switchThread = nullptr;
			}
			if (state->notify != nullptr)
			{
				CM_Unregister_Notification(state->notify);
				state->notify = nullptr;
			}
			CloseControl(*state);
			DestroyStatusView(hwnd, kStatusList);
			if (state->font != nullptr)
			{
				DeleteObject(state->font);
				state->font = nullptr;
			}
			delete state;
			SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
		}
		PostQuitMessage(0);
		return 0;
	}
	default:
		break;
	}
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

// Puts the window in front of whatever the user was looking at. A process started by another
// one - a terminal, a script, or the elevation path, which starts it from the AppInfo service -
// is not the foreground process, so Windows shows its window without activating it and it
// appears behind the windows already open. The foreground thread's input is joined for the one
// call that moves the window, which is the documented way for a program that has just been
// started to take the user's attention.
void BringToFront(HWND hwnd)
{
	if (GetForegroundWindow() == hwnd)
	{
		return;
	}
	const DWORD foreground = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
	const DWORD current = GetCurrentThreadId();
	const bool joined = foreground != 0 && foreground != current &&
						AttachThreadInput(current, foreground, TRUE) != FALSE;
	BringWindowToTop(hwnd);
	SetForegroundWindow(hwnd);
	SetActiveWindow(hwnd);
	if (joined)
	{
		AttachThreadInput(current, foreground, FALSE);
	}
}

// `--theme light|dark` overrides the Windows app theme for this run. The window is the tool's
// whole output, so a value it cannot use is reported rather than silently leaving the window
// in the other theme.
ThemePreference ParseThemePreference()
{
	ThemePreference preference = ThemePreference::System;
	int count = 0;
	LPWSTR* const arguments = CommandLineToArgvW(GetCommandLineW(), &count);
	if (arguments == nullptr)
	{
		return preference;
	}
	for (int i = 1; i < count; ++i)
	{
		if (_wcsicmp(arguments[i], L"--theme") != 0)
		{
			continue;
		}
		const wchar_t* const value = i + 1 < count ? arguments[i + 1] : nullptr;
		if (value != nullptr && _wcsicmp(value, L"light") == 0)
		{
			preference = ThemePreference::Light;
		}
		else if (value != nullptr && _wcsicmp(value, L"dark") == 0)
		{
			preference = ThemePreference::Dark;
		}
		else
		{
			MessageBoxW(nullptr, L"--theme takes light or dark. The window follows the Windows app theme.",
						L"OpenA2DP", MB_OK | MB_ICONWARNING);
		}
		++i;
	}
	LocalFree(arguments);
	return preference;
}

} // namespace

int Run(HINSTANCE instance, int showCommand)
{
	// The theme is decided once, before the class brush and the first measurement exist.
	SelectTheme(ParseThemePreference());
	const wchar_t* const className = L"OpenA2dpConfigWindow";
	WNDCLASSEXW windowClass = {};
	windowClass.cbSize = sizeof(windowClass);
	windowClass.lpfnWndProc = WindowProc;
	windowClass.hInstance = instance;
	windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	// The icon the executable carries (tools/common/AppIcon.rc), so the title bar, the taskbar
	// and the file in Explorer all show the same mark.
	windowClass.hIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0,
														 LR_DEFAULTSIZE | LR_SHARED));
	windowClass.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON,
																 GetSystemMetrics(SM_CXSMICON),
																 GetSystemMetrics(SM_CYSMICON), LR_SHARED));
	windowClass.hbrBackground = BackgroundBrush();
	windowClass.lpszClassName = className;
	if (RegisterClassExW(&windowClass) == 0)
	{
		return 1;
	}

	// The window is resized to its contents in WM_CREATE; this is only the size it is created
	// with, before the strings have been measured.
	RECT rect = {0, 0, 480, 600};
	AdjustWindowRectEx(&rect, kWindowStyle, FALSE, 0);
	// The message font is Segoe UI, which is what makes the window look current; the theme
	// drawing of the list and the group boxes follows the same font size.
	NONCLIENTMETRICSW metrics = {};
	metrics.cbSize = sizeof(metrics);
	HFONT font = SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0) != 0
					 ? CreateFontIndirectW(&metrics.lfMessageFont)
					 : nullptr;
	const HWND hwnd = CreateWindowExW(0, className, L"OpenA2DP - A2DP sink settings", kWindowStyle,
									  CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top,
									  nullptr, nullptr, instance, &font);
	if (hwnd == nullptr)
	{
		if (font != nullptr)
		{
			DeleteObject(font);
		}
		return 1;
	}
	ApplyTheme(hwnd);
	ApplyDarkControls(hwnd);
	ShowWindow(hwnd, showCommand);
	UpdateWindow(hwnd);
	BringToFront(hwnd);

	MSG message = {};
	while (GetMessageW(&message, nullptr, 0, 0) > 0)
	{
		// TAB and the arrow keys move between the controls, as they would in a dialog.
		if (!IsDialogMessageW(hwnd, &message))
		{
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
	}
	return 0;
}

} // namespace OpenA2dp::ConfigUi

int WINAPI wWinMain(_In_ HINSTANCE instance, _In_opt_ HINSTANCE previous, _In_ PWSTR commandLine, _In_ int show)
{
	UNREFERENCED_PARAMETER(previous);
	UNREFERENCED_PARAMETER(commandLine);
	// The tooltip window is a Win95 common control, not one of the standard classes a button
	// or an edit comes from.
	INITCOMMONCONTROLSEX controls = {sizeof(controls),
									 ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES | ICC_PROGRESS_CLASS};
	InitCommonControlsEx(&controls);
	return OpenA2dp::ConfigUi::Run(instance, show);
}
