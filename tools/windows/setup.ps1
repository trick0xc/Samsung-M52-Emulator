# One-time setup for running dm2q-emu from PowerShell, without MSYS2. From the repository root:
#   powershell -ExecutionPolicy Bypass -File tools\windows\setup.ps1
# It checks for Python, installs the lz4 package the firmware builder needs, checks memory, and
# looks for build-windows\dm2q-emu.exe.
. (Join-Path $PSScriptRoot "Common.ps1")
Set-Location (Join-Path $PSScriptRoot "..\..")

$GuestRamGiB = 8
$Exe = "build-windows\dm2q-emu.exe"

Write-Host "Python"
$python = Find-Python
if (-not $python) {
    Stop-WithError ("Python 3.8 or later was not found. Install it, for example with`n" +
                    "  winget install -e --id Python.Python.3.12`n" +
                    "then open a new PowerShell window and run this script again.")
}
Write-Host "  using: $($python -join ' ')"

Write-Host "lz4 package for tools\build-firmware.py"
Invoke-Python $python @("-m", "pip", "install", "--user", "--upgrade", "--disable-pip-version-check", "--quiet", "lz4")
if ($LASTEXITCODE -ne 0) { Stop-WithError "pip could not install the lz4 package" }
Invoke-Python $python @("-c", "import lz4.frame")
if ($LASTEXITCODE -ne 0) { Stop-WithError "the lz4 package was installed but cannot be imported" }
Write-Host "  installed"

Write-Host "Memory"
$computer = Get-CimInstance Win32_ComputerSystem
$system = Get-CimInstance Win32_OperatingSystem
$ramGiB = [math]::Round($computer.TotalPhysicalMemory / 1GB)
# TotalVirtualMemorySize is in KiB and counts RAM plus the page file: the commit limit.
$commitGiB = [math]::Round($system.TotalVirtualMemorySize * 1KB / 1GB)
Write-Host "  RAM $ramGiB GiB, RAM plus page file $commitGiB GiB"
if ($commitGiB -lt $GuestRamGiB + 4) {
    Write-Warning ("dm2q-emu commits $GuestRamGiB GiB of guest RAM when it starts. Let Windows manage the page " +
                   "file size (System Properties, Advanced, Performance, Virtual memory) or give it more room.")
}

Write-Host "Emulator"
if (Test-Path -LiteralPath $Exe -PathType Leaf) {
    Write-Host "  found $Exe"
} else {
    Write-Warning ("$Exe is missing. Download the dm2q-emu-windows-x64 artifact from the latest run of the " +
                   "Build workflow (the repository's Actions tab), unzip it and put dm2q-emu.exe in build-windows\.")
}

Write-Host ""
Write-Host "Next steps, from the repository root:"
Write-Host "  $($python -join ' ') tools\build-firmware.py PATH\TO\FIRMWARE.zip boot-inputs\MYFIRMWARE"
Write-Host "  powershell -ExecutionPolicy Bypass -File tools\windows\run-stock.ps1 -Firmware boot-inputs\MYFIRMWARE"
