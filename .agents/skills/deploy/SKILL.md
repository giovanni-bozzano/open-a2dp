# Deploy and restore

Elevated prompt, here or in the VM; the script never reboots.

## Deploy
- `scripts/deploy.ps1 -Build` builds, runs CodecTests and deploys here (`-SkipTests` reuses a build).
- `scripts/deploy.ps1 -Vm -Build` runs the same setup executable in the guest from
  `.local/vm.json` (untracked); `-Start` starts a stopped VM, `-Snapshot <name>` reverts to it first.

## Restore
- `scripts/deploy.ps1 -Uninstall` (`-Vm -Uninstall`) runs setup's silent uninstall, which returns
  every sink to `BthA2dp` and removes the package, both services and the test certificate it
  added; the script then checks node, services, package, registry key and `BthA2dp`.
- `pair and connect the sink, then rerun` means a powered-off sink: no node, which the check cannot tell from a failed restore.

## Before a test session
1. Sink paired and connected, `OpenA2dpCtl list` shows it, `sc query OpenA2dpSvc` is RUNNING.
2. Kernel log: the `IHVDRIVER` mask in `Debug Print Filter` (reboot) or `ed
   nt!Kd_IHVDRIVER_Mask 0xF` under WinDbg; capture with `.logopen`. The service writes its
   `[svc]` lines to the same debugger output; there is no log file.
3. Verifier: `verifier /standard /driver OpenA2dp.sys`, reboot, confirm with `verifier /query`;
   `verifier /reset` plus the `Parameters\Wdf` values to stop it.

## When it fails
- Setup hangs in a PnP call: capture with `windbg-deadlock-check`, then revert the VM snapshot.
- Setup exits 1: read `%TEMP%\OpenA2dpSetup.log`; a copy error usually means the service or a tool
  is still running.
