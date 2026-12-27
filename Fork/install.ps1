# Copies the built browser, and the MCP server that drives it, to a folder of its own. The browser the user runs every
# day starts from there, so that a build never has to replace files that are in use.
#
#   pwsh -File Fork\install.ps1 [-Target D:\Programs\Ladybird]
#
# Exit codes: 0 installed, or skipped because the installed browser is running; 1 failed.
param(
    [string]$Repo = (Split-Path $PSScriptRoot -Parent),
    [string]$Preset = 'Release',
    [string]$Target = $(if ($env:LADYBIRD_INSTALL_DIR) { $env:LADYBIRD_INSTALL_DIR } else { 'D:\Programs\Ladybird' })
)

$ErrorActionPreference = 'Stop'
$buildDir = Join-Path $Repo "Build\$($Preset.ToLowerInvariant())"

# shortcut: an update waits for a moment when the browser is closed. Install side by side and switch over if the
# browser is open so much that updates rarely land.
$running = Get-Process | Where-Object { $_.Path -and $_.Path.StartsWith("$Target\", [StringComparison]::OrdinalIgnoreCase) }
if ($running) {
    Write-Host "install: skipped, Ladybird is running from $Target. Close it and run this again."
    exit 0
}

& cmd /c "`"$(Join-Path $PSScriptRoot 'env.cmd')`" cmake --install `"$buildDir`" --prefix `"$Target`"" | Out-Null
if ($LASTEXITCODE -ne 0) {
    Write-Host "install: FAILED: cmake --install exited with $LASTEXITCODE"
    exit 1
}

New-Item -ItemType Directory -Force (Join-Path $Target 'mcp') | Out-Null
Copy-Item (Join-Path $PSScriptRoot 'ladybird-mcp\server.py') (Join-Path $Target 'mcp\server.py') -Force
$commit = & git -C $Repo rev-parse HEAD
Set-Content (Join-Path $Target 'version.txt') $commit
Write-Host "install: $commit is in $Target"
