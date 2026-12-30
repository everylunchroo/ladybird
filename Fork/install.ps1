# Near-instant zero-copy NTFS hardlink installer for Ladybird on Windows.
# Stages each build into <Target>\versions\<commit> using hardlinks for unchanged binaries, third-party DLLs, and
# resources, copies only changed first-party binaries in parallel, and atomically repoints <Target>\current in place
# via FSCTL_SET_REPARSE_POINT (no absent-junction window).
#
#   powershell -ExecutionPolicy Bypass -File Fork\install.ps1 [-Target D:\Programs\Ladybird] [-Full] [-RefreshShared]
#
# Exit codes: 0 installed/staged; 1 failed.
param(
    [string]$Repo = (Split-Path $PSScriptRoot -Parent),
    [string]$Preset = 'Release',
    [string]$Target = $(if ($env:LADYBIRD_INSTALL_DIR) { $env:LADYBIRD_INSTALL_DIR } else { 'D:\Programs\Ladybird' }),
    [switch]$Full,
    [switch]$RefreshShared,
    [switch]$SkipLegacyMigration
)

$ErrorActionPreference = 'Stop'
$swTotal = [Diagnostics.Stopwatch]::StartNew()

$buildDir = Join-Path $Repo "Build\$($Preset.ToLowerInvariant())"
$commit = (& git -C $Repo rev-parse HEAD).Trim()
$shortCommit = $commit.Substring(0, 12)
$versionsDir = Join-Path $Target 'versions'
$sharedDir = Join-Path $Target 'shared'
$versionDir = Join-Path $versionsDir $shortCommit
$stagingDir = Join-Path $versionsDir "$shortCommit.staging.$PID"
$currentLink = Join-Path $Target 'current'

$fastDeployDll = Join-Path $sharedDir 'FastDeploy.v1.dll'
if (-not ('LadybirdFastDeploy' -as [type])) {
    if (Test-Path -LiteralPath $fastDeployDll) {
        [void][Reflection.Assembly]::LoadFrom($fastDeployDll)
    }
    else {
        New-Item -ItemType Directory -Force $sharedDir | Out-Null
        $tmpDll = "$fastDeployDll.tmp.$PID"
        $code = @"
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Threading;
using System.Threading.Tasks;

public sealed class StageSummary {
    public int HardlinkedShared;
    public int HardlinkedFirstParty;
    public int CopiedFirstParty;
    public int HardlinkedResources;
    public int CopiedResources;
    public long BytesCopied;
    public string ManifestLines;
}

public static class LadybirdFastDeploy {
    private const uint GENERIC_WRITE = 0x40000000;
    private const uint FILE_SHARE_ALL = 0x00000007;
    private const uint OPEN_EXISTING = 3;
    private const uint FILE_FLAG_BACKUP_SEMANTICS = 0x02000000;
    private const uint FILE_FLAG_OPEN_REPARSE_POINT = 0x00200000;
    private const uint FSCTL_SET_REPARSE_POINT = 0x000900A4;
    private const uint IO_REPARSE_TAG_MOUNT_POINT = 0xA0000003;
    private const uint MOVEFILE_REPLACE_EXISTING = 0x00000001;
    private const uint MOVEFILE_WRITE_THROUGH = 0x00000008;

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr CreateFileW(
        string lpFileName, uint dwDesiredAccess, uint dwShareMode,
        IntPtr lpSecurityAttributes, uint dwCreationDisposition,
        uint dwFlagsAndAttributes, IntPtr hTemplateFile);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool DeviceIoControl(
        IntPtr hDevice, uint dwIoControlCode,
        byte[] lpInBuffer, int nInBufferSize,
        IntPtr lpOutBuffer, int nOutBufferSize,
        out int lpBytesReturned, IntPtr lpOverlapped);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool CloseHandle(IntPtr hObject);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool CreateHardLinkW(string lpFileName, string lpExistingFileName, IntPtr lpSecurityAttributes);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool MoveFileExW(string lpExistingFileName, string lpNewFileName, uint dwFlags);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern uint GetFinalPathNameByHandleW(IntPtr hFile, StringBuilder lpszFilePath, uint cchFilePath, uint dwFlags);

    public static void SetJunctionAtomic(string linkPath, string targetPath) {
        string fullTarget = Path.GetFullPath(targetPath);
        if (fullTarget.Length > 3) fullTarget = fullTarget.TrimEnd('\\');

        if (!Directory.Exists(linkPath)) {
            Directory.CreateDirectory(linkPath);
        }

        IntPtr handle = CreateFileW(
            linkPath, GENERIC_WRITE, FILE_SHARE_ALL, IntPtr.Zero,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, IntPtr.Zero);
        if (handle == new IntPtr(-1))
            throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateFileW failed on " + linkPath);

        try {
            byte[] subBytes = Encoding.Unicode.GetBytes(@"\??\" + fullTarget);
            byte[] printBytes = Encoding.Unicode.GetBytes(fullTarget);
            int reparseDataLen = 8 + subBytes.Length + 2 + printBytes.Length + 2;
            byte[] buffer = new byte[8 + reparseDataLen];

            BitConverter.GetBytes(IO_REPARSE_TAG_MOUNT_POINT).CopyTo(buffer, 0);
            BitConverter.GetBytes((ushort)reparseDataLen).CopyTo(buffer, 4);
            BitConverter.GetBytes((ushort)0).CopyTo(buffer, 6);
            BitConverter.GetBytes((ushort)0).CopyTo(buffer, 8);
            BitConverter.GetBytes((ushort)subBytes.Length).CopyTo(buffer, 10);
            BitConverter.GetBytes((ushort)(subBytes.Length + 2)).CopyTo(buffer, 12);
            BitConverter.GetBytes((ushort)printBytes.Length).CopyTo(buffer, 14);
            Buffer.BlockCopy(subBytes, 0, buffer, 16, subBytes.Length);
            Buffer.BlockCopy(printBytes, 0, buffer, 16 + subBytes.Length + 2, printBytes.Length);

            int bytesReturned;
            if (!DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, buffer, buffer.Length, IntPtr.Zero, 0, out bytesReturned, IntPtr.Zero))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "FSCTL_SET_REPARSE_POINT failed on " + linkPath);
        } finally {
            CloseHandle(handle);
        }
    }

    public static string ResolveRealPath(string path) {
        IntPtr handle = CreateFileW(path, 0, FILE_SHARE_ALL, IntPtr.Zero, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, IntPtr.Zero);
        if (handle == new IntPtr(-1)) return null;
        try {
            uint len = GetFinalPathNameByHandleW(handle, null, 0, 0);
            if (len == 0) return null;
            var sb = new StringBuilder((int)len + 1);
            if (GetFinalPathNameByHandleW(handle, sb, (uint)sb.Capacity, 0) == 0) return null;
            string s = sb.ToString();
            if (s.StartsWith(@"\\?\UNC\", StringComparison.OrdinalIgnoreCase)) return @"\\" + s.Substring(8);
            if (s.StartsWith(@"\\?\", StringComparison.Ordinal)) return s.Substring(4);
            return s;
        } finally {
            CloseHandle(handle);
        }
    }

    public static void WriteFileAtomic(string path, string content) {
        string dir = Path.GetDirectoryName(path);
        if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);
        string tmp = path + ".tmp." + System.Diagnostics.Process.GetCurrentProcess().Id + "." + Guid.NewGuid().ToString("N");
        File.WriteAllText(tmp, content, new UTF8Encoding(false));
        if (!MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            int err = Marshal.GetLastWin32Error();
            try { File.Delete(tmp); } catch {}
            throw new Win32Exception(err, "MoveFileExW failed for " + path);
        }
    }

    private static void HardLinkOrCopy(string src, string dst) {
        if (File.Exists(dst)) File.Delete(dst);
        if (!CreateHardLinkW(dst, src, IntPtr.Zero)) {
            File.Copy(src, dst, true);
        }
    }

    private static string ComputeSha256(string path) {
        using (var sha = SHA256.Create())
        using (var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite, 1024 * 1024)) {
            return BitConverter.ToString(sha.ComputeHash(fs)).Replace("-", "").ToLowerInvariant();
        }
    }

    private static string CopyAndHash(string src, string dst, out long bytesCopied) {
        byte[] buf = new byte[1024 * 1024];
        bytesCopied = 0;
        using (var sha = SHA256.Create())
        using (var input = new FileStream(src, FileMode.Open, FileAccess.Read, FileShare.ReadWrite, 1024 * 1024))
        using (var output = new FileStream(dst, FileMode.Create, FileAccess.Write, FileShare.None, 1024 * 1024)) {
            int read;
            while ((read = input.Read(buf, 0, buf.Length)) > 0) {
                output.Write(buf, 0, read);
                sha.TransformBlock(buf, 0, read, null, 0);
                bytesCopied += read;
            }
            sha.TransformFinalBlock(buf, 0, 0);
            return BitConverter.ToString(sha.Hash).Replace("-", "").ToLowerInvariant();
        }
    }

    private struct ManifestEntry {
        public long Length;
        public long Ticks;
        public string Sha256;
    }

    private static Dictionary<string, ManifestEntry> LoadManifest(string path) {
        var map = new Dictionary<string, ManifestEntry>(StringComparer.OrdinalIgnoreCase);
        if (string.IsNullOrEmpty(path) || !File.Exists(path)) return map;
        foreach (string line in File.ReadAllLines(path)) {
            if (string.IsNullOrWhiteSpace(line)) continue;
            string[] parts = line.Split('\t');
            if (parts.Length < 4) continue;
            long len, ticks;
            if (long.TryParse(parts[1], out len) && long.TryParse(parts[2], out ticks)) {
                map[parts[0]] = new ManifestEntry { Length = len, Ticks = ticks, Sha256 = parts[3] };
            }
        }
        return map;
    }

    public static void SyncSharedFromBuild(string buildBinDir, string sharedBinDir) {
        Directory.CreateDirectory(sharedBinDir);
        foreach (string src in Directory.EnumerateFiles(buildBinDir, "*.dll", SearchOption.TopDirectoryOnly)) {
            string name = Path.GetFileName(src);
            if (name.StartsWith("lagom-", StringComparison.OrdinalIgnoreCase)) continue;
            string dst = Path.Combine(sharedBinDir, name);
            var srcInfo = new FileInfo(src);
            bool needsUpdate = true;
            if (File.Exists(dst)) {
                var dstInfo = new FileInfo(dst);
                if (dstInfo.Length == srcInfo.Length && dstInfo.LastWriteTimeUtc.Ticks == srcInfo.LastWriteTimeUtc.Ticks) {
                    needsUpdate = false;
                }
            }
            if (needsUpdate) {
                // Unlink old directory entry first so running versions holding hardlinks to the old inode stay untouched.
                if (File.Exists(dst)) File.Delete(dst);
                File.Copy(src, dst, false);
                File.SetLastWriteTimeUtc(dst, srcInfo.LastWriteTimeUtc);
            }
        }
    }

    public static void SeedSharedFromVersion(string sourceVersionBin, string sharedBinDir) {
        Directory.CreateDirectory(sharedBinDir);
        foreach (string src in Directory.EnumerateFiles(sourceVersionBin, "*", SearchOption.AllDirectories)) {
            string rel = src.Substring(sourceVersionBin.Length).TrimStart('\\');
            string fileName = Path.GetFileName(src);
            bool isTopLevel = !rel.Contains("\\");
            if (isTopLevel) {
                if (fileName.EndsWith(".exe", StringComparison.OrdinalIgnoreCase)) continue;
                if (fileName.StartsWith("lagom-", StringComparison.OrdinalIgnoreCase)) continue;
            }
            string dst = Path.Combine(sharedBinDir, rel);
            Directory.CreateDirectory(Path.GetDirectoryName(dst));
            HardLinkOrCopy(src, dst);
        }
    }

    public static StageSummary StageFast(
        string buildDir,
        string sharedDir,
        string prevVersionDir,
        string stagingDir,
        string mcpServerSrc)
    {
        var summary = new StageSummary();
        string buildBin = Path.Combine(buildDir, "bin");
        string buildShareLagom = Path.Combine(buildDir, "share", "Lagom");
        string sharedBin = Path.Combine(sharedDir, "bin");
        string stagingBin = Path.Combine(stagingDir, "bin");
        string stagingShareLagom = Path.Combine(stagingDir, "share", "Lagom");
        string stagingMcp = Path.Combine(stagingDir, "mcp");

        Directory.CreateDirectory(stagingBin);
        Directory.CreateDirectory(stagingShareLagom);
        Directory.CreateDirectory(stagingMcp);

        var prevManifest = string.IsNullOrEmpty(prevVersionDir)
            ? new Dictionary<string, ManifestEntry>(StringComparer.OrdinalIgnoreCase)
            : LoadManifest(Path.Combine(prevVersionDir, "manifest.tsv"));
        var nextManifest = new ConcurrentBag<string>();

        // 1. Hardlink all immutable third-party DLLs, qt.conf, and Qt plugins from shared\bin.
        foreach (string src in Directory.EnumerateFiles(sharedBin, "*", SearchOption.AllDirectories)) {
            string rel = src.Substring(sharedBin.Length).TrimStart('\\');
            string dst = Path.Combine(stagingBin, rel);
            string dstDir = Path.GetDirectoryName(dst);
            if (!Directory.Exists(dstDir)) Directory.CreateDirectory(dstDir);
            if (!CreateHardLinkW(dst, src, IntPtr.Zero))
                File.Copy(src, dst, true);
            summary.HardlinkedShared++;
        }

        // 2. First-party Lagom binaries (ladybird*.exe + lagom-*.dll except lagom-test.dll):
        //    hardlink unchanged files from prevVersionDir\bin (NEVER from Build\release\bin so lld-link is never locked),
        //    parallel-copy ONLY changed binaries.
        var firstParty = Directory.EnumerateFiles(buildBin, "*", SearchOption.TopDirectoryOnly)
            .Where(p => {
                string n = Path.GetFileName(p);
                if (n.StartsWith("ladybird", StringComparison.OrdinalIgnoreCase) && n.EndsWith(".exe", StringComparison.OrdinalIgnoreCase))
                    return true;
                if (n.StartsWith("lagom-", StringComparison.OrdinalIgnoreCase) && n.EndsWith(".dll", StringComparison.OrdinalIgnoreCase) && !n.Equals("lagom-test.dll", StringComparison.OrdinalIgnoreCase))
                    return true;
                return false;
            })
            .ToArray();

        Parallel.ForEach(firstParty, src => {
            string name = Path.GetFileName(src);
            string key = "bin\\" + name;
            string dst = Path.Combine(stagingBin, name);
            var info = new FileInfo(src);
            long len = info.Length;
            long ticks = info.LastWriteTimeUtc.Ticks;

            bool linked = false;
            string sha = null;
            ManifestEntry prev;
            if (!string.IsNullOrEmpty(prevVersionDir) && prevManifest.TryGetValue(key, out prev)) {
                string prevFile = Path.Combine(prevVersionDir, "bin", name);
                if (File.Exists(prevFile) && prev.Length == len) {
                    if (prev.Ticks == ticks) {
                        if (CreateHardLinkW(dst, prevFile, IntPtr.Zero)) {
                            linked = true;
                            sha = prev.Sha256;
                        }
                    } else {
                        string curSha = ComputeSha256(src);
                        if (string.Equals(curSha, prev.Sha256, StringComparison.OrdinalIgnoreCase)) {
                            if (CreateHardLinkW(dst, prevFile, IntPtr.Zero)) {
                                linked = true;
                                sha = curSha;
                            }
                        }
                    }
                }
            }

            if (linked) {
                Interlocked.Increment(ref summary.HardlinkedFirstParty);
            } else {
                long copied;
                sha = CopyAndHash(src, dst, out copied);
                Interlocked.Increment(ref summary.CopiedFirstParty);
                Interlocked.Add(ref summary.BytesCopied, copied);
            }
            nextManifest.Add(key + "\t" + len + "\t" + ticks + "\t" + sha);
        });

        // 3. Runtime share\Lagom resources: hardlink unchanged from prevVersionDir\share\Lagom, copy only changed.
        if (Directory.Exists(buildShareLagom)) {
            var resFiles = Directory.EnumerateFiles(buildShareLagom, "*", SearchOption.AllDirectories).ToArray();
            var dirs = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            foreach (string src in resFiles) {
                string rel = src.Substring(buildShareLagom.Length).TrimStart('\\');
                string dstDir = Path.GetDirectoryName(Path.Combine(stagingShareLagom, rel));
                if (dirs.Add(dstDir)) Directory.CreateDirectory(dstDir);
            }
            Parallel.ForEach(resFiles, src => {
                string rel = src.Substring(buildShareLagom.Length).TrimStart('\\');
                string key = "share\\Lagom\\" + rel;
                string dst = Path.Combine(stagingShareLagom, rel);
                var info = new FileInfo(src);
                long len = info.Length;
                long ticks = info.LastWriteTimeUtc.Ticks;

                bool linked = false;
                ManifestEntry prev;
                if (!string.IsNullOrEmpty(prevVersionDir) && prevManifest.TryGetValue(key, out prev) && prev.Length == len && prev.Ticks == ticks) {
                    string prevFile = Path.Combine(prevVersionDir, "share", "Lagom", rel);
                    if (File.Exists(prevFile) && CreateHardLinkW(dst, prevFile, IntPtr.Zero)) {
                        linked = true;
                    }
                }
                if (linked) {
                    Interlocked.Increment(ref summary.HardlinkedResources);
                } else {
                    File.Copy(src, dst, true);
                    Interlocked.Increment(ref summary.CopiedResources);
                    Interlocked.Add(ref summary.BytesCopied, len);
                }
                nextManifest.Add(key + "\t" + len + "\t" + ticks + "\t-");
            });
        }

        // 4. MCP server script.
        if (File.Exists(mcpServerSrc)) {
            File.Copy(mcpServerSrc, Path.Combine(stagingMcp, "server.py"), true);
        }

        var ordered = nextManifest.ToList();
        ordered.Sort(StringComparer.OrdinalIgnoreCase);
        summary.ManifestLines = string.Join("\n", ordered);
        return summary;
    }
}
"@
        Add-Type -TypeDefinition $code -OutputAssembly $tmpDll -OutputType Library
        try {
            Move-Item -LiteralPath $tmpDll -Destination $fastDeployDll -Force
            [void][Reflection.Assembly]::LoadFrom($fastDeployDll)
        }
        catch {
            [void][Reflection.Assembly]::LoadFrom($tmpDll)
        }
    }
}

function Test-IsReparsePoint([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path)) { return $false }
    $item = Get-Item -LiteralPath $Path -Force
    ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0
}

function Set-Junction([string]$LinkPath, [string]$Destination) {
    if ((Test-Path -LiteralPath $LinkPath) -and -not (Test-IsReparsePoint $LinkPath)) {
        throw "refused to replace non-junction path '$LinkPath'"
    }
    [LadybirdFastDeploy]::SetJunctionAtomic($LinkPath, $Destination)
}

$script:runningProcessPaths = $null
function Get-ProcessesUnder([string]$Folder) {
    if ($null -eq $script:runningProcessPaths) {
        $script:runningProcessPaths = @(Get-Process -Name 'ladybird*','python*','py*' -ErrorAction SilentlyContinue | ForEach-Object {
            try { $_.Path } catch { $null }
        } | Where-Object { $_ })
    }
    $prefix = ($Folder.TrimEnd('\')) + '\'
    @($script:runningProcessPaths | Where-Object { $_.StartsWith($prefix, [StringComparison]::OrdinalIgnoreCase) })
}

function Update-DefaultBrowserRegistryIfLegacy([string]$TargetRoot) {
    $legacyExe = Join-Path $TargetRoot 'bin\ladybird.exe'
    $currentExe = Join-Path $TargetRoot 'current\bin\ladybird.exe'
    $progCmdKey = 'HKCU:\Software\Classes\LadybirdHTML\shell\open\command'
    if (Test-Path -LiteralPath $progCmdKey) {
        $val = (Get-ItemProperty -LiteralPath $progCmdKey -ErrorAction SilentlyContinue).'(default)'
        if ($val -and $val.IndexOf($legacyExe, [StringComparison]::OrdinalIgnoreCase) -ge 0) {
            Set-Item -LiteralPath $progCmdKey -Value "`"$currentExe`" -- `"%1`""
            Set-Item -LiteralPath 'HKCU:\Software\Classes\LadybirdHTML\DefaultIcon' -Value "$currentExe,0" -ErrorAction SilentlyContinue
            Set-Item -LiteralPath 'HKCU:\Software\Clients\StartMenuInternet\Ladybird\shell\open\command' -Value "`"$currentExe`"" -ErrorAction SilentlyContinue
            Set-Item -LiteralPath 'HKCU:\Software\Clients\StartMenuInternet\Ladybird\DefaultIcon' -Value "$currentExe,0" -ErrorAction SilentlyContinue
            Set-ItemProperty -LiteralPath 'HKCU:\Software\Clients\StartMenuInternet\Ladybird\Capabilities' -Name 'ApplicationIcon' -Value "$currentExe,0" -ErrorAction SilentlyContinue
        }
    }
}

New-Item -ItemType Directory -Force $versionsDir | Out-Null

# Identify the best previous version directory for zero-copy hardlinking.
$prevVersionDir = $null
if (Test-Path -LiteralPath $currentLink) {
    $resolvedCurrent = [LadybirdFastDeploy]::ResolveRealPath($currentLink)
    if ($resolvedCurrent -and (Test-Path -LiteralPath (Join-Path $resolvedCurrent 'bin'))) {
        $prevVersionDir = $resolvedCurrent
    }
}
if (-not $prevVersionDir) {
    $latestExisting = Get-ChildItem -LiteralPath $versionsDir -Directory -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -notlike '*.staging.*' -and (Test-Path -LiteralPath (Join-Path $_.FullName 'bin\ladybird.exe')) } |
        Sort-Object LastWriteTime -Descending |
        Select-Object -First 1
    if ($latestExisting) { $prevVersionDir = $latestExisting.FullName }
}

# Prepare destination path (keep a distinct suffix if this exact commit is already running from versions\<shortCommit>).
if (Test-Path -LiteralPath $versionDir) {
    if ((Get-ProcessesUnder $versionDir).Count -gt 0) {
        $versionDir = Join-Path $versionsDir "$shortCommit-$(Get-Date -Format yyyyMMddHHmmss)"
    }
    elseif ($prevVersionDir -and $prevVersionDir.Equals($versionDir, [StringComparison]::OrdinalIgnoreCase)) {
        # Re-installing the exact same commit: stage side-by-side so prevVersionDir stays available for hardlinking,
        # then swap into a timestamped folder and prune the old one after the junction switches.
        $versionDir = Join-Path $versionsDir "$shortCommit-$(Get-Date -Format yyyyMMddHHmmss)"
    }
    else {
        Remove-Item -LiteralPath $versionDir -Recurse -Force
    }
}

$sharedBin = Join-Path $sharedDir 'bin'
$sharedReady = (-not $RefreshShared) -and (Test-Path -LiteralPath (Join-Path $sharedBin 'qt.conf')) -and (Test-Path -LiteralPath (Join-Path $sharedBin 'plugins\platforms\qwindows.dll'))

if (-not $Full -and -not $sharedReady) {
    # Fast one-time seed of shared\bin from an existing installed version if available, else bootstrap via cmake --install.
    $seedSource = $null
    if (-not $RefreshShared -and $prevVersionDir -and (Test-Path -LiteralPath (Join-Path $prevVersionDir 'bin\qt.conf')) -and (Test-Path -LiteralPath (Join-Path $prevVersionDir 'bin\plugins\platforms\qwindows.dll'))) {
        $seedSource = Join-Path $prevVersionDir 'bin'
    }
    if ($seedSource) {
        [LadybirdFastDeploy]::SeedSharedFromVersion($seedSource, $sharedBin)
        $sharedReady = $true
    }
    else {
        $seedStaging = Join-Path $versionsDir "shared-seed.staging.$PID"
        try {
            & cmd /c "`"$(Join-Path $PSScriptRoot 'env.cmd')`" cmake --install `"$buildDir`" --prefix `"$seedStaging`"" | Out-Null
            if ($LASTEXITCODE -ne 0) {
                Write-Host "install: FAILED: cmake --install seed exited with $LASTEXITCODE"
                exit 1
            }
            if (Test-Path -LiteralPath $sharedBin) { Remove-Item -LiteralPath $sharedBin -Recurse -Force }
            [LadybirdFastDeploy]::SeedSharedFromVersion((Join-Path $seedStaging 'bin'), $sharedBin)
            $sharedReady = $true
        }
        finally {
            if (Test-Path -LiteralPath $seedStaging) { Remove-Item -LiteralPath $seedStaging -Recurse -Force -ErrorAction SilentlyContinue }
        }
    }
}

$stageSummary = $null
$swStage = [Diagnostics.Stopwatch]::StartNew()
try {
    if ($Full) {
        & cmd /c "`"$(Join-Path $PSScriptRoot 'env.cmd')`" cmake --install `"$buildDir`" --prefix `"$stagingDir`"" | Out-Null
        if ($LASTEXITCODE -ne 0) {
            Write-Host "install: FAILED: cmake --install exited with $LASTEXITCODE"
            exit 1
        }
        New-Item -ItemType Directory -Force (Join-Path $stagingDir 'mcp') | Out-Null
        Copy-Item (Join-Path $PSScriptRoot 'ladybird-mcp\server.py') (Join-Path $stagingDir 'mcp\server.py') -Force
    }
    else {
        [LadybirdFastDeploy]::SyncSharedFromBuild((Join-Path $buildDir 'bin'), $sharedBin)
        $stageSummary = [LadybirdFastDeploy]::StageFast(
            $buildDir,
            $sharedDir,
            $(if ($prevVersionDir) { $prevVersionDir } else { '' }),
            $stagingDir,
            (Join-Path $PSScriptRoot 'ladybird-mcp\server.py')
        )
        [IO.File]::WriteAllText((Join-Path $stagingDir 'manifest.tsv'), $stageSummary.ManifestLines, [Text.UTF8Encoding]::new($false))
    }

    [IO.File]::WriteAllText((Join-Path $stagingDir 'version.txt'), $commit, [Text.UTF8Encoding]::new($false))
    Move-Item -LiteralPath $stagingDir -Destination $versionDir
}
catch {
    if (Test-Path -LiteralPath $stagingDir) { Remove-Item -LiteralPath $stagingDir -Recurse -Force -ErrorAction SilentlyContinue }
    throw
}
$swStage.Stop()

# Atomically switch the `current` junction in place and update staged-version.txt atomically so running browsers see
# the new version in one event with zero absent-junction window.
$swSwap = [Diagnostics.Stopwatch]::StartNew()
Set-Junction $currentLink $versionDir
New-Item -ItemType Directory -Force (Join-Path $Target 'mcp') | Out-Null
Copy-Item (Join-Path $PSScriptRoot 'ladybird-mcp\server.py') (Join-Path $Target 'mcp\server.py') -Force
[LadybirdFastDeploy]::WriteFileAtomic((Join-Path $Target 'staged-version.txt'), $commit)
$swSwap.Stop()

# Keep top-level bin/share/lib as junctions into the active version once the legacy real folders are unlocked.
if (-not $SkipLegacyMigration) {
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
        [LadybirdFastDeploy]::WriteFileAtomic((Join-Path $Target 'version.txt'), $commit)
        Update-DefaultBrowserRegistryIfLegacy $Target
    }
}

# Prune old unlocked versions, keeping the active version and the 2 most recent previous versions for rollback/hardlinking.
$activeName = Split-Path $versionDir -Leaf
$oldVersions = @(Get-ChildItem -LiteralPath $versionsDir -Directory |
    Where-Object { $_.Name -ne $activeName -and $_.Name -notlike '*.staging.*' } |
    Sort-Object LastWriteTime -Descending)
$keptPrevious = 0
foreach ($dir in $oldVersions) {
    if ((Get-ProcessesUnder $dir.FullName).Count -gt 0) { continue }
    if ($keptPrevious -lt 2) {
        $keptPrevious++
        continue
    }
    Remove-Item -LiteralPath $dir.FullName -Recurse -Force -ErrorAction SilentlyContinue
}

$swTotal.Stop()
$stats = if ($stageSummary) {
    $mb = [Math]::Round($stageSummary.BytesCopied / 1MB, 2)
    "hardlinked=$($stageSummary.HardlinkedShared + $stageSummary.HardlinkedFirstParty + $stageSummary.HardlinkedResources) copied=$($stageSummary.CopiedFirstParty + $stageSummary.CopiedResources) (${mb} MiB) stage=$($swStage.ElapsedMilliseconds)ms swap=$($swSwap.ElapsedMilliseconds)ms total=$($swTotal.ElapsedMilliseconds)ms"
} else {
    "full stage=$($swStage.ElapsedMilliseconds)ms swap=$($swSwap.ElapsedMilliseconds)ms total=$($swTotal.ElapsedMilliseconds)ms"
}
Write-Host "install: $commit active in $currentLink (versions\$activeName) [$stats]"
