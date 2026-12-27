# Helpers shared by the Windows PowerShell scripts. They run on Windows PowerShell 5.1, the one
# Windows 10 ships, and on PowerShell 7.

function Stop-WithError([string]$Message) {
    [Console]::Error.WriteLine($Message)
    exit 1
}

# The command line that starts Python 3.8 or later, as an array, or $null. The "python" that
# Windows ships without Python installed only opens the Microsoft Store, so each one is tried.
function Find-Python {
    foreach ($candidate in @("py -3", "python", "python3")) {
        $parts = $candidate.Split(" ")
        if (-not (Get-Command $parts[0] -ErrorAction SilentlyContinue)) { continue }
        $arguments = @($parts | Select-Object -Skip 1) + @("-c", "import sys; print(sys.version_info >= (3, 8))")
        $answer = & $parts[0] @arguments 2>$null
        if ($LASTEXITCODE -eq 0 -and "$answer".Trim() -eq "True") { return ,$parts }
    }
    return $null
}

function Invoke-Python([string[]]$Python, [string[]]$Arguments) {
    $prefix = @($Python | Select-Object -Skip 1)
    & $Python[0] @prefix @Arguments
}
