# Installs the built browser, and the MCP server that drives it, side by side under <Target>\versions\<commit> and
# switches the <Target>\current junction to it. Because each build lives in its own folder, updates land even while
# Ladybird or the MCP driver is running; the running process keeps using its old folder and the next launch uses the
# new one. Legacy top-level bin/share/lib folders are switched to junctions as soon as nothing runs from them.
#
#   pwsh -File Fork\install.ps1 [-Target D:\Programs\Ladybird]
#
# Exit codes: 0 installed (and switched, or staged in current while a legacy install is still running); 1 failed.
param(
    [string]$Repo = (Split-Path $PSScriptRoot -Parent),
    [string]$Preset = 'Release',
    [string]$Target = $(if ($env:LADYBIRD_INSTALL_DIR) { $env:LADYBIRD_INSTALL_DIR } else { 'D:\Programs\Ladybird' })
)

$ErrorActionPreference = 'Stop'
$buildDir = Join-Path $Repo "Build\$($Preset.ToLowerInvariant())"
$commit = (& git -C $Repo rev-parse HEAD).Trim()
$shortCommit = $commit.Substring(0, 12)
$versionsDir = Join-Path $Target 'versions'
$versionDir = Join-Path $versionsDir $shortCommit
$stagingDir = Join-Path $versionsDir "$shortCommit.staging.$PID"
$currentLink = Join-Path $Target 'current'

function Test-IsReparsePoint([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path)) { return $false }
    $item = Get-Item -LiteralPath $Path -Force
    ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0
}

function Set-Junction([string]$LinkPath, [string]$Destination) {
    if (Test-Path -LiteralPath $LinkPath) {
        if (-not (Test-IsReparsePoint $LinkPath)) {
            throw "refused to replace non-junction path '$LinkPath'"
        }
        cmd /c "rmdir `"$LinkPath`"" 2>&1 | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "failed to remove junction '$LinkPath'" }
    }
    New-Item -ItemType Junction -Path $LinkPath -Target $Destination | Out-Null
}

function Get-ProcessesUnder([string]$Folder) {
    $prefix = ($Folder.TrimEnd('\')) + '\'
    @(Get-Process | Where-Object { $_.Path -and $_.Path.StartsWith($prefix, [StringComparison]::OrdinalIgnoreCase) })
}

New-Item -ItemType Directory -Force $versionsDir | Out-Null

# Stage into a fresh folder, then move into versions\<shortCommit> if not locked; if this exact commit is already
# running from versions\<shortCommit>, keep a distinct timestamped suffix so the install still succeeds.
if (Test-Path -LiteralPath $versionDir) {
    if ((Get-ProcessesUnder $versionDir).Count -gt 0) {
        $versionDir = Join-Path $versionsDir "$shortCommit-$(Get-Date -Format yyyyMMddHHmmss)"
    }
    else {
        Remove-Item -LiteralPath $versionDir -Recurse -Force
    }
}

try {
    & cmd /c "`"$(Join-Path $PSScriptRoot 'env.cmd')`" cmake --install `"$buildDir`" --prefix `"$stagingDir`"" | Out-Null
    if ($LASTEXITCODE -ne 0) {
        Write-Host "install: FAILED: cmake --install exited with $LASTEXITCODE"
        exit 1
    }

    New-Item -ItemType Directory -Force (Join-Path $stagingDir 'mcp') | Out-Null
    Copy-Item (Join-Path $PSScriptRoot 'ladybird-mcp\server.py') (Join-Path $stagingDir 'mcp\server.py') -Force
    Set-Content (Join-Path $stagingDir 'version.txt') $commit
    Move-Item -LiteralPath $stagingDir -Destination $versionDir
}
catch {
    if (Test-Path -LiteralPath $stagingDir) { Remove-Item -LiteralPath $stagingDir -Recurse -Force -ErrorAction SilentlyContinue }
    throw
}

# Always update current junction and top-level mcp\server.py (plain script, not locked by running Python).
Set-Junction $currentLink $versionDir
New-Item -ItemType Directory -Force (Join-Path $Target 'mcp') | Out-Null
Copy-Item (Join-Path $PSScriptRoot 'ladybird-mcp\server.py') (Join-Path $Target 'mcp\server.py') -Force
Set-Content (Join-Path $Target 'staged-version.txt') $commit

# Keep top-level bin/share/lib as junctions into the active version so legacy shortcuts and default-browser registry
# entries automatically launch the latest build. If legacy real folders are still locked by an open browser, leave
# them untouched and let the user's next restart (or current\bin shortcuts) pick up the new version.
$legacyFolders = @('bin', 'share', 'lib') | Where-Object { Test-Path -LiteralPath (Join-Path $versionDir $_) }
$legacyRealDir = @($legacyFolders | Where-Object {
    $p = Join-Path $Target $_
    (Test-Path -LiteralPath $p) -and -not (Test-IsReparsePoint $p)
})
$legacyBinLocked = $false
if ($legacyRealDir.Count -gt 0) {
    $legacyBinLocked = (Get-ProcessesUnder (Join-Path $Target 'bin')).Count -gt 0
}

if (-not $legacyBinLocked) {
    foreach ($folder in $legacyFolders) {
        $top = Join-Path $Target $folder
        $dest = Join-Path $versionDir $folder
        if ((Test-Path -LiteralPath $top) -and -not (Test-IsReparsePoint $top)) {
            Remove-Item -LiteralPath $top -Recurse -Force
        }
        Set-Junction $top $dest
    }
    Set-Content (Join-Path $Target 'version.txt') $commit
    Write-Host "install: $commit is live in $Target (versions\$((Split-Path $versionDir -Leaf)))"
}
else {
    Write-Host "install: $commit staged in $currentLink (legacy $Target\bin is in use; close the old Ladybird window to migrate it, or launch via $currentLink\bin\ladybird.exe)"
}

# Prune old unlocked versions, keeping the active version and the most recent previous one for rollback.
$activeName = Split-Path $versionDir -Leaf
$oldVersions = @(Get-ChildItem -LiteralPath $versionsDir -Directory |
    Where-Object { $_.Name -ne $activeName } |
    Sort-Object LastWriteTime -Descending)
$keptPrevious = 0
foreach ($dir in $oldVersions) {
    if ((Get-ProcessesUnder $dir.FullName).Count -gt 0) { continue }
    if ($keptPrevious -lt 1) {
        $keptPrevious++
        continue
    }
    Remove-Item -LiteralPath $dir.FullName -Recurse -Force -ErrorAction SilentlyContinue
}
