# Says what a browser that is stuck is doing: finds the Ladybird processes that keep a processor busy and prints where
# the main thread of each one is, twice, so that a loop shows as the same place both times. Nothing is ended or
# changed: a process is paused for a moment while a small dump of its stacks is written.
#
#   pwsh -File Fork\diagnose.ps1 [-ProcessId <id>] [-Bin D:\Programs\Ladybird\bin] [-Frames 25]
#
# The log of the browser's own reports is in %LOCALAPPDATA%\Ladybird\Logs, one file a day; its newest lines are printed
# first. Needs lldb on the PATH.
#
# shortcut: the names come from the build tree's symbol files, which fit only while the installed browser is the build
#           that is in the tree (the script says when it is not), and code written in Rust has no names in a release
#           build. Keep the symbol files with each install, and build Rust with line tables, when that is in the way.
param(
    [int]$ProcessId,
    [string]$Bin = 'D:\Programs\Ladybird\bin',
    [string]$BuildBin = (Join-Path (Split-Path $PSScriptRoot -Parent) 'Build\release\bin'),
    [int]$Frames = 25,
    [int]$SampleSeconds = 3,
    [double]$BusyShareOfOneProcessor = 0.5,
    [int]$LogLines = 15,
    [string]$OutDir = (Join-Path (Split-Path $PSScriptRoot -Parent) 'Build\diagnose')
)

$ErrorActionPreference = 'Stop'

Add-Type -Namespace Diagnose -Name Native -MemberDefinition @'
[DllImport("dbghelp.dll", SetLastError = true)]
public static extern bool MiniDumpWriteDump(IntPtr process, uint pid, Microsoft.Win32.SafeHandles.SafeFileHandle file, uint type, IntPtr exception, IntPtr userStream, IntPtr callback);
'@

function Get-BusyProcesses {
    $processes = @(Get-Process | Where-Object { $_.Path -and $_.Path.StartsWith("$Bin\", [StringComparison]::OrdinalIgnoreCase) })
    $before = @{}
    foreach ($process in $processes) { $before[$process.Id] = $process.CPU }
    Start-Sleep -Seconds $SampleSeconds
    foreach ($process in $processes) {
        $process.Refresh()
        if ($process.HasExited) { continue }
        $share = ($process.CPU - $before[$process.Id]) / $SampleSeconds
        if ($share -ge $BusyShareOfOneProcessor -or ($process.MainWindowHandle -ne 0 -and -not $process.Responding)) {
            [pscustomobject]@{ Process = $process; Share = $share }
        }
    }
}

function Write-MainThreadStack([Diagnostics.Process]$Process, [int]$Number) {
    $dump = Join-Path $OutDir "$($Process.ProcessName)-$($Process.Id)-$Number.dmp"
    $file = [IO.File]::Create($dump)
    try {
        # 0 is MiniDumpNormal: the stacks of the threads and the list of modules, nothing of the heap.
        if (-not [Diagnose.Native]::MiniDumpWriteDump($Process.Handle, $Process.Id, $file.SafeFileHandle, 0, [IntPtr]::Zero, [IntPtr]::Zero, [IntPtr]::Zero)) {
            throw "could not write a dump of process $($Process.Id): error $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
        }
    }
    finally { $file.Dispose() }
    $lines = & lldb --batch -c $dump -o 'thread backtrace 1' 2>&1 | ForEach-Object { "$_" } | Where-Object { $_ -match 'frame #\d+:' }
    Remove-Item $dump -Force
    $lines | Select-Object -First $Frames | ForEach-Object { ($_ -replace '^\s*\*?\s*frame ', '  ' -replace '0x[0-9a-f]{16} ', '') }
}

function Write-SymbolWarning([Diagnostics.Process]$Process) {
    $stale = foreach ($module in $Process.Modules | Where-Object { $_.FileName.StartsWith("$Bin\", [StringComparison]::OrdinalIgnoreCase) }) {
        $built = Join-Path $BuildBin $module.ModuleName
        if (-not (Test-Path $built) -or (Get-FileHash $built).Hash -ne (Get-FileHash $module.FileName).Hash) { $module.ModuleName }
    }
    if ($stale) { "  NOTE: the build tree no longer holds the build of $($stale -join ', '): names in those modules are wrong." }
}

New-Item -ItemType Directory -Force $OutDir | Out-Null

$log = Get-ChildItem (Join-Path $env:LOCALAPPDATA 'Ladybird\Logs') -Filter *.log -ErrorAction SilentlyContinue | Sort-Object Name | Select-Object -Last 1
if ($log) {
    "diagnose: last $LogLines lines of $($log.FullName)"
    Get-Content $log.FullName -Tail $LogLines | ForEach-Object { "  $_" }
}

$targets = if ($ProcessId) { @([pscustomobject]@{ Process = Get-Process -Id $ProcessId; Share = $null }) } else { @(Get-BusyProcesses) }
if (-not $targets) {
    "diagnose: no process from $Bin kept a processor busy for $SampleSeconds s, and the window answers."
    exit 0
}
foreach ($target in $targets) {
    $process = $target.Process
    $share = if ($null -ne $target.Share) { ", $([math]::Round($target.Share * 100)) % of one processor" } else { '' }
    "diagnose: $($process.ProcessName) $($process.Id), started $($process.StartTime.ToString('HH:mm:ss')), $([int]$process.CPU) s of processor time$share"
    Write-SymbolWarning $process
    $first = @(Write-MainThreadStack $process 1)
    Start-Sleep -Seconds 2
    $second = @(Write-MainThreadStack $process 2)
    $first
    if (($first -join "`n") -eq ($second -join "`n")) {
        '  The main thread was at the same place 2 s later: a loop there, or a wait.'
    }
    else {
        '  2 s later the main thread was here:'
        $second
    }
}
