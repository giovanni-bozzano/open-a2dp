# Build and deploy

[README](../README.md) | [Using OpenA2DP](USING.md) | [Testing](TESTING.md)

## Prerequisites

- Windows 11 x64.
- Visual Studio 2026 with the v145 C++ toolset and MSBuild.
- The WDK and Windows SDK packages pinned in `Directory.Packages.props`.
- An elevated prompt to install or remove the driver.
- Test signing enabled on any machine that loads the driver. The deploy script
  installs its test certificate in the machine's Root store and the restore path
  removes it.

The solution is x64 only. Debug and Release are the two configurations.

## Build

From a Developer PowerShell for Visual Studio:

```powershell
& MSBuild.exe OpenA2dp.slnx /p:Configuration=Debug /p:Platform=x64
```

Outputs go to `out\x64\<Configuration>\`:

| Output | Built from | Role |
|---|---|---|
| `OpenA2dp.sys` | `driver/` | KMDF/ACX driver, SBC encoder and A2DP transport |
| `OpenA2dpSvc.exe` | `service/` | AAC, aptX, aptX LL, aptX HD and LDAC encoders |
| `OpenA2dpCtl.exe` | `tools/OpenA2dpCtl/` | Command-line control and status |
| `OpenA2dpConfig.exe` | `tools/OpenA2dpConfig/` | Settings window |
| `CodecTests.exe` | `tests/CodecTests/` | Host tests, no hardware needed |

## Continuous build

`.github/workflows/build-setup.yml` builds Release x64 on `windows-2025-vs2026` for every
push, runs `CodecTests.exe`, records SLSA build provenance for `OpenA2dpSetup.exe` and uploads
it as the workflow artifact. The runner carries Visual Studio 2026 and restores the pinned WDK
and SDK packages from NuGet.
The checkout is full-depth because the build number is the commit count.

## Versioning

The product version is the semver in `VERSION`. `scripts/generate-version.ps1` adds the short
commit, the commit count, a dirty flag for tracked changes and the build configuration, and writes `OpenA2dpVersion.h`
and `OpenA2dpVersion.rc` into each project's intermediate directory during the build. Every
binary carries the result, and the driver returns it from `IOCTL_GET_VERSION`:

| Where | Value |
|---|---|
| `FileVersion` | `1.0.0` |
| `ProductVersion` | `1.0.0+g7e02e16`, with `.dirty` when the tree was modified |
| `OpenA2dpCtl version` and the status report | `1.0.0+g7e02e16 (Release, build 508)` |

The package version stays the build timestamp in the INF `DriverVer` (`1.yy.MMdd.HHmm`). PnP
orders packages by it and by the date stamp, and a semver that does not change between
development builds would leave the installed package in place. The deploy script prints both:

```text
Product: 1.0.0+g7e02e16 (build 508, clean)
Package: 1.26.1129.1530 (commit 7e02e16, clean)
```

Bump `VERSION` for a release. A dirty build cannot be reproduced from the commit it names, so
it is not evidence for a hardware test; quote its identity as-is instead. Running
`scripts/generate-version.ps1` without arguments prints the current identity.

Warnings are errors. The vendored encoders are checked separately:

```powershell
.\scripts\check-vendored-encoders.ps1
```

The script compares `codecs/aptx/classic`, `codecs/aptx/hd` and `codecs/ldac`
against their `SHA256SUMS`. `-Update` rewrites the manifests after a deliberate re-vendor;
a normal build never needs it.

## Host tests

`CodecTests.exe` covers the codec math, packet layout, AVDTP negotiation, ring
buffers, frame records, latency arithmetic, configuration parsing and the status
report. It needs no sink and no driver.

```powershell
.\out\x64\Debug\CodecTests.exe
```

Exit code 0 means every test passed. [Testing](TESTING.md) describes the suites
and what they do not cover.

## Deploy

From an elevated prompt:

```powershell
.\scripts\deploy.ps1 -Build
```

`-Build` runs the solution and `CodecTests`, then runs the built setup executable.
Setup owns the update: it stops the encoder service and both tools, stops Windows
Audio so a playing sink can be released, reloads every sink already on OpenA2DP,
replaces the package, service and tools, starts audio and the service again, and
removes the superseded package. It does not touch sinks on the Windows driver and
does not switch a sink.

Setup installs into its registered folder (default `%ProgramFiles%\OpenA2DP`), or
the folder its service already uses; the script prints the folder it verified.
`OpenA2dpCtl.exe` and `OpenA2dpConfig.exe` are run from there, elevated.

| Option | Effect |
|---|---|
| `-Configuration Release` | Use the Release build instead of Debug |
| `-SkipTests` | With `-Build`, skip the host tests |
| `-NoRestart` | Pass `/stage`: install files and stage the package, but do not touch a device |
| `-InstallTimeoutSec <n>` | Limit the guest setup step (default 240 seconds) |
| `-Vm` | Run the same setup executable in the test VM |
| `-Start` | Start the VM if it is stopped |
| `-Snapshot <name>` | Revert the VM to a snapshot before deploying |
| `-VmConfig <file>` | VM settings file; defaults to `.local/vm.json` |
| `-VmRun <path>` | `vmrun.exe` to use |

The VM target needs VMware Tools in the guest. `.local/vm.json` is untracked and
holds the `.vmx` path, the guest credentials and, for an encrypted VM, the VM
password:

```json
{
  "vmx": "test-vm/OpenA2dp.vmx",
  "user": "user",
  "password": "password",
  "vmPassword": "password"
}
```

## Setup

`out\x64\<Configuration>\OpenA2dpSetup.exe` is the self-contained installer. It embeds the
driver package, the encoder service and both tools, so it can be handed out on its own. Run it
elevated; it asks for an install folder, defaulting to `%ProgramFiles%\OpenA2DP`.

For scripted deploys, setup also accepts `/install /silent [/dir <folder>] [/stage]`
`[/trust]` and `/uninstall /silent`. `/stage` installs the files and stages the
package without touching a device; `/trust` accepts this build's test signing
certificate without a prompt. Silent runs write `%TEMP%\OpenA2dpSetup.log`, and a
silent install fails rather than showing a certificate prompt when `/trust` is
missing. `deploy.ps1` uses these switches.

Setup adds the package to the driver store with `pnputil /add-driver` and deliberately omits
`/install`: no headset is switched. Choose headsets afterwards in `OpenA2dpConfig.exe` or with
`OpenA2dpCtl driver opena2dp`. The wizard and its operations live in `tools/OpenA2dpSetup/`;
`scripts/generate-setup-payload.ps1` embeds the build outputs.

Running setup again on the same machine updates the existing installation in place. It keeps the
saved headset settings, replaces the files and service, and restarts only headsets that were
already on OpenA2DP so they load the new driver. Headsets on the Windows driver are not touched.
An update stops Windows Audio and restarts it afterwards, so a sink that is playing is released
and reloaded; players are not asked to pause. Setup also closes an open settings window or CLI
before replacing their files.
After the new package is verified, setup removes the superseded `opena2dp.inf` packages from the
driver store. That cleanup does not use `/uninstall`, so it does not switch or uninstall a sink; if
Windows still holds a package, setup reports it and requests a restart when Windows requires one.

Remove OpenA2DP from **Settings > Apps**. The uninstaller returns every OpenA2DP sink to
`BthA2dp`, removes every `opena2dp.inf` package from the driver store, removes both service
entries, the shortcut, the Apps entry, the test certificate it added and the installed files.
Saved per-sink settings are kept unless **Also delete saved headset settings** is ticked on the
confirmation page. A restart is requested when Windows cannot finish a removal immediately;
setup reports that on the progress page.

## Restore

```powershell
.\scripts\deploy.ps1 -Uninstall
```

Add `-Vm` to restore the test VM. The restore path runs the setup uninstaller
silently; setup returns every OpenA2DP sink to `BthA2dp`, removes every
`opena2dp.inf` package, both service entries, the shortcut, the Apps entry, the
test certificate it added and its installed files. The script then verifies that
no device node, package, service or registry key is left and that a sink is bound
to `BthA2dp`. The built setup stays in `out`, so a redeploy does not need a
rebuild.

The `BthA2dp` check needs the sink paired **and connected**. A powered-off sink
has no node; the script reports `pair and connect the sink, then rerun` rather
than guessing.

## Same build everywhere

The driver, service and tools share one ABI. Deploy all three from the same
build, and rebuild all three after any change to
`common/include/OpenA2dp/Ioctl.h`. The version is checked when a service or tool
attaches, and a mismatch is refused instead of adapted.

## When a build or deploy fails

- **MSBuild or the WDK is missing.** Use a Developer PowerShell from the matching
  Visual Studio install and restore the pinned packages; a user-mode-only build
  cannot produce the driver.
- **`Unable to load DLL 'x86\InfVerif.dll'` or `Failed to locate: stampinf.exe`.**
  The 32-bit MSBuild cannot load the WDK package's 64-bit driver tools; build with
  `MSBuild\Current\Bin\amd64\MSBuild.exe`.
- **The package installs but the sink does not move.** Check the node's bound
  service and problem code with `OpenA2dpCtl driver`; the switch verifies both and
  puts the sink back on the driver it came from when it fails.
- **The driver is still loaded.** The deploy script aborts instead of replacing a
  loaded image. Stop the service and the tools, then retry.
- **A PnP call stops answering.** Do not reboot and do not repeat the call. Keep
  the state for debugging; on a VM, revert the snapshot.
- **The sink is gone after a restore.** Pair and connect it, then rerun the
  restore check; a powered-off sink looks the same as a failed restore.
