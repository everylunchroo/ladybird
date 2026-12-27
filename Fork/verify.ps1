# Checks that the checked-out tree is safe to push: it builds, the test suite passes, and the browser loads a page.
# Exits 0 only if all three pass. sync.ps1 runs this before every push.
#
# A few of the 24,000 browser tests fail or time out at random when the whole suite runs in parallel. Such a test
# counts as passed only if it then passes every time on its own; anything else fails the run. -SelfTest checks that rule.
param(
    [string]$Repo = (Split-Path $PSScriptRoot -Parent),
    [string]$Preset = 'Release',
    [int]$SmokeTimeoutSeconds = 60,
    [switch]$SelfTest
)

$ErrorActionPreference = 'Stop'

$SmokeMarker = 'fork-smoke-ok'
$WebSuite = 'LibWeb'
$MaxRecheckedTests = 10
$RecheckRepeats = 3
$PerTestTimeoutSeconds = 120
$envScript = Join-Path $PSScriptRoot 'env.cmd'
$buildDir = Join-Path $Repo "Build\$($Preset.ToLowerInvariant())"
$binDir = Join-Path $buildDir 'bin'
$smokePage = ([Uri](Join-Path $PSScriptRoot 'smoke.html')).AbsoluteUri

function Stop-Verify([string]$Message) {
    Write-Host "verify: FAILED: $Message"
    exit 1
}

# Runs a command through env.cmd, echoes its output, and returns the lines. $LASTEXITCODE holds its exit code.
function Invoke-InBuildEnv([string]$Command) {
    & cmd /c "`"$envScript`" $Command" 2>&1 | ForEach-Object { $line = "$_"; Write-Host $line; $line }
}

# Reads the output of a failed test run and returns the browser tests that may be rechecked on their own.
# Failed and timed-out tests both qualify: under full load either can be chance, and a real hang times out alone too.
# Returns $null when the failure is of any other kind: another suite failed, a test crashed, the failed tests
# cannot be read back exactly, or there are too many of them to be chance.
function Get-RecheckCandidates([string[]]$Lines) {
    $failedSuites = @()
    $failedTests = @()
    $summary = $null
    foreach ($line in $Lines) {
        if ($line -match '^\s*\d+ - (\S+) \(') { $failedSuites += $Matches[1] }
        elseif ($line -match '^Pass: \d+, Fail: (\d+), Skipped: \d+, Timeout: (\d+), Crashed: (\d+)') {
            $summary = @{ Unpassed = [int]$Matches[1] + [int]$Matches[2]; Crashed = [int]$Matches[3] }
        }
        elseif ($line -match '^(?:Fail|Timeout): (\S.*)$') { $failedTests += $Matches[1].Trim() }
    }
    $failedTests = @($failedTests | Select-Object -Unique)
    if ($failedSuites.Count -ne 1 -or $failedSuites[0] -ne $WebSuite) { return $null }
    if (-not $summary -or $summary.Crashed -ne 0) { return $null }
    if ($failedTests.Count -eq 0 -or $failedTests.Count -ne $summary.Unpassed) { return $null }
    if ($failedTests.Count -gt $MaxRecheckedTests) { return $null }
    , $failedTests
}

function Invoke-SelfTest {
    $failed = 0
    function Check([bool]$Condition, [string]$What) {
        if ($Condition) { Write-Host "  ok    $What" } else { Write-Host "  FAIL  $What"; Set-Variable failed ($failed + 1) -Scope 1 }
    }
    $flaky = @(
        'Fail: Text/input/a.html', 'Fail: Text/input/b.html',
        'Pass: 24222, Fail: 2, Skipped: 121, Timeout: 0, Crashed: 0',
        'The following tests FAILED:', "`t 43 - LibWeb (Failed)"
    )
    $result = Get-RecheckCandidates $flaky
    Check ($null -ne $result -and $result.Count -eq 2 -and $result[0] -eq 'Text/input/a.html') 'two failed browser tests are rechecked'
    Check ($null -eq (Get-RecheckCandidates ($flaky + "`t 12 - TestAK (Failed)"))) 'another failed suite is not excused'
    $timedOut = @('Timeout: Text/input/c.html') + ($flaky -replace 'Timeout: 0', 'Timeout: 1')
    $result = Get-RecheckCandidates $timedOut
    Check ($null -ne $result -and $result.Count -eq 3 -and $result -contains 'Text/input/c.html') 'a timed-out test is rechecked too'
    Check ($null -eq (Get-RecheckCandidates ($flaky -replace 'Timeout: 0', 'Timeout: 1'))) 'an unnamed timeout is not excused'
    Check ($null -eq (Get-RecheckCandidates ($flaky -replace 'Crashed: 0', 'Crashed: 1'))) 'a crash is not excused'
    Check ($null -eq (Get-RecheckCandidates ($flaky -replace 'Fail: 2,', 'Fail: 3,'))) 'a count mismatch is not excused'
    Check ($null -eq (Get-RecheckCandidates @("`t 43 - LibWeb (Failed)"))) 'a run without a summary is not excused'
    $many = @(1..($MaxRecheckedTests + 1) | ForEach-Object { "Fail: Text/input/$_.html" })
    $many += "Pass: 1, Fail: $($MaxRecheckedTests + 1), Skipped: 0, Timeout: 0, Crashed: 0", "`t 43 - LibWeb (Failed)"
    Check ($null -eq (Get-RecheckCandidates $many)) 'too many failures are not excused'
    if ($failed) { Write-Host "$failed self-test check(s) failed"; exit 1 }
    Write-Host 'verify self-test passed'
    exit 0
}

function Invoke-Build {
    Write-Host 'verify: build'
    Invoke-InBuildEnv "py Meta\ladybird.py build --preset $Preset" | Out-Null
    if ($LASTEXITCODE -ne 0) { Stop-Verify "build exited with $LASTEXITCODE" }
}

# Runs the suites that the ctest arguments select, echoes the output, and returns the lines. $LASTEXITCODE holds
# ctest's exit code.
function Invoke-Suites([string[]]$Selection) {
    Push-Location $Repo
    try {
        & $script:ctest --preset $Preset --test-dir $buildDir --output-on-failure --parallel @Selection 2>&1 |
            ForEach-Object { $line = "$_"; Write-Host $line; $line }
    }
    finally { Pop-Location }
}

# The browser tests keep every core busy for minutes. A suite that starts a browser beside them runs out of its
# 15 seconds, so the other suites run first. Even then such a suite can run out of time beside the others, so the
# suites that fail must pass alone, one after the other, every time. A suite that is broken fails alone too.
function Invoke-Tests {
    $script:ctest = (Invoke-InBuildEnv 'where ctest' 6>$null | Select-Object -First 1)
    $env:LADYBIRD_SOURCE_DIR = $Repo -replace '\\', '/'

    Write-Host "verify: test, the suites other than $WebSuite"
    $lines = Invoke-Suites '-E', "^$WebSuite`$"
    if ($LASTEXITCODE -ne 0) {
        $exitCode = $LASTEXITCODE
        # NB: ctest numbers the suites anew when one is left out, so the suites to run again go by name.
        $failed = @($lines | ForEach-Object { if ($_ -match '^\s*\d+ - (\S+) \(') { [regex]::Escape($Matches[1]) } })
        if ($failed.Count -eq 0) { Stop-Verify "tests outside $WebSuite exited with $exitCode" }
        Write-Host "verify: rechecking $($failed.Count) failed suite(s) alone, $RecheckRepeats times each"
        Push-Location $Repo
        try {
            & $script:ctest --preset $Preset --test-dir $buildDir --output-on-failure -R "^($($failed -join '|'))`$" --repeat "until-fail:$RecheckRepeats" 2>&1 |
                ForEach-Object { Write-Host "$_" }
        }
        finally { Pop-Location }
        if ($LASTEXITCODE -ne 0) { Stop-Verify "tests outside $WebSuite exited with $exitCode, and fail alone too" }
    }

    Write-Host "verify: test, $WebSuite"
    $lines = Invoke-Suites '-R', "^$WebSuite`$"
    if ($LASTEXITCODE -eq 0) { return }
    $exitCode = $LASTEXITCODE

    $candidates = Get-RecheckCandidates $lines
    if ($null -eq $candidates) { Stop-Verify "$WebSuite exited with $exitCode" }

    Write-Host "verify: rechecking $($candidates.Count) failed browser test(s) alone, $RecheckRepeats times each"
    Push-Location (Join-Path $buildDir "Tests\$WebSuite\test-web")
    try {
        foreach ($test in $candidates) {
            & (Join-Path $binDir 'test-web.exe') --per-test-timeout $PerTestTimeoutSeconds --repeat $RecheckRepeats -f $test |
                ForEach-Object { Write-Host "$_" }
            if ($LASTEXITCODE -ne 0) { Stop-Verify "$test also fails on its own" }
        }
    }
    finally { Pop-Location }
}

# The agents' tools reach the browser through the MCP server, so a browser that it cannot drive is not pushed.
function Invoke-ControlServerTest {
    Write-Host 'verify: control server'
    & py -3 (Join-Path $PSScriptRoot 'ladybird-mcp\test_server.py') $binDir
    if ($LASTEXITCODE -ne 0) { Stop-Verify "the MCP server test exited with $LASTEXITCODE" }
}

function Invoke-Smoke {
    Write-Host 'verify: smoke page'
    $output = [IO.Path]::GetTempFileName()
    try {
        $browser = Join-Path $binDir 'ladybird.exe'
        $process = Start-Process $browser -ArgumentList '--temporary-profile', '--headless=text', $smokePage -PassThru -RedirectStandardOutput $output
        if (-not $process.WaitForExit($SmokeTimeoutSeconds * 1000)) {
            $process.Kill($true)
            Stop-Verify "the browser did not finish loading the smoke page in $SmokeTimeoutSeconds seconds"
        }
        $text = Get-Content $output -Raw
        if ("$text" -notmatch [regex]::Escape($SmokeMarker)) { Stop-Verify "smoke page text was '$("$text".Trim())'" }
    }
    finally { Remove-Item $output -ErrorAction SilentlyContinue }
}

if ($SelfTest) { Invoke-SelfTest }

Invoke-Build
Invoke-Tests
Invoke-Smoke
Invoke-ControlServerTest
Write-Host 'verify: passed'
exit 0
