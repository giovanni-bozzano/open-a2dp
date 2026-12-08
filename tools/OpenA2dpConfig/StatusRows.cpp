#include "StatusRows.h"

#include "common/Text.h"

#include <string>

namespace OpenA2dp::ConfigUi {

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
	return label == "ABI" || label == "driver" ? L"Driver" : nullptr;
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
	if (label == "driver")
	{
		return L"Version";
	}
	if (label.empty() || label[0] < 'a' || label[0] > 'z')
	{
		return Tools::Widen(label);
	}
	std::string capital = label;
	capital[0] = static_cast<char>(capital[0] - 'a' + 'A');
	return Tools::Widen(capital);
}

namespace {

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
	 L"The driver build version and whether it was compiled as Debug or Release.\n\n"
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

} // namespace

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

} // namespace OpenA2dp::ConfigUi
