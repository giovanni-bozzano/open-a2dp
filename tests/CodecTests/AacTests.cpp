#include "TestFramework.h"

#include <OpenA2dp/AacCodec.h>
#include <OpenA2dp/Ioctl.h>

#include "aac/LatmWriter.h"

#include <cmath>
#include <numbers>
#include <vector>

using namespace OpenA2dp;
using namespace OpenA2dp::Aac;

TEST(Aac_SampleRateField)
{
	uint8_t ie[6] = {};
	Params p;
	p.sampleRate = 48000;
	p.channels = 2;
	p.bitrate = 192000;
	WriteIe(p, ie);
	CHECK_EQ(ReadSampleRateField(ie), SampleRateMask(48000));
	CHECK_EQ(SampleRateMask(44100), uint16_t{0x010});
	CHECK_EQ(SampleRateMask(48000), uint16_t{0x008});
	CHECK_EQ(ie[1], uint8_t{0x00});
	CHECK_EQ(ie[2], uint8_t{0x84});
	CHECK_EQ(ie[3], uint8_t{0x02});
	CHECK_EQ(ie[4], uint8_t{0xEE});
	CHECK_EQ(ie[5], uint8_t{0x00});
}

TEST(Aac_SelectConfiguration_TypicalSink)
{
	AacCodec codec;
	// MPEG-2 LC, 44.1k + 48k, 1/2 channels, VBR, 320 kbps max.
	const uint8_t remote[6] = {0x80, 0x01, 0x8C, 0x84, 0xE2, 0x00};
	// The driver tells the selector how much one media packet carries (895 - 12), so the
	// 320 kbps the encoder accepts is capped at the 160 kbps whose largest 44.1 kHz frames
	// still fit one packet.
	CodecPreference pref;
	pref.mediaPayloadBytes = 883;
	A2dpCodecConfig cfg;
	REQUIRE(codec.SelectConfiguration(remote, 6, pref, cfg));
	Params p;
	REQUIRE(ParseConfiguredIe(cfg.ie, cfg.ieLength, p));
	CHECK_EQ(p.objectType, kObjectMpeg2Lc);
	CHECK_EQ(p.sampleRate, uint32_t{44100});
	CHECK_EQ(p.channels, uint8_t{2});
	CHECK(!p.vbr);
	CHECK_EQ(p.bitrate, uint32_t{160000});
	CHECK_EQ(codec.ValidateConfiguration(cfg.ie, cfg.ieLength), uint8_t{0});
}

TEST(Aac_SelectConfiguration_RespectsSinkBitrateAndRate)
{
	AacCodec codec;
	// MPEG-4 LC only, 48k only, stereo, max 128 kbps.
	const uint8_t remote[6] = {0x40, 0x00, 0x84, 0x01, 0xF4, 0x00};
	CodecPreference pref;
	pref.preferredSampleRate = 44100;
	A2dpCodecConfig cfg;
	REQUIRE(codec.SelectConfiguration(remote, 6, pref, cfg));
	Params p;
	REQUIRE(ParseConfiguredIe(cfg.ie, cfg.ieLength, p));
	CHECK_EQ(p.objectType, kObjectMpeg4Lc);
	CHECK_EQ(p.sampleRate, uint32_t{48000});
	CHECK_EQ(p.bitrate, uint32_t{128000});
}

TEST(Aac_Select_PrefersEndpointChannels)
{
	// MPEG-4 LC, 44.1 and 48 kHz, mono and stereo, 192 kbps.
	uint8_t remote[6] = {};
	remote[0] = AacConfig::kObjectMpeg4Lc;
	const uint16_t rates = AacConfig::SampleRateMask(44100) | AacConfig::SampleRateMask(48000);
	remote[1] = static_cast<uint8_t>(rates >> 4);
	remote[2] = static_cast<uint8_t>(((rates & 0x0F) << 4) | AacConfig::kChannels1 | AacConfig::kChannels2);
	remote[3] = 0x02;
	remote[4] = 0xEE;

	uint8_t ie[6] = {};
	AacConfig::Params params;
	REQUIRE(AacConfig::Select(remote, 6, 48000, 0, ie, 1));
	REQUIRE(AacConfig::ParseConfiguredIe(ie, 6, params));
	CHECK_EQ(params.sampleRate, uint32_t{48000});
	CHECK_EQ(params.channels, uint8_t{1});

	REQUIRE(AacConfig::Select(remote, 6, 44100, 0, ie, 2));
	REQUIRE(AacConfig::ParseConfiguredIe(ie, 6, params));
	CHECK_EQ(params.sampleRate, uint32_t{44100});
	CHECK_EQ(params.channels, uint8_t{2});

	// No preference keeps the sink's own order (stereo first).
	REQUIRE(AacConfig::Select(remote, 6, 0, 0, ie));
	REQUIRE(AacConfig::ParseConfiguredIe(ie, 6, params));
	CHECK_EQ(params.channels, uint8_t{2});
}

// The ceiling the media MTU sets, per endpoint rate: one packet has to hold the encoder's
// largest frame, not its average. At the 895 bytes most sinks grant that is 160 kbps at
// 44.1 kHz; the largest MTU the driver accepts carries the encoder ceiling at every rate.
TEST(Aac_LocalCapabilitiesMatchTheMediaMtu)
{
	CHECK_EQ(AacConfig::MaxBitrateForMtu(895 - Rtp::kHeaderSize, 44100), uint32_t{160000});
	CHECK_EQ(AacConfig::MaxBitrateForMtu(895 - Rtp::kHeaderSize, 48000), uint32_t{192000});
	CHECK_EQ(AacConfig::MaxBitrateForMtu(895 - Rtp::kHeaderSize, 32000), uint32_t{128000});
	CHECK_EQ(AacConfig::MaxBitrateForMtu(Ioctl::kMaxFramePayload, 32000), AacConfig::kMaxBitrate);
	CHECK_EQ(AacConfig::MaxBitrateForMtu(Ioctl::kMaxFramePayload, 44100), AacConfig::kMaxBitrate);
	CHECK_EQ(AacConfig::MaxBitrateForMtu(Ioctl::kMaxFramePayload, 48000), AacConfig::kMaxBitrate);
	CHECK_EQ(AacConfig::ReadBitrate(AacConfig::kLocalCapabilities), uint32_t{320000});
	// The largest MTU is sized so no access unit can overflow it.
	CHECK_EQ(size_t{Ioctl::kMaxFramePayload}, AacConfig::kLargestPayload);
}

TEST(Aac_MaxBitrateForMtu)
{
	// One 895-byte media packet carries 883 payload bytes, which has to hold the encoder's
	// largest frame at that bitrate; a larger packet takes 320 kbps at both rates.
	CHECK_EQ(AacConfig::MaxBitrateForMtu(883, 44100), uint32_t{160000});
	CHECK_EQ(AacConfig::MaxBitrateForMtu(883, 48000), uint32_t{192000});
	CHECK_EQ(AacConfig::MaxBitrateForMtu(1488, 44100), uint32_t{320000});
	CHECK_EQ(AacConfig::MaxBitrateForMtu(1488, 48000), uint32_t{320000});
	CHECK_EQ(AacConfig::MaxBitrateForMtu(750, 44100), uint32_t{128000});
	CHECK_EQ(AacConfig::MaxBitrateForMtu(600, 44100), uint32_t{96000});
	CHECK_EQ(AacConfig::MaxBitrateForMtu(500, 44100), uint32_t{0});
	CHECK_EQ(AacConfig::MaxBitrateForMtu(64, 44100), uint32_t{0});
	// 160 kbps is one the encoder refuses at 32 kHz, so the step below it is chosen even when
	// 160 kbps would fit the packet.
	CHECK_EQ(AacConfig::MaxBitrateForMtu(1100, 32000), uint32_t{128000});
}

TEST(Aac_Select_HonoursMtuBitrateLimit)
{
	// MPEG-4 LC, 44.1 kHz, stereo, sink allows up to 512 kbps.
	uint8_t remote[6] = {};
	remote[0] = AacConfig::kObjectMpeg4Lc;
	const uint16_t rates = AacConfig::SampleRateMask(44100);
	remote[1] = static_cast<uint8_t>(rates >> 4);
	remote[2] = static_cast<uint8_t>(((rates & 0x0F) << 4) | AacConfig::kChannels2);
	remote[3] = 0x07; // 512000 bps
	remote[4] = 0xD0;

	uint8_t ie[6] = {};
	AacConfig::Params p;
	REQUIRE(AacConfig::Select(remote, 6, 44100, 0, ie, 2, 883));
	REQUIRE(AacConfig::ParseConfiguredIe(ie, 6, p));
	CHECK_EQ(p.bitrate, uint32_t{160000});

	// Without a media-MTU limit the encoder ceiling wins over the sink's maximum.
	REQUIRE(AacConfig::Select(remote, 6, 44100, 0, ie, 2));
	REQUIRE(AacConfig::ParseConfiguredIe(ie, 6, p));
	CHECK_EQ(p.bitrate, uint32_t{320000});
}

TEST(Aac_SelectConfiguration_BitratePreference)
{
	AacCodec codec;
	// MPEG-2 LC, 44.1k + 48k, mono + stereo, CBR, 192 kbps max.
	const uint8_t remote[6] = {0x80, 0x01, 0x8C, 0x02, 0xEE, 0x00};
	const struct
	{
		uint32_t requested;
		uint32_t expected;
	} cases[] = {{96000, 96000}, {150000, 128000}, {192000, 192000}, {400000, 192000}};
	for (const auto& c : cases)
	{
		CodecPreference pref;
		pref.aacBitrate = c.requested;
		A2dpCodecConfig cfg;
		REQUIRE(codec.SelectConfiguration(remote, 6, pref, cfg));
		Params p;
		REQUIRE(ParseConfiguredIe(cfg.ie, cfg.ieLength, p));
		CHECK_EQ(p.bitrate, c.expected);
	}
}

// The encoder refuses 160 kbps at 32 kHz alone, so a preference for it settles on the step below
// instead of a configuration whose encoder never starts, and a sink that configured it itself
// still gets an encoder.
TEST(Aac_Bitrate160kAt32kIsNeverRun)
{
	AacCodec codec;
	// MPEG-2 LC, 32 kHz only, stereo, 256 kbps max.
	const uint8_t only32k[6] = {0x80, 0x02, 0x04, 0x03, 0xE8, 0x00};
	CodecPreference pref;
	pref.aacBitrate = 160000;
	A2dpCodecConfig cfg;
	REQUIRE(codec.SelectConfiguration(only32k, 6, pref, cfg));
	Params p;
	REQUIRE(ParseConfiguredIe(cfg.ie, cfg.ieLength, p));
	CHECK_EQ(p.sampleRate, uint32_t{32000});
	CHECK_EQ(p.bitrate, uint32_t{128000});

	p.bitrate = 160000;
	WriteIe(p, cfg.ie);
	std::unique_ptr<IA2dpEncoder> encoder;
	CHECK(SUCCEEDED(codec.CreateEncoder(cfg, encoder)));
}

TEST(Aac_SelectConfiguration_RejectsUnsupported)
{
	AacCodec codec;
	A2dpCodecConfig cfg;
	const uint8_t ltpOnly[6] = {0x20, 0x01, 0x84, 0x03, 0xE8, 0x00};
	CHECK(!codec.SelectConfiguration(ltpOnly, 6, CodecPreference{}, cfg));
	// 32 kHz is a rate the encoder takes, so the selector offers it; 96 kHz is in the IE's
	// field but the encoder refuses it.
	const uint8_t only32k[6] = {0x80, 0x02, 0x04, 0x03, 0xE8, 0x00};
	CodecPreference at32k;
	at32k.mediaPayloadBytes = 883;
	REQUIRE(codec.SelectConfiguration(only32k, 6, at32k, cfg));
	Params chosen32k;
	REQUIRE(ParseConfiguredIe(cfg.ie, cfg.ieLength, chosen32k));
	CHECK_EQ(chosen32k.sampleRate, uint32_t{32000});
	CHECK_EQ(chosen32k.bitrate, uint32_t{128000});
	const uint8_t only96k[6] = {0x80, 0x00, 0x14, 0x03, 0xE8, 0x00};
	CHECK(!codec.SelectConfiguration(only96k, 6, CodecPreference{}, cfg));
}

TEST(Aac_ValidateConfiguration)
{
	AacCodec codec;
	const uint8_t twoObjects[6] = {0xC0, 0x01, 0x04, 0x02, 0xEE, 0x00};
	CHECK_EQ(codec.ValidateConfiguration(twoObjects, 6), static_cast<uint8_t>(Avdtp::ErrorCode::InvalidObjectType));
	const uint8_t vbr[6] = {0x80, 0x01, 0x04, 0x82, 0xEE, 0x00};
	CHECK_EQ(codec.ValidateConfiguration(vbr, 6), static_cast<uint8_t>(Avdtp::ErrorCode::NotSupportedBitRate));
	const uint8_t rate32k[6] = {0x80, 0x02, 0x04, 0x02, 0xEE, 0x00};
	CHECK_EQ(codec.ValidateConfiguration(rate32k, 6), uint8_t{0});
	const uint8_t rate96k[6] = {0x80, 0x00, 0x14, 0x02, 0xEE, 0x00};
	CHECK_EQ(codec.ValidateConfiguration(rate96k, 6), static_cast<uint8_t>(Avdtp::ErrorCode::NotSupportedSamplingFrequency));
}

// 32 kHz is the one rate below 44.1 the encoder takes; the frames still have to fit one media
// packet there, which is why the selector's MTU cap lands on 192 kbps.
TEST(Aac_EncoderRunsAt32k)
{
	AacCodec codec;
	Params p;
	p.sampleRate = 32000;
	p.channels = 2;
	p.bitrate = 192000;
	A2dpCodecConfig cfg;
	cfg.codec = CodecType::Aac;
	WriteIe(p, cfg.ie);
	cfg.ieLength = kIeLength;

	std::unique_ptr<IA2dpEncoder> encoder;
	REQUIRE(SUCCEEDED(codec.CreateEncoder(cfg, encoder)));
	REQUIRE(encoder != nullptr);
	CHECK_EQ(encoder->InputFormat().sampleRate, uint32_t{32000});
	CHECK_EQ(encoder->SamplesPerFrame(), uint32_t{1024});

	std::vector<int16_t> pcm(1024 * 2);
	std::vector<uint8_t> au(encoder->MaxFrameBytes() * 2);
	size_t produced = 0;
	for (int i = 0; i < 8; ++i)
	{
		size_t written = 0;
		REQUIRE(SUCCEEDED(encoder->Encode(reinterpret_cast<const uint8_t*>(pcm.data()), au.data(),
										 au.size(), written)));
		if (written != 0)
		{
			++produced;
			CHECK(written <= encoder->MaxFrameBytes());
		}
	}
	CHECK(produced > 0);
}

TEST(Aac_Latm_RoundTrip)
{
	std::vector<uint8_t> au(600);
	for (size_t i = 0; i < au.size(); ++i) {
		au[i] = static_cast<uint8_t>(i * 7 + 3);
	}
	Latm::StreamConfig config;
	config.sampleRate = 48000;
	config.channels = 2;
	std::vector<uint8_t> out(au.size() + Latm::MaxOverhead(au.size()));
	const size_t len = Latm::WriteAudioMuxElement(config, au.data(), au.size(), out.data(), out.size());
	REQUIRE(len > au.size());
	CHECK(len <= out.size());

	auto parsed = std::make_unique<Latm::ParsedElement>();
	REQUIRE(Latm::ParseAudioMuxElement(out.data(), len, *parsed));
	CHECK_EQ(parsed->config.audioObjectType, uint8_t{2});
	CHECK_EQ(parsed->config.sampleRate, uint32_t{48000});
	CHECK_EQ(parsed->config.channels, uint8_t{2});
	CHECK_EQ(parsed->accessUnitLength, au.size());
	CHECK(std::equal(au.begin(), au.end(), parsed->accessUnit));
}

TEST(Aac_Latm_KnownHeaderBits)
{
	// useSameStreamMux=0, version=0, allSame=1, numSubFrames=0 -> first byte 0b0010_0000 = 0x20
	const uint8_t au[3] = {1, 2, 3};
	Latm::StreamConfig config; // AAC LC, 44.1k (index 4), stereo
	uint8_t out[32] = {};
	const size_t len = Latm::WriteAudioMuxElement(config, au, sizeof(au), out, sizeof(out));
	REQUIRE(len > 0);
	CHECK_EQ(out[0], uint8_t{0x20});
	// numSubFrames low bit 0, numProgram 0000, numLayer 000 -> 0x00
	CHECK_EQ(out[1], uint8_t{0x00});
	// objectType 00010, freqIndex (4 = 0100) high 3 bits 010 -> 0b00010_010 = 0x12
	CHECK_EQ(out[2], uint8_t{0x12});
	// freqIndex low bit 0, channels 0010, GASpecificConfig 000 -> 0b0_0010_000 = 0x10
	CHECK_EQ(out[3], uint8_t{0x10});
}

TEST(Aac_MediaFoundation_EncodeSine)
{
	AacCodec codec;
	Params p;
	p.sampleRate = 44100;
	p.channels = 2;
	p.bitrate = 192000;
	A2dpCodecConfig cfg;
	cfg.codec = CodecType::Aac;
	WriteIe(p, cfg.ie);
	cfg.ieLength = kIeLength;

	std::unique_ptr<IA2dpEncoder> encoder;
	const HRESULT hr = codec.CreateEncoder(cfg, encoder);
	if (FAILED(hr)) {
		std::printf("    Media Foundation AAC encoder unavailable (hr=0x%08lX), e.g. Windows N without Media Feature Pack\n",
					static_cast<unsigned long>(hr));
	}
	REQUIRE(SUCCEEDED(hr));
	CHECK_EQ(encoder->SamplesPerFrame(), uint32_t{1024});

	const size_t frames = 200;
	std::vector<int16_t> pcm(1024 * 2);
	std::vector<uint8_t> au(encoder->MaxFrameBytes() * 2);
	std::vector<uint8_t> payload(2048);
	size_t produced = 0;
	size_t totalBytes = 0;
	size_t maxAu = 0;
	size_t n = 0;
	for (size_t f = 0; f < frames; ++f) {
		for (size_t i = 0; i < 1024; ++i, ++n) {
			const double s = 12000.0 * std::sin(2.0 * std::numbers::pi * 1000.0 * n / 44100.0);
			pcm[i * 2] = static_cast<int16_t>(s);
			pcm[i * 2 + 1] = static_cast<int16_t>(-s);
		}
		size_t written = 0;
		REQUIRE(SUCCEEDED(encoder->Encode(reinterpret_cast<const uint8_t*>(pcm.data()), au.data(), au.size(), written)));
		if (written == 0) {
			continue;
		}
		++produced;
		totalBytes += written;
		maxAu = std::max(maxAu, written);

		const size_t sizes[1] = {written};
		const size_t len = encoder->BuildMediaPayload(au.data(), sizes, 1, payload.data(), payload.size());
		CHECK(len > written);
		auto parsed = std::make_unique<Latm::ParsedElement>();
		CHECK(Latm::ParseAudioMuxElement(payload.data(), len, *parsed));
		CHECK_EQ(parsed->accessUnitLength, written);
	}

	const double avg = produced ? static_cast<double>(totalBytes) / produced : 0;
	std::printf("    AUs=%zu avg=%.1f bytes max=%zu bytes (expected avg ~557)\n", produced, avg, maxAu);
	CHECK(produced >= frames - 5);
	CHECK(avg > 400 && avg < 700);
	CHECK(maxAu <= encoder->MaxFrameBytes());
	CHECK_EQ(encoder->FramesPerPacket(895 - 12), size_t{1});
}

// Every bitrate the selector may pick has to fit the packet it was picked for, which only holds
// while the encoder stays within AacConfig::kWorstPayload. Each supported pair is driven with
// the signals that produced those figures: loud noise after silence, the onset that spends the
// bits the encoder banked while it was quiet. A tone never shows it.
TEST(Aac_MediaFoundation_FramesStayWithinTheMeasuredWorst)
{
	AacCodec codec;
	for (const uint32_t sampleRate : {32000u, 44100u, 48000u}) {
		for (const uint32_t bitrate : AacConfig::kSupportedBitrates) {
			const size_t worst = AacConfig::WorstPayload(sampleRate, bitrate);
			if (worst == 0) {
				// A 0 in the table is a pair the encoder refuses: asked directly, without the
				// selection that steps around it, it still has to fail.
				Params refused;
				refused.sampleRate = sampleRate;
				refused.channels = 2;
				refused.bitrate = bitrate;
				AacEncoder direct(refused);
				const HRESULT hr = direct.Initialize();
				std::printf("    %u bps @ %u Hz: refused by the encoder (hr=0x%08lX)\n", bitrate, sampleRate,
							static_cast<unsigned long>(hr));
				CHECK(FAILED(hr));
				continue;
			}
			size_t maxPayload = 0;
			for (int signal = 0; signal < 2; ++signal) {
				Params p;
				p.sampleRate = sampleRate;
				p.channels = 2;
				p.bitrate = bitrate;
				A2dpCodecConfig cfg;
				cfg.codec = CodecType::Aac;
				WriteIe(p, cfg.ie);
				cfg.ieLength = kIeLength;
				std::unique_ptr<IA2dpEncoder> encoder;
				const HRESULT hr = codec.CreateEncoder(cfg, encoder);
				if (FAILED(hr)) {
					std::printf("    %u bps @ %u Hz refused (hr=0x%08lX)\n", bitrate, sampleRate,
								static_cast<unsigned long>(hr));
				}
				REQUIRE(SUCCEEDED(hr));

				std::vector<int16_t> pcm(1024 * 2);
				std::vector<uint8_t> au(encoder->MaxFrameBytes());
				std::vector<uint8_t> payload(au.size() + Latm::MaxOverhead(au.size()));
				uint32_t noise = 7u + static_cast<uint32_t>(signal);
				size_t n = 0;
				for (size_t f = 0; f < 1500; ++f) {
					for (size_t i = 0; i < 1024; ++i, ++n) {
						const size_t ms = n * 1000 / sampleRate;
						// 400 ms of noise every 2 s, or noise alternating loud and near-silent
						// every 100 ms: the two shapes that drove each pair to its largest frame.
						const bool loud = signal == 0 ? ms % 2000 < 400 : (ms / 100) % 2 == 1;
						const double level = loud ? 1.0 : signal == 0 ? 0.0 : 0.001;
						noise = noise * 1664525u + 1013904223u;
						pcm[i * 2] = static_cast<int16_t>((static_cast<int32_t>(noise >> 16) - 32768) * level);
						noise = noise * 1664525u + 1013904223u;
						pcm[i * 2 + 1] = static_cast<int16_t>((static_cast<int32_t>(noise >> 16) - 32768) * level);
					}
					size_t written = 0;
					REQUIRE(SUCCEEDED(encoder->Encode(reinterpret_cast<const uint8_t*>(pcm.data()), au.data(),
													  au.size(), written)));
					if (written == 0) {
						continue;
					}
					const size_t sizes[1] = {written};
					const size_t len =
						encoder->BuildMediaPayload(au.data(), sizes, 1, payload.data(), payload.size());
					REQUIRE(len != 0);
					maxPayload = std::max(maxPayload, len);
				}
			}
			std::printf("    %u bps @ %u Hz: largest payload %zu bytes (table %zu)\n", bitrate, sampleRate,
						maxPayload, worst);
			CHECK(maxPayload <= worst + AacConfig::kPayloadMargin);
		}
	}
}
