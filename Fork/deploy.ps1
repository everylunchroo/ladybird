# Fast runtime-only build, zero-copy stage, and optional live takeover handoff for Ladybird on Windows.
# Builds only the 14 runtime browser executables + runtime resources (skipping ~70 test binaries), stages via
# NTFS hardlinks + atomic junction swap (<150ms), and optionally triggers seamless live handoff on a running browser.
#
#   powershell -ExecutionPolicy Bypass -File Fork\deploy.ps1 [-SkipBuild] [-Live] [-Target D:\Programs\Ladybird]
param(
    [string]$Repo = (Split-Path $PSScriptRoot -Parent),
    [string]$Preset = 'Release',
    [string]$Target = $(if ($env:LADYBIRD_INSTALL_DIR) { $env:LADYBIRD_INSTALL_DIR } else { 'D:\Programs\Ladybird' }),
    [switch]$SkipBuild,
    [switch]$Live,
    [switch]$RefreshShared
)

$ErrorActionPreference = 'Stop'
$swAll = [Diagnostics.Stopwatch]::StartNew()
$buildDir = Join-Path $Repo "Build\$($Preset.ToLowerInvariant())"
$envScript = Join-Path $PSScriptRoot 'env.cmd'

$runtimeTargets = @(
    'ladybird.exe',
    'ladybird-hub.exe',
    'ladybird-render.exe',
    'ladybird-net.exe',
    'ladybird-gpu.exe',
    'ladybird-image.exe',
    'ladybird-audio.exe',
    'ladybird-media.exe',
    'ladybird-video.exe',
    'ladybird-camera.exe',
    'ladybird-screen.exe',
    'ladybird-webrtc.exe',
    'ladybird-probe.exe',
    'ladybird-driver.exe',
    'ladybird_build_resource_files'
)

$buildMs = 0
if (-not $SkipBuild) {
    $swBuild = [Diagnostics.Stopwatch]::StartNew()
    $targetArgs = $runtimeTargets -join ' '
    & cmd /c "`"$envScript`" ninja -C `"$buildDir`" $targetArgs"
    if ($LASTEXITCODE -ne 0) {
        Write-Host "deploy: FAILED: ninja runtime build exited with $LASTEXITCODE"
        exit $LASTEXITCODE
    }
    $swBuild.Stop()
    $buildMs = $swBuild.ElapsedMilliseconds
}

$swInstall = [Diagnostics.Stopwatch]::StartNew()
$installParams = @{
    Repo = $Repo
    Preset = $Preset
    Target = $Target
}
if ($RefreshShared) { $installParams.RefreshShared = $true }
& (Join-Path $PSScriptRoot 'install.ps1') @installParams
if ($LASTEXITCODE -ne 0) {
    Write-Host "deploy: FAILED: install.ps1 exited with $LASTEXITCODE"
    exit $LASTEXITCODE
}
$swInstall.Stop()

if ($Live) {
    $currentExe = Join-Path $Target 'current\bin\ladybird.exe'
    $versionsPrefix = (Join-Path $Target 'versions') + '\'
    $currentPrefix = (Join-Path $Target 'current') + '\'
    $runningModern = @(Get-Process -Name 'ladybird' -ErrorAction SilentlyContinue | Where-Object {
        $_.Path -and (
            $_.Path.StartsWith($versionsPrefix, [StringComparison]::OrdinalIgnoreCase) -or
            $_.Path.StartsWith($currentPrefix, [StringComparison]::OrdinalIgnoreCase)
        )
    })
    if ($runningModern.Count -gt 0 -and (Test-Path -LiteralPath $currentExe)) {
        $token = [Guid]::NewGuid().ToString('N')
        Write-Host "deploy: triggering live takeover handoff (token=$token) via $currentExe"
        Start-Process -FilePath $currentExe -ArgumentList "--live-update-takeover=$token"
    }
    else {
        $legacyPrefix = (Join-Path $Target 'bin') + '\'
        $runningLegacy = @(Get-Process -Name 'ladybird' -ErrorAction SilentlyContinue | Where-Object {
            $_.Path -and $_.Path.StartsWith($legacyPrefix, [StringComparison]::OrdinalIgnoreCase)
        })
        if ($runningLegacy.Count -gt 0) {
            Write-Host "deploy: staged in $currentExe; legacy pre-handoff browser is still open under $legacyPrefix (not touched; reopen via current\bin\ladybird.exe once to enable automatic live handoffs)"
        }
        else {
            Write-Host "deploy: no running Ladybird instance detected; $currentExe is ready to launch"
        }
    }
}

$swAll.Stop()
Write-Host "deploy: done (build=${buildMs}ms install=$($swInstall.ElapsedMilliseconds)ms total=$($swAll.ElapsedMilliseconds)ms)"
