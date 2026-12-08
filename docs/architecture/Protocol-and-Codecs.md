# Protocol and codecs

[Architecture index](README.md) | [Encoder service](Encoder-Service.md) | [Configuration](Codec-Configuration.md)

Canonical definitions live in `common/include/OpenA2dp/`: `Avdtp.h`,
`AvdtpSource.h`, `Rtp.h`, `SbcFrame.h`, `SbcConfig.h`, `AacConfig.h`,
`VendorAptx.h`, `Aptx.h`, `AptxHd.h` and `Ldac.h`. This document explains how
they are used; the headers are authoritative.

## AVDTP source flow

The source drives:

```mermaid
flowchart LR
    DISCOVER["DISCOVER"] --> CAPS["GET_CAPABILITIES"]
    CAPS --> CONFIG["SET_CONFIGURATION"]
    CONFIG --> OPEN["OPEN"]
    OPEN --> START["START"]
```

`SUSPEND`, `CLOSE` and `ABORT` release stream state. The session also accepts a
sink-initiated configuration: a sink that already knows what it wants can
configure the stream without a discovery from the PC.

| Local SEID | Codec | Advertised | Selectable when |
|---|---|---|---|
| 1 | SBC | Always | Always |
| 2 | AAC | Always | The AAC encoder is registered |
| 3 | aptX HD | Always | The aptX HD encoder is registered and the pin can carry 16- or 24-bit stereo |
| 4 | aptX | Always | The aptX encoder is registered and the pin can carry stereo |
| 5 | LDAC | Always | The LDAC encoder is registered, the link carries its payload, and the pin is 44.1 kHz or above in stereo |
| 6 | aptX LL | Always | The aptX LL encoder is registered, the pin is 16-bit stereo, and the codec is forced |

Every SEP stays advertised so the sink can always configure a codec whose
provider is present. Registration controls selection, not advertisement.

## Selection policy

A forced codec wins when it is available. Otherwise the order is:

```text
LDAC > aptX HD > aptX > AAC > SBC
```

aptX LL is deliberately absent from that order: it trades margin for latency, so it is
chosen only when the preference forces it. Its bitstream is classic aptX's, and only the
vendor identity and the buffer levels in its IE differ.

The session scores the sink's candidate SEPs in that order. A sink that rejects a
`SET_CONFIGURATION` moves to the next candidate on the same connection, so a
capable sink that refuses the best codec falls back without a reconnect.

A codec change after `CLOSE` configures the sink SEP the discovery already saw for
the new codec, from the capabilities it advertised, so a connection is discovered
once. That includes a SEP the selection skipped at the time - a codec that was
forced away, or one whose provider registered since - because every advertised SEP
is kept for the whole connection. Only a codec discovery never saw is rediscovered.

A codec the sink does not advertise, or whose provider is not registered, is not
selectable. A late provider registration closes a streaming lower-quality session
and rediscovers; a forced codec is left alone.

Sink-initiated configurations are validated against the matching local SEP. SBC
is checked inside the session. Vendor capabilities are matched by their vendor and
codec IDs, because AVDTP has one codec type for every vendor codec. A forced
codec is enforced there too, on the same terms as in the selection: the sink can
open the connection by itself after a failed discovery, and accepting the codec
it proposes would run it with no renegotiation to correct it.

Configuration the endpoint cannot serve is refused during negotiation, not at
media start: `NotSupportedSamplingFrequency`, `NotSupportedChannelMode`,
`NotSupportedChannels` or `NotSupportedBitRate`. The media-start format check is a
safety net, not the normal path.

## Codec capabilities

| Codec | Rates | Channels | Input depth | Packet payload |
|---|---|---|---|---|
| SBC | 16, 32, 44.1, 48 kHz | mono, dual, stereo, joint stereo | 16-bit | RTP + one-byte SBC header + whole frames |
| AAC-LC | 32, 44.1, 48 kHz | 1 or 2 | 16-bit; packed 24-bit narrowed | RTP + one LATM `AudioMuxElement` |
| aptX | 44.1, 48 kHz | stereo | 16-bit; packed 24-bit narrowed | concatenated 4-byte frames, no RTP header |
| aptX HD | 44.1, 48 kHz | stereo | 16-bit expanded, or packed 24-bit | RTP + concatenated 6-byte frames |
| LDAC | 44.1, 48, 88.2, 96 kHz | stereo | 16-bit or packed 24-bit | RTP + one-byte frame-count header + the encoder's frames |
| aptX LL | 44.1, 48 kHz | stereo | 16-bit | concatenated 4-byte frames, no RTP header |

- **SBC** uses 16 blocks, 8 subbands, joint stereo or loudness by default, with
  the bitpool capped at 53 and the sink's range. At 44.1 kHz that is a 119-byte
  frame; seven frames fit a typical media packet.
- **AAC** runs at the three rates the Media Foundation encoder accepts. It sends
  one access unit per packet, so the bitrate is capped by what one packet carries
  at the endpoint rate and the negotiated MTU.
- **aptX** carries AOSP's packet interval per record, one 2-DH5 packet of audio:
  15 ms at 44.1 kHz (165 or 166 frames, 660 to 664 bytes) and 14 ms at 48 kHz
  (168 frames). A 10 ms record meant 100 sends a second, which a
  link that holds a send for tens of milliseconds cannot catch up with. The 0 to 3
  samples a frame cannot cover are carried into the next record, so the clock does
  not drift. Bitrate is 384 kbps at 48 kHz and 352.8 kbps at 44.1 kHz.
- **aptX HD** also carries ten milliseconds per record, 120 frames at 48 kHz or
  110 or 111 at 44.1 kHz, at 576 kbps and 529.2 kbps.
- **aptX LL** uses the same encoder and concatenated 4-byte frames as classic aptX,
  but its record covers two milliseconds, matching the buffer target its IE asks
  for: 24 frames at 48 kHz, one packet at a time as completions free the ring.
- **LDAC** runs stereo only. Each encode call consumes 128 samples per channel;
  the encoder returns a whole media packet after two, three or six calls,
  depending on the quality mode, so a record covers 256 to 768 samples (about
  5.8 to 17 ms at 44.1 kHz). Its 2-DH5 framing needs 679 bytes of frames behind the payload header,
  so a link that cannot carry that never selects LDAC. Quality mode is local:
  990, 660 or 330 kbps at 48 kHz, and 909, 606 or 303 at 44.1 kHz.

## Packetization

Every path except classic aptX and aptX LL sends RTP version 2 with dynamic payload type 96 and a 12-byte header.
The sequence advances per packet; the timestamp advances by the PCM samples the
packet covers. Up to eight packets are in flight per stream, submitted in order, so the
next packet waits in the transport instead of behind a completion and a work-item run,
and a link that completes each send late - one the controller shares with another
sink - still carries real time. Neither pacer builds a packet past the pacing lead, so
the slots add throughput, not latency.

- SBC adds a one-byte payload header carrying the frame count, then whole frames.


  cap is lower.
- AAC carries exactly one LATM `AudioMuxElement` per packet, with the stream
  configuration inline. Records are never fragmented.


  header.
- LDAC adds a one-byte payload header carrying the frame count in its low four bits,
  as SBC does, then the encoder's frames. A sink reads the count before the frames.
- A service record becomes one packet. The driver never packs two records into
  one packet and never splits a record.

## Media MTU

The driver accepts a media MTU of up to 1562 bytes: the largest AAC access unit the
standard allows, with its LATM and RTP headers, so at that MTU no frame is too


packets. Below it, the AAC bitrate is the highest whose largest frame fits one
packet. The Media Foundation encoder banks bits in quiet passages and spends them on
the next loud onset, so that frame is 230 to 500 bytes over the average; the
measured worst per rate and bitrate is `AacConfig::kWorstPayload`, and at the 895
bytes most sinks grant it allows 160 kbps at 44.1 kHz and 192 kbps at 48 kHz.

The configuration is negotiated before the media channel
exists, so it assumes the 895 bytes most sinks grant. When the channel reports
another MTU, an AAC stream is reconfigured once per connection at the bitrate that
MTU carries, up or down, while it is still `Open` and before `START`. A second
mismatch leaves the stream silent instead of retrying. The reported MTU is kept for
the rest of the connection, so a later codec switch is already fitted to it, and it
is dropped when the connection ends. A service record that is still larger than the
link's payload is dropped as a skip rather than sent.

## PCM depth

24-bit audio is native end to end when aptX HD runs from a packed 24-bit endpoint.
The endpoint lists that depth only while the stream will run aptX HD and its stored
HD depth is 24; the default is the 16-bit endpoint Windows creates reliably, which
aptX HD is fed from. The PCM ring carries the depth of the stream Windows opened:

- **Endpoint format:** 16-bit PCM, or packed 24-bit PCM (`wBitsPerSample = 24`,
  three bytes a sample, sign in bit 23). Packed is the form Windows creates a
  shared-mode 24-bit stream at; a 24-in-32 device format (24 valid bits in a
  32-bit container) is one the audio engine cannot open, because it sizes that stream
  from three-byte samples while the container is four bytes a frame.
- **Ring:** bytes per frame follow the actual stream format, not the channel
  count, and the PCM ring is sized by time at the widest supported format.
- **Encoder seam:** `PcmFormat` carries the depth and `Encode` takes bytes. SBC,
  AAC and classic aptX declare 16-bit input; aptX HD declares 24-in-32, and its
  stream encoder accepts either ring depth.
- **Conversion:** aptX HD consumes four 24-bit samples per channel as
  sign-extended `int32`, and returns 6 bytes per call; a packed 24-bit sample is
  placed in the high three bytes of the word, and a 16-bit sample with one left
  shift by 16. Both expansions are exact. A 24-bit stream that negotiates SBC,
  AAC or classic aptX is narrowed with a rounded, saturating conversion.

For every codec but aptX HD the depth follows the codec, because the Windows
stream format is an input to codec selection, not its result, and Windows picks
any format the endpoint lists. The list therefore carries one depth. aptX HD's
`[aptxhd] bitDepth = 16` (default) or `24` is the opt-in that makes the endpoint
list packed 24-bit; 16-bit input is expanded exactly, so it loses no resolution
the stream had, while 24 keeps a packed 24-bit stream's extra input resolution.

Shared mode mixes in float, so a 24-bit stream makes `audiodg` convert to 24
bits instead of 16; it does not make delivery bit-exact. aptX HD remains a lossy
576 kbps bitstream.

## Code map

| Area | Files |
|---|---|
| AVDTP types and source session | `common/include/OpenA2dp/Avdtp.h`, `AvdtpSource.h` |
| SBC capabilities, frame layout and selection | `common/include/OpenA2dp/SbcConfig.h`, `SbcFrame.h`, `SbcAllocation.h` |
| AAC capabilities and LATM | `common/include/OpenA2dp/AacConfig.h`, `codecs/aac/` |
| aptX and aptX HD vendor IEs | `common/include/OpenA2dp/VendorAptx.h`, `Aptx.h`, `AptxHd.h` |
| LDAC capabilities | `common/include/OpenA2dp/Ldac.h` |
| RTP header | `common/include/OpenA2dp/Rtp.h` |
| PCM depth conversion | `common/include/OpenA2dp/PcmDepth.h` |
| Negotiation and media dispatch | `driver/signaling/SignalingCodec.cpp`, `driver/media/MediaStream.cpp` |
| Packet assembly | `driver/media/MediaPackets.cpp` |
