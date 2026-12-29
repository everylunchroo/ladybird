# Adds Ladybird to the Start menu, the desktop and the programs that start at sign-in.
# Run it once from a normal terminal: powershell -ExecutionPolicy Bypass -File Fork\add-shortcuts.ps1
# (Windows lets no script pin to the taskbar: right-click the running browser's taskbar button for that.)
param([string]$Target = $(if ($env:LADYBIRD_INSTALL_DIR) { $env:LADYBIRD_INSTALL_DIR } else { 'D:\Programs\Ladybird' }))

$ErrorActionPreference = 'Stop'
$currentBrowser = Join-Path $Target 'current\bin\ladybird.exe'
$browser = if (Test-Path $currentBrowser) { $currentBrowser } else { Join-Path $Target 'bin\ladybird.exe' }
if (-not (Test-Path $browser)) { throw "There is no browser in $Target. Run Fork\install.ps1 first." }

$shell = New-Object -ComObject WScript.Shell
$places = @(
    [Environment]::GetFolderPath('Programs'),
    [Environment]::GetFolderPath('Desktop'),
    [Environment]::GetFolderPath('Startup')
)
foreach ($place in $places) {
    $shortcut = $shell.CreateShortcut((Join-Path $place 'Ladybird.lnk'))
    $shortcut.TargetPath = $browser
    $shortcut.WorkingDirectory = Split-Path $browser
    $shortcut.Description = 'Ladybird web browser'
    $shortcut.Save()
    Write-Host "shortcut: $(Join-Path $place 'Ladybird.lnk')"
}
