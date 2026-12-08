# Using OpenA2DP

[README](../README.md) | [Build and deploy](BUILD.md) | [Diagnostics](DIAGNOSTICS.md)

Both tools need an elevated prompt. The control device accepts SYSTEM and
Administrators only; the settings window asks for elevation itself.

## Install, update and remove

`OpenA2dpSetup.exe` is the interactive installer. It asks where to put the tools (the default is
`%ProgramFiles%\OpenA2DP`), installs the driver package, the encoder service and both tools, and
starts the service. It never switches a headset: the driver package is staged in the driver store
and a sink stays on the Windows driver until it is chosen below. Setup closes an open settings
window or CLI before replacing their files.

Running setup again updates the existing installation. Settings are kept; headsets already on
OpenA2DP are restarted so they load the new driver, and headsets on the Windows driver are not
touched. An update stops Windows Audio for a moment, which releases an OpenA2DP sink that is
playing and reloads it on the new driver; players are never asked to pause. The update also removes the previous driver package from the driver store; if Windows
still holds it, setup reports it and requests a restart when Windows requires one. Remove OpenA2DP from **Settings > Apps**. The uninstaller returns every OpenA2DP sink to
the Windows driver, removes the package from the driver store, and removes the services, shortcut,
Apps entry and installed files. Saved per-sink settings are kept unless the uninstaller's
**Also delete saved headset settings** box is ticked.

## Switch a sink over

A sink stays on the Windows driver until it is switched. Both tools do the switch
per sink, and neither needs the sink to be on OpenA2DP first:

```powershell
OpenA2dpCtl driver                  # one line per A2DP node and its driver
OpenA2dpCtl driver opena2dp         # take the selected sink over
OpenA2dpCtl driver windows         # hand it back
```

Only that sink's A2DP node is rebound. The other sinks keep the driver they are
on. The node restarts, so an open stream on that sink stops; the window pauses a
player that holds the node and tells you which program it paused. A program that
cannot be paused refuses the switch and leaves the binding alone. If the
driver store holds more than one OpenA2DP package, the newest one is installed.

After a switch, Windows creates a new endpoint for the sink. The sink stays
paired and reconnects through the new driver.

## The settings window

`OpenA2dpConfig.exe` is the short version of the command line:

| Part | Use |
|---|---|
| Sink picker | Select the headset. Each entry shows its address and whether it is connected, playing, suspended or bound to one of the A2DP drivers. |
| Session, Sink, Endpoint, Service, Driver | The same fields as `OpenA2dpCtl status`, split into sections. |
| Codec | Automatic, or one forced codec. |
| SBC, AAC, aptX, aptX LL, aptX HD, LDAC tabs | Every codec's settings, whether or not that codec is playing. |
| **Apply** | Store the selected values for this sink. |
| **Restore defaults** | Clear this sink's stored settings, the same as `OpenA2dpCtl reset`. |
| **Reset counters** | Start a fresh measurement window without interrupting playback. |
| **Details** | Show every status and preference field with its decimal and hex value. |
| **Copy** | Put the report on the clipboard, identical to `OpenA2dpCtl status --verbose`. |
| **Use Windows driver** / **Use OpenA2DP driver** | Move this sink between the two drivers. |

The window refreshes itself, including sinks that start or stop playing while it
is open. A field's tooltip explains the setting it changes; a status row whose
value does not fit its column shows the whole value in the row's tooltip.

`OpenA2dpConfig.exe --theme light|dark` starts the window in that theme for one
run, which is what a shortcut or a screenshot needs. The option does not change
the Windows app theme; without it the window follows it.

## The command line

```text
OpenA2dpCtl [status] [--device <mac|index>] [--verbose]
                     [--watch [--interval <ms>]]
OpenA2dpCtl list
OpenA2dpCtl codec [<auto|sbc|aac|aptx|aptxll|aptxhd|ldac>] [options]
OpenA2dpCtl format [<codec> [<auto|rate> [<1|2>]]]
OpenA2dpCtl driver [<opena2dp|windows>]
OpenA2dpCtl reset
OpenA2dpCtl reset-counters
OpenA2dpCtl version
OpenA2dpCtl help
```

| Command | What it does |
|---|---|
| `status` | AVDTP and media state, codec, sink codecs and formats, the endpoint formats currently listed to Windows, preference, buffers and counters. The default command. |
| `list` | The OpenA2DP devices that are present, with name and address. |
| `codec` | Set the codec preference and codec parameters for this sink. Without a codec name, keep the selection and apply only the flags given. |
| `format` | Show or set the PCM format each codec's streams are played at. |
| `driver` | Show the A2DP driver for each node, or switch this sink. |
| `reset` | Clear the stored codec preference and endpoint format for this sink. |
| `reset-counters` | Zero every status counter, including the latency peak and worst gaps, without stopping the stream. |
| `version` | The driver's version information. |
| `help` | The full command and option text. |

### Selecting a sink

`--device` takes a Bluetooth address (`AA:BB:CC:DD:EE:FF`), a 1-based list index,
or a partial address. One OpenA2DP device is the default when only one is present.

### Codec options

These apply to `codec`:

| Option | Values | Meaning |
|---|---|---|
| `--bitrate <bps>` | 0, or a rate the encoder accepts | AAC bitrate cap; the sink and the media packet still cap it |
| `--bitpool <n>` | 0, or 2..250 | SBC bitpool cap, clamped to the sink's range |
| `--blocks <n>` | 4, 8, 12, 16 | SBC block length |
| `--subbands <n>` | 4, 8 | SBC subbands |
| `--allocation <mode>` | `loudness`, `snr`, `default` | SBC bit allocation |
| `--frames <n>` | 0, or 1..15 | SBC frames per packet; 0 fills the packet |
| `--preroll <ms>` | 0, or 20..200 | Pacing lead for the codec the command names (the codec in use when it names none), except aptX LL, which has a fixed one; 0 is the 60 ms default |
| `--pause-grace <ms>` | 0, or 1000..60000 | How long a paused stream of that codec is kept before it suspends; 0 is the 3 s default |
| `--ldac-quality <q>` | `high`, `standard`, `mobile` | 990, 660 or 330 kbps; local to the encoder |
| `--hd-depth <d>` | 16, 24 | aptX HD's input depth: 16 uses the 16-bit endpoint and expands each sample exactly; 24 lists packed 24-bit |

A value of 0, or `default`, restores the driver default. The sink's advertised
limits still win; a stored value outside them is clamped.

### Status options

| Option | Meaning |
|---|---|
| `--watch` | Refresh the report until interrupted |
| `--interval <ms>` | Refresh period for `--watch` (default 1000) |
| `--verbose` | Append every status and preference field in decimal and hex |

## Settings

Each sink has one text file. The machine default is used only when the sink has no
file of its own:

- `%ProgramData%\OpenA2dp\default.ini` — machine default.
- `%ProgramData%\OpenA2dp\devices\<address>.ini` — settings for that sink.

The file has one section per codec (`[sbc]`, `[aac]`, `[aptx]`, `[aptxhd]`,
`[ldac]`, `[aptxll]`) plus `[general]` for the codec choice, and one `key = value` line under
each. `#` starts a comment. Only values that differ from the driver default are written, so an
untouched sink has no file. A section or key this build does not know is ignored;
a value the driver cannot serve refuses the whole file. `default.ini` is created
by hand and shares the same layout.

| Setting | Section and key | CLI | Values | Default |
|---|---|---|---|---|
| Codec | `[general] codec` | `codec ...` | `auto`, `sbc`, `aac`, `aptx`, `aptxll`, `aptxhd`, `ldac` | `auto` |
| Pacing lead | `[<codec>] prerollMs` | `--preroll` | 0, or 20..200 ms; not aptX LL | 60 ms |
| Pause grace | `[<codec>] pauseGraceMs` | `--pause-grace` | 0, or 1000..60000 ms | 3 s |
| SBC bitpool | `[sbc] bitpool` | `--bitpool` | 0, or 2..250 | sink-selected, capped at 53 |
| SBC block length | `[sbc] blocks` | `--blocks` | 4, 8, 12, 16 | 16 |
| SBC subbands | `[sbc] subbands` | `--subbands` | 4, 8 | 8 |
| SBC allocation | `[sbc] allocation` | `--allocation` | `loudness`, `snr` | `loudness` |
| SBC frames per packet | `[sbc] framesPerPacket` | `--frames` | 0, or 1..15 | 0 (fill the packet) |
| AAC bitrate | `[aac] bitrate` | `--bitrate` | 96000 to 320000, in the encoder's steps | highest the sink and packet accept |
| LDAC quality | `[ldac] quality` | `--ldac-quality` | `high`, `standard`, `mobile` | `high` |
| aptX HD depth | `[aptxhd] bitDepth` | `--hd-depth` | 16, 24 | 16-bit, expanded exactly to 24-bit |
| Rate and channels | `[<codec>] rate`, `[<codec>] channels` | `format` | `auto`, or an offered rate with 1 or 2 channels | auto |

Automatic codec order is LDAC, aptX HD, aptX, AAC, SBC, skipping any codec the
sink does not advertise or whose encoder is not registered. aptX LL is never
automatic because it trades jitter margin for latency; force it with
`codec aptxll` when that trade is the one you want. It sends two-millisecond
records and runs with a fixed pacing lead of one record plus the copy tick;
`--preroll` does not apply to it and is refused when LL is the selected codec. Every
codec keeps its own lead and pause grace, so tuning one never moves another's stream.

## Endpoint formats

Windows plays the first PCM format the endpoint lists. The format picked in
*Sound settings > the endpoint > Advanced* does not reach the driver, so the
endpoint format setting is the only way to choose one.

- **Automatic** offers every rate and channel count the codec can play.
- **A rate and channel count** pins that codec to the one format. While that codec
  runs, it is the only entry in the Windows list.

Pinning also limits a WASAPI exclusive-mode player to that format. Automatic
keeps every sink format available to it. A rate or channel count the sink cannot
serve for the codec in use is refused and nothing is stored; another codec's
entry is stored and used once that codec can play it.

Pinning a format is not the same as forcing a codec: codec parameters never
narrow the endpoint list, while forcing a codec narrows it to what that codec
carries.

## How a change applies

| Change | What happens |
|---|---|
| Codec | The stream closes and configures the new codec on the same connection; the sink stays connected. A codec that lists other PCM formats (aptX HD lists packed 24-bit at depth 24) also reports the jack unplugged briefly, so Windows reopens the endpoint at them |
| A parameter that keeps the codec | Suspend, reconfigure, start; a refused reconfigure falls back to close and rediscover |
| A parameter of a codec not playing | Stored only; the running stream is untouched |
| PCM format | The listed formats are rebuilt and the jack is reported unplugged briefly; Windows rebuilds the endpoint and the stream renegotiates |
| Pacing lead | Used at the next stream start of that codec; the presentation position subtracts the same value. aptX LL keeps its fixed lead |

A format change costs a short silence while Windows rebuilds the endpoint and the
player reopens its stream. A codec or parameter change costs whatever the
renegotiation takes. Tuning a codec the sink is not running costs nothing.

## Recipes

**Best quality on a capable sink**

```powershell
OpenA2dpCtl codec auto
OpenA2dpCtl format ldac 96000 2
```

Use `codec ldac` instead of `auto` to refuse every other codec. If the sink claims
LDAC but stutters at its top rate, try `--ldac-quality standard` or `mobile`.

**Lower latency**

```powershell
OpenA2dpCtl codec sbc --preroll 30 --frames 4
```

The lead is floored at one access unit of the running codec: below that, every
packet would be padded. A lead the sink cannot absorb shows up as rising
`underruns`, not as stable audio.

**One fixed format**

```powershell
OpenA2dpCtl format aac 48000 2
```

**Back to the Windows driver**

```powershell
OpenA2dpCtl driver windows
```

**Start a fresh measurement**

```powershell
OpenA2dpCtl reset-counters
```

Counters are cumulative until this command or a driver reload. The stream and
its settings are untouched.

## Reading the report

`OpenA2dpCtl status` and the window show the same report. It starts with the
session state, then the codec and sink, then the endpoint and service, then the
latency and counters. [Diagnostics](DIAGNOSTICS.md) explains each line and what a
change in it means.
