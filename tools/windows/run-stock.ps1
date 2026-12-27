# Runs dm2q-emu on Windows from PowerShell, without MSYS2. From the repository root:
#   powershell -ExecutionPolicy Bypass -File tools\windows\run-stock.ps1 -Firmware boot-inputs\MYFIRMWARE
# Arguments after -Firmware go to the emulator, e.g. --display headless --run-seconds 600.
# Windows has no hypervisor for ARM64 guests, so the guest runs on the software interpreter and
# the GPU on the software rasteriser. As on the Mac, it runs with Samsung RKP and ARM32 userspace. Run tools\windows\setup.ps1 once first.
param([string]$Firmware = "boot-inputs\stock")

. (Join-Path $PSScriptRoot "Common.ps1")
Set-Location (Join-Path $PSScriptRoot "..\..")

$Exe = "build-windows\dm2q-emu.exe"
$RunDir = "run-windows"

foreach ($file in @("Image", "dtb-dm2q.dtb", "ramdisk.cpio", "disk.img", "cmdline")) {
    if (-not (Test-Path -LiteralPath (Join-Path $Firmware $file) -PathType Leaf)) {
        Stop-WithError "Missing $(Join-Path $Firmware $file) (build it with: py tools\build-firmware.py ZIP $Firmware)"
    }
}
if (-not (Test-Path -LiteralPath $Exe -PathType Leaf)) {
    Stop-WithError "Missing ${Exe}: download the dm2q-emu-windows-x64 artifact from GitHub Actions into build-windows\ (see README.md)"
}

New-Item -ItemType Directory -Force -Path $RunDir | Out-Null
$name = Split-Path -Leaf (Resolve-Path -LiteralPath $Firmware).Path
$disk = Join-Path $RunDir "$name-disk.img"
if (-not (Test-Path -LiteralPath $disk -PathType Leaf)) {
    # NTFS has no copy-on-write clones, so the working disk is a copy that skips the zero blocks.
    Write-Host "Copying $(Join-Path $Firmware 'disk.img') to $disk (first launch only)"
    $python = Find-Python
    if (-not $python) { Stop-WithError "Python 3.8 or later is needed to copy the disk; run tools\windows\setup.ps1" }
    Invoke-Python $python @("tools\windows\copy-disk.py", (Join-Path $Firmware "disk.img"), $disk)
    if ($LASTEXITCODE -ne 0) { Stop-WithError "the disk could not be copied" }
}

$keybox = "tools\macos\aosp-keybox.xml"
if ($env:DM2Q_KEYBOX) { $keybox = $env:DM2Q_KEYBOX }
$port = "5600"
if ($env:DM2Q_CONTROL_PORT) { $port = $env:DM2Q_CONTROL_PORT }
$cores = "8"
if ($env:DM2Q_CORES) { $cores = $env:DM2Q_CORES }

$arguments = @("--backend", "interpreter", "--display", "window", "--samsung-rkp", "--arm32", "--cores", $cores,
               "--kernel", (Join-Path $Firmware "Image"), "--dtb", (Join-Path $Firmware "dtb-dm2q.dtb"),
               "--initrd", (Join-Path $Firmware "ramdisk.cpio"), "--disk", $disk, "--keybox", $keybox,
               "--control-socket", "tcp:$port")
$cmdline = (Get-Content -LiteralPath (Join-Path $Firmware "cmdline") -Raw)
if ($cmdline) { $cmdline = $cmdline.Trim() }
if ($cmdline) {
    # Windows PowerShell 5.1 hands embedded double quotes to programs without escaping them.
    $legacyQuoting = $PSVersionTable.PSVersion.Major -lt 7 -or $PSNativeCommandArgumentPassing -eq "Legacy"
    if ($legacyQuoting) { $cmdline = $cmdline.Replace('"', '\"') }
    $arguments += @("--append", $cmdline)
}
if ($env:DM2Q_CAPTURE -eq "1") { $arguments += @("--display-out", (Join-Path $RunDir "$name-frames")) }

Write-Host "Control socket: tcp:$port (py tools\dm2q-ctl.py --pwbtn ...)"
& $Exe @arguments @args
exit $LASTEXITCODE
