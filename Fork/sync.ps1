# Brings the fork branch up to date with upstream: rebase, verify, then push.
#
#   -Mode Sync      Fetch upstream and rebase the fork branch onto it, then verify and push.
#   -Mode Continue  Verify and push a rebase that was finished by hand (or by an agent) after a conflict.
#   -Mode Abort     Drop an open rebase and put the branch back where the last Sync found it.
#
# Exit codes: 0 done or already up to date, 1 refused (wrong state), 2 conflict (rebase left open),
#             3 verify failed (nothing pushed).
#
# Nothing is pushed unless the verify command exits 0 in the same run.
param(
    [ValidateSet('Sync', 'Continue', 'Abort')]
    [string]$Mode = 'Sync',
    [string]$Repo = (Split-Path $PSScriptRoot -Parent),
    [string]$Branch = 'fork',
    [string]$UpstreamRemote = 'upstream',
    [string]$UpstreamBranch = 'master',
    [string]$PushRemote = 'origin',
    [string]$MirrorBranch = 'master',
    [string]$VerifyCommand = (Join-Path $PSScriptRoot 'verify.ps1'),
    # Run after a push, to put the checked build where the user's browser starts from. 'none' turns it off.
    [string]$InstallCommand = (Join-Path $PSScriptRoot 'install.ps1')
)

$ErrorActionPreference = 'Stop'

$ExitDone = 0
$ExitRefused = 1
$ExitConflict = 2
$ExitVerifyFailed = 3
$BackupRef = 'refs/sync/backup'
$UpstreamRef = "refs/remotes/$UpstreamRemote/$UpstreamBranch"

function Write-Step([string]$Message) { Write-Host "sync: $Message" }

# Runs git in the repo and returns its output. Throws when git fails, unless -AllowFailure is given.
# Kept a simple function on purpose: an advanced one would try to bind git's own dash options.
function Invoke-Git([switch]$AllowFailure) {
    $output = & git -C $Repo @args 2>&1 | ForEach-Object { "$_" }
    if ($LASTEXITCODE -ne 0 -and -not $AllowFailure) { throw "git $($args -join ' ') failed: $($output -join "`n")" }
    $output
}

function Test-RebaseOpen {
    $gitDir = (Invoke-Git rev-parse --absolute-git-dir | Select-Object -First 1).Trim()
    (Test-Path (Join-Path $gitDir 'rebase-merge')) -or (Test-Path (Join-Path $gitDir 'rebase-apply'))
}

function Get-Rev([string]$Ref) {
    $rev = Invoke-Git -AllowFailure rev-parse -q --verify "$Ref^{commit}" | Select-Object -First 1
    if ($LASTEXITCODE -ne 0) { return '' }
    "$rev".Trim()
}

function Stop-Sync([int]$Code, [string]$Message) {
    Write-Step $Message
    exit $Code
}

function Assert-OnBranchAndClean {
    $current = (Invoke-Git rev-parse --abbrev-ref HEAD | Select-Object -First 1).Trim()
    if ($current -ne $Branch) { Stop-Sync $ExitRefused "refused: on branch '$current', expected '$Branch'" }
    if (Invoke-Git status --porcelain) { Stop-Sync $ExitRefused 'refused: the working tree has uncommitted changes' }
}

# Verifies the checked-out tree and, only if that passes, pushes the mirror branch and the fork branch.
function Complete-Sync {
    $upstreamTip = Get-Rev $UpstreamRef
    Invoke-Git -AllowFailure merge-base --is-ancestor $upstreamTip HEAD | Out-Null
    if ($LASTEXITCODE -ne 0) {
        Stop-Sync $ExitRefused "refused: '$Branch' does not contain $UpstreamRemote/$UpstreamBranch"
    }

    Write-Step "verifying with $VerifyCommand"
    & $VerifyCommand
    if ($LASTEXITCODE -ne 0) {
        Stop-Sync $ExitVerifyFailed "verify failed (exit $LASTEXITCODE); nothing pushed. Fix and run -Mode Continue, or run -Mode Abort."
    }

    # The lease names the remote value we last saw, so a push from elsewhere is never overwritten.
    $lease = "--force-with-lease=refs/heads/${Branch}:$(Get-Rev "refs/remotes/$PushRemote/$Branch")"
    Invoke-Git push $PushRemote "${upstreamTip}:refs/heads/$MirrorBranch" | Out-Null
    Invoke-Git push $lease $PushRemote "HEAD:refs/heads/$Branch" | Out-Null
    Invoke-Git fetch -q $PushRemote | Out-Null
    if ($InstallCommand -ne 'none') {
        # What was pushed is checked and stays pushed, whether or not the copy for daily use could be replaced.
        & $InstallCommand
        if ($LASTEXITCODE -ne 0) { Write-Step "the install failed (exit $LASTEXITCODE); the push stands" }
    }
    Stop-Sync $ExitDone "done: '$Branch' is at $(Get-Rev HEAD) on top of $upstreamTip, pushed to $PushRemote"
}

switch ($Mode) {
    'Abort' {
        if (Test-RebaseOpen) { Invoke-Git rebase --abort | Out-Null }
        $backup = Get-Rev $BackupRef
        if (-not $backup) { Stop-Sync $ExitRefused 'refused: no backup to restore' }
        Assert-OnBranchAndClean
        Invoke-Git reset -q --hard $backup | Out-Null
        Stop-Sync $ExitDone "restored '$Branch' to $backup"
    }
    'Continue' {
        if (Test-RebaseOpen) { Stop-Sync $ExitRefused 'refused: a rebase is still open; finish it with git rebase --continue' }
        Assert-OnBranchAndClean
        Complete-Sync
    }
    'Sync' {
        if (Test-RebaseOpen) { Stop-Sync $ExitRefused 'refused: a rebase is already open; use -Mode Continue or -Mode Abort' }
        Assert-OnBranchAndClean
        Invoke-Git fetch -q $UpstreamRemote | Out-Null
        Invoke-Git fetch -q $PushRemote | Out-Null

        $upstreamTip = Get-Rev $UpstreamRef
        if (-not $upstreamTip) { Stop-Sync $ExitRefused "refused: $UpstreamRemote/$UpstreamBranch not found" }
        Invoke-Git -AllowFailure merge-base --is-ancestor $upstreamTip HEAD | Out-Null
        if ($LASTEXITCODE -eq 0) { Stop-Sync $ExitDone "already up to date with $UpstreamRemote/$UpstreamBranch" }

        $before = Get-Rev HEAD
        Invoke-Git update-ref $BackupRef $before | Out-Null
        Write-Step "rebasing '$Branch' ($before) onto $upstreamTip"
        $rebaseOutput = Invoke-Git -AllowFailure -c merge.conflictStyle=zdiff3 rebase --empty=drop $UpstreamRef
        if ($LASTEXITCODE -ne 0) {
            if (-not (Test-RebaseOpen)) { throw "rebase failed without a conflict: $($rebaseOutput -join "`n")" }
            Write-Host ($rebaseOutput -join "`n")
            Stop-Sync $ExitConflict 'conflict: rebase left open. Resolve, run git rebase --continue, then -Mode Continue; or -Mode Abort.'
        }
        Complete-Sync
    }
}
