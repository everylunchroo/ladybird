# Checks that the checked-out tree is safe to push: it builds, the test suite passes, and the browser loads a page.
# Exits 0 only if all three pass. sync.ps1 runs this before every push.
param(
    [string]$Repo = (Split-Path $PSScriptRoot -Parent),
    [string]$Preset = 'Release',
    [int]$SmokeTimeoutSeconds = 60
)

$ErrorActionPreference = 'Stop'

$SmokeMarker = 'fork-smoke-ok'
$envScript = Join-Path $PSScriptRoot 'env.cmd'
$browser = Join-Path $Repo "Build\$($Preset.ToLowerInvariant())\bin\ladybird.exe"
$smokePage = ([Uri](Join-Path $PSScriptRoot 'smoke.html')).AbsoluteUri

function Stop-Verify([string]$Message) {
    Write-Host "verify: FAILED: $Message"
    exit 1
}

function Invoke-Ladybird([string]$Command) {
    Write-Host "verify: $Command"
    & cmd /c "`"$envScript`" py Meta\ladybird.py $Command --preset $Preset"
    if ($LASTEXITCODE -ne 0) { Stop-Verify "$Command exited with $LASTEXITCODE" }
}

Invoke-Ladybird 'build'
Invoke-Ladybird 'test'

Write-Host 'verify: smoke page'
$output = [IO.Path]::GetTempFileName()
try {
    $process = Start-Process $browser -ArgumentList '--headless=text', $smokePage -PassThru -RedirectStandardOutput $output
    if (-not $process.WaitForExit($SmokeTimeoutSeconds * 1000)) {
        $process.Kill($true)
        Stop-Verify "the browser did not finish loading the smoke page in $SmokeTimeoutSeconds seconds"
    }
    $text = Get-Content $output -Raw
    if ("$text" -notmatch [regex]::Escape($SmokeMarker)) { Stop-Verify "smoke page text was '$("$text".Trim())'" }
}
finally {
    Remove-Item $output -ErrorAction SilentlyContinue
}

Write-Host 'verify: passed'
exit 0
