# Self-check for sync.ps1. Builds throwaway repositories under the temp folder and asserts each outcome.
# Run: pwsh -File Fork\test-sync.ps1
$ErrorActionPreference = 'Stop'

$sync = Join-Path $PSScriptRoot 'sync.ps1'
$root = Join-Path ([IO.Path]::GetTempPath()) "ladybird-sync-test-$PID"
$failures = 0

function Invoke-Git([string]$Dir) {
    $output = & git -C $Dir -c user.name=test -c user.email=test@example.invalid @args 2>&1
    if ($LASTEXITCODE -ne 0) { throw "git $args failed in ${Dir}: $output" }
    $output
}

function Assert([bool]$Condition, [string]$What) {
    if ($Condition) { Write-Host "  ok    $What" }
    else { Write-Host "  FAIL  $What"; $script:failures++ }
}

function Set-File([string]$Dir, [string]$Name, [string]$Text, [string]$Message) {
    Set-Content -Path (Join-Path $Dir $Name) -Value $Text -NoNewline
    Invoke-Git $Dir add -- $Name | Out-Null
    Invoke-Git $Dir commit -q -m $Message | Out-Null
}

# An upstream repo, a bare origin, and a work clone on branch `fork` carrying one commit of its own.
function New-Scenario([string]$Name) {
    $dir = Join-Path $root $Name
    $upstream = Join-Path $dir 'upstream'
    $origin = Join-Path $dir 'origin.git'
    $work = Join-Path $dir 'work'
    New-Item -ItemType Directory -Force $upstream | Out-Null
    & git init -q -b master $upstream
    Set-File $upstream 'shared.txt' "base`n" 'base'
    & git init -q --bare -b master $origin
    # Line endings are pinned per repo: sync.ps1 runs its own git, and a mismatch with ours would show as edits.
    & git -C $upstream config core.autocrlf false
    & git clone -q -c core.autocrlf=false $upstream $work 2>&1 | Out-Null
    Invoke-Git $work remote rename origin upstream | Out-Null
    Invoke-Git $work remote add origin $origin | Out-Null
    Invoke-Git $work push -q origin master | Out-Null
    Invoke-Git $work switch -q -c fork | Out-Null
    Invoke-Git $work config user.name test | Out-Null
    Invoke-Git $work config user.email test@example.invalid | Out-Null
    Set-File $work 'fork.txt' "ours`n" 'fork: add fork.txt'
    Invoke-Git $work push -q origin fork | Out-Null
    Invoke-Git $work fetch -q origin | Out-Null
    @{ Upstream = $upstream; Origin = $origin; Work = $work; Dir = $dir }
}

# A verify stub that records that it ran and exits with the given code.
function New-Verify([hashtable]$Scenario, [int]$ExitCode) {
    $path = Join-Path $Scenario.Dir "verify-$ExitCode.cmd"
    $marker = Join-Path $Scenario.Dir 'verify-ran'
    Set-Content -Path $path -Value "@echo ran> `"$marker`"`r`n@exit /b $ExitCode"
    $path
}

function Invoke-Sync([hashtable]$Scenario, [string]$Mode, [string]$Verify) {
    & pwsh -NoProfile -File $sync -Mode $Mode -Repo $Scenario.Work -VerifyCommand $Verify -InstallCommand none *> (Join-Path $Scenario.Dir 'sync-output.txt')
    $LASTEXITCODE
}

function Get-Rev([string]$Dir, [string]$Ref) { (Invoke-Git $Dir rev-parse $Ref).Trim() }

try {
    Write-Host 'up to date: nothing happens'
    $s = New-Scenario 'uptodate'
    $before = Get-Rev $s.Work HEAD
    $code = Invoke-Sync $s 'Sync' (New-Verify $s 0)
    Assert ($code -eq 0) 'exit 0'
    Assert ((Get-Rev $s.Work HEAD) -eq $before) 'HEAD unchanged'
    Assert (-not (Test-Path (Join-Path $s.Dir 'verify-ran'))) 'verify not run'

    Write-Host 'upstream advanced, no conflict: rebased, verified, pushed'
    $s = New-Scenario 'clean'
    Set-File $s.Upstream 'new.txt' "upstream`n" 'upstream change'
    $tip = Get-Rev $s.Upstream HEAD
    $code = Invoke-Sync $s 'Sync' (New-Verify $s 0)
    Assert ($code -eq 0) 'exit 0'
    Assert ((Get-Rev $s.Work 'HEAD~1') -eq $tip) 'fork commit sits on the upstream tip'
    Assert (Test-Path (Join-Path $s.Dir 'verify-ran')) 'verify ran'
    Assert ((Get-Rev $s.Origin fork) -eq (Get-Rev $s.Work HEAD)) 'origin fork updated'
    Assert ((Get-Rev $s.Origin master) -eq $tip) 'origin master mirrors upstream'

    Write-Host 'verify fails: nothing pushed'
    $s = New-Scenario 'verifyfail'
    Set-File $s.Upstream 'new.txt' "upstream`n" 'upstream change'
    $originFork = Get-Rev $s.Origin fork
    $originMaster = Get-Rev $s.Origin master
    $code = Invoke-Sync $s 'Sync' (New-Verify $s 1)
    Assert ($code -eq 3) 'exit 3'
    Assert ((Get-Rev $s.Origin fork) -eq $originFork) 'origin fork untouched'
    Assert ((Get-Rev $s.Origin master) -eq $originMaster) 'origin master untouched'

    Write-Host 'conflict: stops with the rebase open, then Abort restores'
    $s = New-Scenario 'conflict'
    Set-File $s.Work 'shared.txt' "ours`n" 'fork: change shared.txt'
    Invoke-Git $s.Work push -q origin fork | Out-Null
    Invoke-Git $s.Work fetch -q origin | Out-Null
    Set-File $s.Upstream 'shared.txt' "theirs`n" 'upstream changes shared.txt'
    $before = Get-Rev $s.Work HEAD
    $originFork = Get-Rev $s.Origin fork
    $code = Invoke-Sync $s 'Sync' (New-Verify $s 0)
    Assert ($code -eq 2) 'exit 2'
    Assert (Test-Path (Join-Path $s.Work '.git\rebase-merge')) 'rebase left open'
    Assert ((Get-Rev $s.Origin fork) -eq $originFork) 'origin fork untouched'
    Assert (-not (Test-Path (Join-Path $s.Dir 'verify-ran'))) 'verify not run'
    $code = Invoke-Sync $s 'Abort' (New-Verify $s 0)
    Assert ($code -eq 0) 'abort exits 0'
    Assert ((Get-Rev $s.Work HEAD) -eq $before) 'HEAD restored'
    Assert (-not (Invoke-Git $s.Work status --porcelain)) 'tree clean'

    Write-Host 'conflict resolved by hand, then Continue: verified and pushed'
    $s = New-Scenario 'continue'
    Set-File $s.Work 'shared.txt' "ours`n" 'fork: change shared.txt'
    Invoke-Git $s.Work push -q origin fork | Out-Null
    Invoke-Git $s.Work fetch -q origin | Out-Null
    Set-File $s.Upstream 'shared.txt' "theirs`n" 'upstream changes shared.txt'
    $tip = Get-Rev $s.Upstream HEAD
    $code = Invoke-Sync $s 'Sync' (New-Verify $s 0)
    Assert ($code -eq 2) 'exit 2 on conflict'
    Assert ((Invoke-Sync $s 'Continue' (New-Verify $s 0)) -eq 1) 'Continue refuses while the rebase is open'
    Set-Content -Path (Join-Path $s.Work 'shared.txt') -Value "merged`n" -NoNewline
    Invoke-Git $s.Work add -- shared.txt | Out-Null
    Invoke-Git $s.Work -c core.editor=true rebase --continue | Out-Null
    $code = Invoke-Sync $s 'Continue' (New-Verify $s 0)
    Assert ($code -eq 0) 'Continue exits 0'
    Assert ((Get-Rev $s.Origin fork) -eq (Get-Rev $s.Work HEAD)) 'origin fork updated'
    Assert ((Get-Rev $s.Origin master) -eq $tip) 'origin master mirrors upstream'

    Write-Host 'dirty tree: refuses'
    $s = New-Scenario 'dirty'
    Set-File $s.Upstream 'new.txt' "upstream`n" 'upstream change'
    Set-Content -Path (Join-Path $s.Work 'fork.txt') -Value 'uncommitted'
    $code = Invoke-Sync $s 'Sync' (New-Verify $s 0)
    Assert ($code -eq 1) 'exit 1'
    Assert ((Get-Content (Join-Path $s.Work 'fork.txt') -Raw).Trim() -eq 'uncommitted') 'uncommitted work kept'

    Write-Host 'wrong branch: refuses'
    $s = New-Scenario 'branch'
    Invoke-Git $s.Work switch -q master | Out-Null
    Assert ((Invoke-Sync $s 'Sync' (New-Verify $s 0)) -eq 1) 'exit 1'
}
finally {
    Remove-Item -Recurse -Force $root -ErrorAction SilentlyContinue
}

if ($failures) { Write-Host "$failures assertion(s) failed"; exit 1 }
Write-Host 'all sync checks passed'
