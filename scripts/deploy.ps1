<#
.SYNOPSIS
    Deploys OpenA2DP with OpenA2dpSetup.exe, locally or into the test VM.

.DESCRIPTION
    OpenA2dpSetup.exe owns installation, update and removal: it stops the encoder service and
    the companion tools, stops Windows Audio, reloads every sink already on OpenA2dp, replaces
    the package, service and tools, starts audio and the service, and removes the superseded
    package. This script only builds the setup executable, runs it silently, and verifies the
    result. The VM gets the same setup executable, so both targets stay identical.

    Settings are read from .local\vm.json (untracked) unless -VmConfig names another file:
        { "vmx": "test-vm\\OpenA2dp.vmx", "user": "...", "password": "...", "vmPassword": "..." }
    vmx is absolute or relative to the repository root.

.PARAMETER Configuration  Debug (default) or Release.
.PARAMETER Vm             Deploy into the test VM. The options below need it.
.PARAMETER Uninstall      Run setup /uninstall and verify the sink is back on BthA2dp.
.PARAMETER Snapshot       Snapshot to revert to before deploying.
.PARAMETER Build          Build the solution and run CodecTests first.
.PARAMETER Start          Start the VM if it is not running.
.PARAMETER NoRestart      Pass /stage: install files and stage the package, touch no device.
.PARAMETER SkipTests      With -Build, skip CodecTests.
.PARAMETER InstallTimeoutSec  Guest setup limit (default 240).
.PARAMETER VmConfig      VM config JSON (default .local\vm.json).
.PARAMETER VmRun         vmrun.exe (default OPENA2DP_VMRUN, PATH, VMware install folders).
#>
param(
    [ValidateSet('Debug', 'Release')][string]$Configuration = 'Debug',
    [switch]$Vm,
    [switch]$Uninstall,
    [string]$Snapshot,
    [switch]$Build,
    [switch]$Start,
    [switch]$NoRestart,
    [switch]$SkipTests,
    [int]$InstallTimeoutSec = 240,
    [string]$VmConfig,
    [string]$VmRun
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$local = Join-Path $root '.local'
New-Item -ItemType Directory -Force -Path $local | Out-Null

if (-not $Vm -and ($Snapshot -or $Start -or $VmConfig -or $VmRun)) {
    throw 'Snapshot, Start, VmConfig and VmRun need -Vm.'
}
if ($Uninstall -and $NoRestart) { throw '-NoRestart only applies to an install.' }
if (-not $Vm) {
    $principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'An elevated prompt is needed. Re-run from an Administrator console, or use -Vm.'
    }
}

function Resolve-VmRun {
    $candidates = @()
    if ($VmRun) { $candidates += $VmRun }
    if ($env:OPENA2DP_VMRUN) { $candidates += $env:OPENA2DP_VMRUN }
    $onPath = Get-Command 'vmrun.exe' -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($onPath) { $candidates += $onPath.Source }
    foreach ($product in 'VMware Workstation', 'VMware Player') {
        foreach ($rootDir in @($env:ProgramFiles, ${env:ProgramFiles(x86)})) {
            if ($rootDir) { $candidates += Join-Path (Join-Path $rootDir (Join-Path 'VMware' $product)) 'vmrun.exe' }
        }
        foreach ($hive in 'HKLM:\SOFTWARE', 'HKLM:\SOFTWARE\WOW6432Node') {
            $key = Join-Path $hive (Join-Path 'VMware, Inc.' $product)
            $install = (Get-ItemProperty -Path $key -Name InstallPath -ErrorAction SilentlyContinue).InstallPath
            if ($install) { $candidates += Join-Path $install.TrimEnd('\') 'vmrun.exe' }
        }
    }
    foreach ($candidate in $candidates) {
        $path = "$candidate".Trim().Trim('"')
        if ($path -and (Test-Path -LiteralPath $path)) { return (Resolve-Path -LiteralPath $path).Path }
    }
    throw 'vmrun.exe not found. Pass -VmRun, set OPENA2DP_VMRUN, or add it to PATH.'
}

if ($Vm) {
    $vmrun = Resolve-VmRun
    $configPath = if ($VmConfig) { $VmConfig } else { Join-Path $local 'vm.json' }
    if (-not [System.IO.Path]::IsPathRooted($configPath)) { $configPath = Join-Path $root $configPath }
    $configPath = [System.IO.Path]::GetFullPath($configPath)
    if (-not (Test-Path -LiteralPath $configPath)) { throw "Missing $configPath." }
    $config = Get-Content -LiteralPath $configPath -Raw | ConvertFrom-Json
    $vmxPath = "$($config.vmx)".Trim().Trim('"')
    if (-not $vmxPath) { throw "$configPath does not name a vmx." }
    if (-not [System.IO.Path]::IsPathRooted($vmxPath)) { $vmxPath = Join-Path $root $vmxPath }
    $vmxFull = [System.IO.Path]::GetFullPath($vmxPath)
    if (-not (Test-Path -LiteralPath $vmxFull)) { throw "VMX not found: $vmxFull" }
    $vmx = $vmxFull
    $base = @('-T', 'ws')
    if ($config.vmPassword) { $base += @('-vp', $config.vmPassword) }
    $auth = $base + @('-gu', $config.user, '-gp', $config.password)
}

function Invoke-VmRun([string]$What, [string[]]$Arguments) {
    & $vmrun @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$What failed (vmrun exit $LASTEXITCODE)." }
}
function Try-VmRun([string[]]$Arguments) {
    & $vmrun @Arguments 2>&1 | Out-Null
    return $LASTEXITCODE
}
function Test-VmRunning {
    $lines = & $vmrun -T ws list 2>$null |
        Where-Object { $_ -and $_ -notmatch '^Total running VMs:' } |
        ForEach-Object { $_.Trim() }
    return [bool]($lines | Where-Object { [System.IO.Path]::GetFullPath($_) -ieq $vmxFull })
}
function Wait-VmRunning([bool]$Running, [int]$TimeoutSeconds = 180) {
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        if ((Test-VmRunning) -eq $Running) { return }
        Start-Sleep -Seconds 2
    }
    throw "Timed out waiting for the VM to be $(if ($Running) { 'running' } else { 'stopped' })."
}
function Wait-VmTools([int]$TimeoutSeconds = 180) {
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        $state = (& $vmrun @base checkToolsState $vmx 2>$null | Out-String).Trim()
        if ($LASTEXITCODE -eq 0 -and $state -eq 'running') { return }
        Start-Sleep -Seconds 3
    }
    throw 'Timed out waiting for VMware Tools.'
}
function Get-GuestFile([string]$GuestPath, [string]$HostPath) {
    Remove-Item $HostPath -ErrorAction SilentlyContinue
    return ((Try-VmRun ($auth + @('CopyFileFromGuestToHost', $vmx, $GuestPath, $HostPath))) -eq 0 -and (Test-Path $HostPath))
}

if ($Build) {
    $pf86 = ${env:ProgramFiles(x86)}
    if (-not $pf86) { throw 'ProgramFiles(x86) is not defined.' }
    $vswhere = Join-Path $pf86 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path $vswhere)) { throw "vswhere.exe not found: $vswhere" }
    $msbuild = & $vswhere -latest -products '*' -requires Microsoft.Component.MSBuild `
        -find 'MSBuild\**\Bin\amd64\MSBuild.exe' | Select-Object -First 1
    if (-not $msbuild) { throw '64-bit MSBuild not found.' }
    Write-Host "Building $Configuration x64..."
    & $msbuild (Join-Path $root 'OpenA2dp.slnx') /restore /p:Configuration=$Configuration /p:Platform=x64 /m /v:m /nologo
    if ($LASTEXITCODE -ne 0) { throw "Build failed ($LASTEXITCODE)." }
    if (-not $SkipTests) {
        $tests = Join-Path $root "out\x64\$Configuration\CodecTests.exe"
        if (-not (Test-Path $tests)) { throw "CodecTests not found: $tests" }
        Write-Host 'Running CodecTests...'
        & $tests
        if ($LASTEXITCODE -ne 0) { throw "CodecTests failed ($LASTEXITCODE)." }
    }
}

$setup = Join-Path $root "out\x64\$Configuration\OpenA2dpSetup.exe"
if (-not (Test-Path -LiteralPath $setup)) { throw "Missing $setup; build first." }

function Get-InstalledDir {
    $key = Get-ItemProperty 'HKLM:\SOFTWARE\OpenA2DP' -ErrorAction SilentlyContinue
    if ($key -and $key.InstallDir) { return $key.InstallDir }
    $svc = Get-CimInstance Win32_Service -Filter "Name='OpenA2dpSvc'" -ErrorAction SilentlyContinue
    if ($svc -and $svc.PathName) { return Split-Path -Parent ($svc.PathName.Trim('"')) }
    return $null
}

if (-not $Vm) {
    $setupLog = Join-Path $env:TEMP 'OpenA2dpSetup.log'
    function Show-SetupLog {
        if (Test-Path -LiteralPath $setupLog) {
            Write-Host '--- OpenA2dpSetup.log ---'
            Get-Content -LiteralPath $setupLog | ForEach-Object { Write-Host $_ }
        }
    }
    function Invoke-Setup([string[]]$Arguments, [int[]]$Accept = @(0)) {
        Remove-Item -LiteralPath $setupLog -ErrorAction SilentlyContinue
        $p = Start-Process -FilePath $setup -ArgumentList $Arguments -Wait -PassThru
        if ($p.ExitCode -notin $Accept) {
            Show-SetupLog
            throw "OpenA2dpSetup.exe failed (exit $($p.ExitCode))."
        }
    }

    if ($Uninstall) {
        # Silent uninstall exits with Inno's code 1; its cleanup helper finishes after the setup
        # process has exited and removes the registry key last.
        Invoke-Setup @('/uninstall', '/silent') -Accept @(0, 1)
        $deadline = (Get-Date).AddSeconds(60)
        while ((Get-Date) -lt $deadline) {
            if (-not (Get-Service OpenA2dpSvc -ErrorAction SilentlyContinue) -and
                -not (Get-ItemProperty 'HKLM:\SOFTWARE\OpenA2DP' -ErrorAction SilentlyContinue)) { break }
            Start-Sleep -Milliseconds 500
        }
        Show-SetupLog
        $problems = @()
        if (@(Get-CimInstance Win32_PnPEntity -Filter "Service='OpenA2dp'" -ErrorAction SilentlyContinue).Count -gt 0) {
            $problems += 'an OpenA2DP device node remains'
        }
        foreach ($name in 'OpenA2dp', 'OpenA2dpSvc') {
            if ((& sc.exe query $name 2>&1 | Out-String) -notmatch '1060') {
                $problems += "the $name service is still registered"
            }
        }
        if ((& pnputil.exe /enum-drivers 2>&1 | Out-String) -match 'opena2dp\.inf') {
            $problems += 'the package is still in the driver store'
        }
        if (Get-ItemProperty 'HKLM:\SOFTWARE\OpenA2DP' -ErrorAction SilentlyContinue) {
            $problems += 'the registry key remains'
        }
        if (@(Get-CimInstance Win32_PnPEntity -Filter "Service='BthA2dp'" -ErrorAction SilentlyContinue).Count -eq 0) {
            $problems += 'no sink is bound to BthA2dp'
        }
        if ($problems.Count -gt 0) { throw "Restore check failed: $($problems -join '; ')" }
        Write-Host 'Restore check passed. The sink is back on BthA2dp.'
        return
    }

    $arguments = @('/install', '/silent', '/trust')
    if ($NoRestart) { $arguments += '/stage' }
    Invoke-Setup $arguments
    Show-SetupLog
    $service = Get-Service OpenA2dpSvc -ErrorAction SilentlyContinue
    if (-not $service -or $service.Status -ne 'Running') { throw 'OpenA2dpSvc is not running after setup.' }
    $installedDir = Get-InstalledDir
    if (-not $installedDir) { throw 'Setup did not register an install folder.' }
    $installedSys = Join-Path $installedDir 'OpenA2dp.sys'
    if (-not (Test-Path -LiteralPath $installedSys)) { throw "Missing $installedSys after setup." }
    $version = (Get-Item -LiteralPath $installedSys).VersionInfo.ProductVersion
    if ($NoRestart) {
        Write-Host "Staged $version in $installedDir; the device was left untouched."
    } else {
        Write-Host "Deployment complete. OpenA2DP $version is running from $installedDir."
    }
    return
}

# ---------- VM deploy ----------
if ($Snapshot) {
    if (Test-VmRunning) {
        Write-Host "Stopping the VM before reverting snapshot '$Snapshot'..."
        Invoke-VmRun 'Stopping the VM' ($base + @('stop', $vmx, 'hard'))
        Wait-VmRunning -Running $false
    }
    Write-Host "Reverting to snapshot '$Snapshot'..."
    Invoke-VmRun 'Reverting the snapshot' ($base + @('revertToSnapshot', $vmx, $Snapshot))
    Invoke-VmRun 'Starting the VM' ($base + @('start', $vmx))
}
if (-not (Test-VmRunning)) {
    if (-not $Start) { throw 'The VM is not running. Use -Start or start it manually.' }
    Write-Host 'Starting the VM...'
    Invoke-VmRun 'Starting the VM' ($base + @('start', $vmx))
}
Wait-VmRunning -Running $true
Write-Host 'Waiting for VMware Tools...'
Wait-VmTools

[void](Try-VmRun ($auth + @('createDirectoryInGuest', $vmx, 'C:\OpenA2dp')))
foreach ($f in 'result.txt', 'setup.log') {
    [void](Try-VmRun ($auth + @('deleteFileInGuest', $vmx, "C:\OpenA2dp\$f")))
}
$guestSetup = 'C:\OpenA2dp\OpenA2dpSetup.deploy.exe'
if ((Try-VmRun ($auth + @('CopyFileFromHostToGuest', $vmx, $setup, $guestSetup))) -ne 0) {
    throw 'Copying the setup executable to the guest failed.'
}

$wrapper = @'
param([switch]$Uninstall, [switch]$Stage)
$ErrorActionPreference = 'Stop'
$setupArgs = if ($Uninstall) { @('/uninstall', '/silent') } else { @('/install', '/silent', '/trust') }
if ($Stage) { $setupArgs += '/stage' }
$p = Start-Process -FilePath 'C:\OpenA2dp\OpenA2dpSetup.deploy.exe' -ArgumentList $setupArgs -Verb RunAs -Wait -PassThru
$code = $p.ExitCode
if ($Uninstall) {
    # The cleanup helper finishes after setup exits and removes the registry key last.
    $deadline = (Get-Date).AddSeconds(60)
    $settled = $false
    while ((Get-Date) -lt $deadline) {
        if (-not (Get-Service OpenA2dpSvc -ErrorAction SilentlyContinue) -and
            -not (Get-ItemProperty 'HKLM:\SOFTWARE\OpenA2DP' -ErrorAction SilentlyContinue)) { $settled = $true; break }
        Start-Sleep -Milliseconds 500
    }
    $code = if ($settled) { 0 } else { 1 }
}
Set-Content -Path 'C:\OpenA2dp\result.txt' -Value $code -Encoding Ascii
$log = Join-Path $env:TEMP 'OpenA2dpSetup.log'
if (Test-Path $log) { Copy-Item $log 'C:\OpenA2dp\setup.log' -Force }
exit $code
'@
$wrapperPath = Join-Path $local 'install.ps1'
Set-Content -Path $wrapperPath -Value $wrapper -Encoding ascii
Invoke-VmRun 'Copying the guest launcher' ($auth + @('CopyFileFromHostToGuest', $vmx, $wrapperPath, 'C:\OpenA2dp\install.ps1'))

$command = 'powershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\OpenA2dp\install.ps1'
if ($Uninstall) { $command += ' -Uninstall' }
elseif ($NoRestart) { $command += ' -Stage' }
$cmdPath = Join-Path $local 'install.cmd'
Set-Content -Path $cmdPath -Encoding ascii -Value @('@echo off', $command, 'exit /b %errorlevel%')
Invoke-VmRun 'Copying the guest command' ($auth + @('CopyFileFromHostToGuest', $vmx, $cmdPath, 'C:\OpenA2dp\install.cmd'))

Write-Host 'Running setup in the guest...'
Invoke-VmRun 'Starting the guest setup' ($auth + @('runProgramInGuest', $vmx, '-noWait', 'C:\Windows\System32\cmd.exe', '/c C:\OpenA2dp\install.cmd'))

$resultPath = Join-Path $local 'result.txt'
$logPath = Join-Path $local 'setup.log'
$deadline = (Get-Date).AddSeconds($InstallTimeoutSec)
$resultText = $null
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Seconds 3
    if (Get-GuestFile 'C:\OpenA2dp\result.txt' $resultPath) {
        $resultText = "$(Get-Content $resultPath -Raw)".Trim()
        if ($resultText) { break }
    }
}
if (-not $resultText) {
    throw "The guest setup did not finish within ${InstallTimeoutSec}s. The guest was left as it is."
}
[void](Get-GuestFile 'C:\OpenA2dp\setup.log' $logPath)
if (Test-Path -LiteralPath $logPath) {
    Write-Host '--- guest OpenA2dpSetup.log ---'
    Get-Content -LiteralPath $logPath | ForEach-Object { Write-Host $_ }
}
if ($resultText -ne '0') { throw "Guest setup failed (exit $resultText)." }
if ($Uninstall) {
    Write-Host 'Restore check passed. The guest setup removed OpenA2DP.'
} elseif ($NoRestart) {
    Write-Host 'Deployment complete. The package is staged; the device was left untouched.'
} else {
    Write-Host 'Deployment complete. The guest setup updated OpenA2DP.'
}
