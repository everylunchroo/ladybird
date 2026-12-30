param(
    [Parameter(Mandatory)][string]$CacheFile,
    [Parameter(Mandatory)][string]$StampFile,
    [Parameter(Mandatory)][string]$VsDevCmd
)

$ErrorActionPreference = 'Stop'
$preSet = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
foreach ($entry in ($env:LADYBIRD_PRE_PATH -split ';')) {
    $trimmed = $entry.Trim().TrimEnd('\')
    if ($trimmed) { [void]$preSet.Add($trimmed) }
}
$addedPath = New-Object System.Collections.Generic.List[string]
foreach ($entry in ($env:PATH -split ';')) {
    $trimmed = $entry.Trim()
    if ($trimmed -and -not $preSet.Contains($trimmed.TrimEnd('\'))) {
        $addedPath.Add($trimmed)
    }
}

$names = @(
    'INCLUDE', 'LIB', 'LIBPATH',
    'VCToolsInstallDir', 'VCToolsRedistDir', 'VCToolsVersion',
    'VCIDEInstallDir', 'VCINSTALLDIR', 'VSINSTALLDIR', 'VisualStudioVersion',
    'WindowsSdkDir', 'WindowsSdkBinPath', 'WindowsSdkVerBinPath',
    'WindowsSDKVersion', 'WindowsSDKLibVersion',
    'UniversalCRTSdkDir', 'UCRTVersion',
    'DevEnvDir', 'Platform', 'CommandPromptType',
    'VSCMD_ARG_app_plat', 'VSCMD_ARG_HOST_ARCH', 'VSCMD_ARG_TGT_ARCH', 'VSCMD_VER',
    'FrameworkDir', 'FrameworkDir64', 'FrameworkVersion', 'FrameworkVersion64',
    '__DOTNET_ADD_64BIT', '__DOTNET_PREFERRED_BITNESS'
)

$lines = New-Object System.Collections.Generic.List[string]
if ($addedPath.Count -gt 0) {
    $esc = ($addedPath -join ';') -replace '%', '%%'
    $lines.Add("set `"PATH=$esc;%PATH%`"")
}
foreach ($name in $names) {
    $val = [Environment]::GetEnvironmentVariable($name)
    if ($null -ne $val -and $val.Length -gt 0) {
        $esc = $val -replace '%', '%%'
        $lines.Add("set `"$name=$esc`"")
    }
}

$tmp = "$CacheFile.$PID"
[IO.File]::WriteAllLines($tmp, $lines, [Text.Encoding]::ASCII)
Move-Item -LiteralPath $tmp -Destination $CacheFile -Force
$stampInfo = Get-Item -LiteralPath $VsDevCmd
[IO.File]::WriteAllText($StampFile, "$($stampInfo.FullName)|$($stampInfo.LastWriteTimeUtc.Ticks)", [Text.Encoding]::ASCII)
