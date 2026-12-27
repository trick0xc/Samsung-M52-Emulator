# Runs the Galaxy M52 5G (SM-M526B) on Windows from PowerShell. From the repository root:
#   powershell -ExecutionPolicy Bypass -File tools\windows\run-m52.ps1 -Firmware boot-inputs\M52
# Closing the window saves the phone and ends the emulator; the next launch opens it where it was. -ColdBoot drops the
# saved state and starts the phone from its disk, like a restart. Arguments the script does not know go to the emulator.
# In the window the mouse is the touchscreen, P is the power key, and Page Up and Page Down are the volume keys.
param([string]$Firmware = "boot-inputs\M52", [switch]$ColdBoot,
      [Parameter(ValueFromRemainingArguments = $true)][string[]]$EmulatorArguments)

. (Join-Path $PSScriptRoot "Common.ps1")
Set-Location (Join-Path $PSScriptRoot "..\..")
[Environment]::CurrentDirectory = (Get-Location).Path

$Exe = "build-windows-m52\dm2q-emu.exe"
if ($env:DM2Q_EXE) { $Exe = $env:DM2Q_EXE }
$RunDir = "run-windows"
if ($env:DM2Q_RUN_DIR) { $RunDir = $env:DM2Q_RUN_DIR }

foreach ($file in @("Image", "dtb-m52.dtb", "ramdisk.cpio", "disk.img", "cmdline")) {
    if (-not (Test-Path -LiteralPath (Join-Path $Firmware $file) -PathType Leaf)) {
        Stop-WithError "Missing $(Join-Path $Firmware $file) (build it with: py tools\build-firmware.py FIRMWARE $Firmware)"
    }
}
if (-not (Test-Path -LiteralPath $Exe -PathType Leaf)) {
    Stop-WithError "Missing ${Exe}: download the dm2q-emu-m52-windows-x64 artifact from GitHub Actions into build-windows-m52\ (see README.md)"
}

New-Item -ItemType Directory -Force -Path $RunDir | Out-Null
$name = Split-Path -Leaf (Resolve-Path -LiteralPath $Firmware).Path
$disk = Join-Path $RunDir "$name-disk.img"
$state = Join-Path $RunDir "$name-state.bin"
$opened = Join-Path $RunDir "$name-state-opened.bin"
$log = Join-Path $RunDir "$name.log"

# One emulator per disk: two would corrupt it.
if (Test-Path -LiteralPath $disk -PathType Leaf) {
    try { [IO.File]::Open((Resolve-Path -LiteralPath $disk).Path, "Open", "ReadWrite", "None").Close() }
    catch { Stop-WithError "$disk is in use: the phone is already running" }
} else {
    Write-Host "Copying $(Join-Path $Firmware 'disk.img') to $disk (first launch only)"
    $python = Find-Python
    if (-not $python) { Stop-WithError "Python 3.8 or later is needed to copy the disk; run tools\windows\setup.ps1" }
    Invoke-Python $python @("tools\windows\copy-disk.py", (Join-Path $Firmware "disk.img"), $disk)
    if ($LASTEXITCODE -ne 0) { Stop-WithError "the disk could not be copied" }
}

# A state is complete only with its header, which the emulator writes last.
function Test-State([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $false }
    $stream = [IO.File]::OpenRead((Resolve-Path -LiteralPath $Path).Path)
    try {
        $header = New-Object byte[] 8
        return ($stream.Read($header, 0, 8) -eq 8) -and ([Text.Encoding]::ASCII.GetString($header) -eq "DM2QSNAP")
    } finally { $stream.Close() }
}

$keybox = "tools\macos\aosp-keybox.xml"
if ($env:DM2Q_KEYBOX) { $keybox = $env:DM2Q_KEYBOX }
$port = "5600"
if ($env:DM2Q_CONTROL_PORT) { $port = $env:DM2Q_CONTROL_PORT }

$arguments = @("--backend", "interpreter", "--display", "window", "--samsung-rkp", "--arm32", "--cores", "8",
               "--kernel", (Join-Path $Firmware "Image"), "--dtb", (Join-Path $Firmware "dtb-m52.dtb"),
               "--initrd", (Join-Path $Firmware "ramdisk.cpio"), "--disk", $disk, "--keybox", $keybox,
               "--append", (Get-Content -LiteralPath (Join-Path $Firmware "cmdline") -Raw).Trim(),
               "--control-socket", "tcp:$port", "--log", "info", "--run-seconds", "0")

if ($ColdBoot -and (Test-Path -LiteralPath $state)) { Remove-Item -LiteralPath $state }
if (Test-State $state) {
    # The disk moves on as soon as the phone runs, so a state is opened once: it must never be loaded again.
    Move-Item -LiteralPath $state -Destination $opened -Force
    $arguments += @("--snapshot-load", $opened, "--snapshot-ignore-disk")
    Write-Host "Opening the phone where it was"
} else {
    Write-Host "Starting the phone. The first boot prepares its apps and takes much longer than the next ones"
}
if ($EmulatorArguments) { $arguments += $EmulatorArguments }

$env:DM2Q_PARALLEL = "1"
if (-not $env:DM2Q_REALTIME) { $env:DM2Q_REALTIME = "12" }
$env:DM2Q_WINDOW_TITLE = "Galaxy M52 5G"
$env:DM2Q_WINDOW_SUSPEND = $state
$env:DM2Q_SNAPSHOT_EXIT = "1"
$splash = Join-Path $Firmware "splash.bmp"
if (Test-Path -LiteralPath $splash) { $env:DM2Q_SPLASH = (Resolve-Path -LiteralPath $splash).Path }

Write-Host "Log: $log. Control socket: tcp:$port (py tools\dm2q-ctl.py --pwbtn ...)"
$quoted = ($arguments | ForEach-Object { '"' + $_ + '"' }) -join " "
$process = Start-Process -FilePath (Resolve-Path -LiteralPath $Exe).Path -ArgumentList $quoted -NoNewWindow -PassThru `
                         -WorkingDirectory (Get-Location).Path -RedirectStandardOutput $log -RedirectStandardError "$log.err"
$null = $process.Handle  # without it Windows PowerShell 5.1 loses the exit code
$process.WaitForExit()

if (Test-State $state) {
    Remove-Item -LiteralPath $opened -ErrorAction SilentlyContinue
    Write-Host "Phone saved to $state"
}
exit $process.ExitCode
