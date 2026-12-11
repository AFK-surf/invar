# What win-shaders.yml's push to main uses to take the programs the merged pull request's run built, and the checks
# that keep a bad artifact out. Dot-sourced by the workflow; `pwsh scripts/ci-win-reuse.ps1 -SelfTest` runs the
# checks on built inputs, with no network and no Actions (the workflow runs it too, before it uses any of this).
#
# The trust these checks give is against mistakes and stacked pull requests, not against a writer of this repository
# who means harm: a run of a changed workflow can write any metadata it likes. What such a writer can reach is one
# main run's Windows test results (as a status write already can): a program taken here is never saved into main's
# binary cache (the workflow skips the save when it took one).
param([switch]$SelfTest)

# `gh` as a script block, so the self-test can stand in a command that fails.
$script:Gh = { param([string[]]$GhArgs) & gh @GhArgs }

# gh's JSON for one API path; a non-zero exit is an error, whatever it printed (gh prints the error JSON on stdout).
function Get-GhJson([string]$Path) {
  $out = & $script:Gh @('api', $Path)
  if ($LASTEXITCODE -ne 0) { throw "gh api $Path exited $LASTEXITCODE" }
  return (($out | Out-String) | ConvertFrom-Json)
}

# Looks up and downloads the artifact into $Staging; returns what it expects the artifact's metadata to say.
# Runs in a thread job (dot-sources this file first).
function Find-PrBinaries([string]$Repo, [string]$Sha, [string]$Staging) {
  $ErrorActionPreference = 'Stop'
  $prs = @(Get-GhJson "repos/$Repo/commits/$Sha/pulls")
  # The pull request this very commit merged: into main, from this repository (never a fork), merge commit = $Sha.
  $merged = @($prs | Where-Object {
      $_.merged_at -and $_.base.ref -eq 'main' -and $_.head.repo.full_name -eq $Repo -and $_.merge_commit_sha -eq $Sha })
  if ($merged.Count -ne 1) { throw "no single pull request merged as $Sha ($($prs.Count) found, $($merged.Count) eligible)" }
  $pr = $merged[0]
  $runs = @((Get-GhJson "repos/$Repo/actions/workflows/win-shaders.yml/runs?event=pull_request&status=success&head_sha=$($pr.head.sha)&per_page=20").workflow_runs |
      Where-Object { $_.head_repository.full_name -eq $Repo } | Sort-Object { [int64]$_.run_number } -Descending)
  if ($runs.Count -eq 0) { throw "pull request #$($pr.number): no successful run on its head $($pr.head.sha)" }
  $run = $runs[0]
  & $script:Gh @('run', 'download', "$($run.id)", '-R', $Repo, '-n', 'win-shaders-bins', '-D', $Staging) | Out-Null
  if ($LASTEXITCODE -ne 0) { throw "gh run download $($run.id) exited $LASTEXITCODE" }
  return [PSCustomObject]@{ Pr = [int]$pr.number; HeadSha = [string]$pr.head.sha; Run = [string]$run.id }
}

# The artifact's own record of the run that made it (written by the pull request's run): that pull request, its
# head, and a run against main. A pull request run against another base, or another pull request on the same head,
# does not pass.
function Test-ReuseMeta([string]$Dir, $Want) {
  try {
    $p = Join-Path $Dir 'reuse-meta.json'
    if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { return 'no reuse-meta.json' }
    $m = Get-Content -Raw -LiteralPath $p | ConvertFrom-Json
    if ([int]$m.pr -ne $Want.Pr) { return "made for pull request #$($m.pr), not #$($Want.Pr)" }
    if ([string]$m.head_sha -ne $Want.HeadSha) { return "made on $($m.head_sha), not the head $($Want.HeadSha)" }
    if ([string]$m.base_ref -ne 'main') { return "made against base $($m.base_ref), not main" }
    if (-not (Test-Path -LiteralPath (Join-Path $Dir 'stamps') -PathType Container)) { return 'no stamps' }
    return $null
  } catch {
    return "unreadable reuse-meta.json: $($_.Exception.Message)"
  }
}

# Runs $Fetch (a script block: param($Staging) -> what Test-ReuseMeta wants) in a thread job into a staging directory
# of its own, and moves that to $Dest only when it ended within $TimeoutSec, threw nothing and its metadata checks.
# Anything else removes what it can and leaves no $Dest: a download cut off half way is never used.
# Returns @{ Dir = $Dest or $null; Message }.
function Get-PrBinariesWithin([string]$Dest, [int]$TimeoutSec, [scriptblock]$Fetch, [object[]]$FetchArgs) {
  $staging = "$Dest.partial-$([guid]::NewGuid().ToString('N'))"
  Remove-Item -Recurse -Force -LiteralPath $Dest -ErrorAction SilentlyContinue
  $self = $PSCommandPath
  if (-not $self) { $self = $script:SelfPath }
  $job = Start-ThreadJob -ArgumentList (@($self, $staging, $Fetch.ToString()) + $FetchArgs) -ScriptBlock {
    param($self, $staging, $fetchText)
    . $self
    $f = [scriptblock]::Create($fetchText)
    & $f $staging @args
  }
  $want = $null; $msg = $null
  try {
    if (Wait-Job $job -Timeout $TimeoutSec) {
      # What gh says on stderr arrives as error records and is only reported; an exception ends the job as Failed.
      $jerr = $null
      $want = Receive-Job $job -ErrorAction SilentlyContinue -ErrorVariable jerr
      if ($job.State -ne 'Completed') {
        $why = @($job.ChildJobs | ForEach-Object { $_.JobStateInfo.Reason } | Where-Object { $_ } | ForEach-Object { $_.Message })
        $said = @($jerr | ForEach-Object { "$_" } | Where-Object { $_ })
        $msg = "lookup failed: $(($why + $said | Select-Object -Unique) -join '; ')"
      }
    } else {
      Stop-Job $job
      $msg = "gave up after $TimeoutSec s"
    }
  } catch {
    $msg = "lookup failed: $($_.Exception.Message)"
  } finally {
    Remove-Job $job -Force -ErrorAction SilentlyContinue
  }
  if ($null -eq $msg) {
    $want = @($want)[-1]
    $bad = if ($null -eq $want) { 'lookup returned nothing' } else { Test-ReuseMeta $staging $want }
    if ($null -eq $bad) {
      try {
        Move-Item -LiteralPath $staging -Destination $Dest -ErrorAction Stop
        return @{ Dir = $Dest; Message = "pull request #$($want.Pr), run $($want.Run) on $($want.HeadSha)" }
      } catch {
        $msg = "could not move the download in place: $($_.Exception.Message)"
      }
    } else {
      $msg = "artifact refused: $bad"
    }
  }
  Remove-Item -Recurse -Force -LiteralPath $staging -ErrorAction SilentlyContinue
  Remove-Item -Recurse -Force -LiteralPath $Dest -ErrorAction SilentlyContinue
  return @{ Dir = $null; Message = $msg }
}

# The artifact's program for one target, when its stamp equals the fingerprint main computed: its path ('' for a
# target that writes no program), or $null. Never throws: anything odd (an empty or unreadable stamp, a missing or
# empty program) is $null, and the target is built.
function Get-ReusableProgram([string]$ReuseDir, [string]$Name, [string]$RelOut, [string]$Fp) {
  try {
    if (-not $ReuseDir -or -not $Fp) { return $null }
    $stamp = Join-Path (Join-Path $ReuseDir 'stamps') "$Name.sha256"
    if (-not (Test-Path -LiteralPath $stamp -PathType Leaf)) { return $null }
    $s = Get-Content -Raw -LiteralPath $stamp
    if ([string]::IsNullOrWhiteSpace($s) -or $s.Trim() -ne $Fp) { return $null }
    if (-not $RelOut) { return '' }
    $p = Join-Path $ReuseDir $RelOut
    if (-not (Test-Path -LiteralPath $p -PathType Leaf) -or (Get-Item -LiteralPath $p).Length -eq 0) { return $null }
    return $p
  } catch {
    return $null
  }
}

function Invoke-ReuseSelfTest {
  # As in the workflow's steps: an error stops, so a check that throws shows here.
  $ErrorActionPreference = 'Stop'
  $fail = 0
  function Check([bool]$ok, [string]$what) {
    if ($ok) { Write-Host "ok: $what" } else { Write-Host "FAIL: $what"; $script:fail++ }
  }
  $script:fail = 0
  $tmp = Join-Path ([System.IO.Path]::GetTempPath()) "win-reuse-selftest-$([guid]::NewGuid().ToString('N'))"
  New-Item -ItemType Directory -Force -Path $tmp | Out-Null
  $want = 'param($s) New-Item -ItemType Directory -Force -Path (Join-Path $s "stamps") | Out-Null; ' +
      'Set-Content -LiteralPath (Join-Path $s "reuse-meta.json") -Value ''{"pr":7,"head_sha":"abc","base_ref":"main"}''; '
  try {
    # A download cut off by the time limit leaves no directory.
    $d = Join-Path $tmp 'slow'
    $r = Get-PrBinariesWithin $d 1 ([scriptblock]::Create($want + 'Start-Sleep 5; [PSCustomObject]@{Pr=7;HeadSha="abc";Run="1"}')) @()
    Check ($null -eq $r.Dir -and -not (Test-Path -LiteralPath $d)) "timeout: no directory ($($r.Message))"

    # A lookup that throws leaves no directory.
    $d = Join-Path $tmp 'throws'
    $r = Get-PrBinariesWithin $d 10 ([scriptblock]::Create($want + 'throw "boom"')) @()
    Check ($null -eq $r.Dir -and -not (Test-Path -LiteralPath $d)) "throw: no directory ($($r.Message))"

    # A failing gh (its error JSON on stdout, exit 1) is an error, not a pull request.
    $fake = Join-Path $tmp 'fake-gh.ps1'
    Set-Content -LiteralPath $fake -Value "Write-Output '{""message"":""Not Found"",""status"":""404""}'; exit 1"
    $d = Join-Path $tmp 'ghfails'
    $r = Get-PrBinariesWithin $d 20 ([scriptblock]::Create(
        "param(`$s) `$script:Gh = { param(`$a) & (Get-Process -Id `$PID).Path -NoProfile -File '$fake' }; Find-PrBinaries 'o/r' 'abc' `$s")) @()
    Check ($null -eq $r.Dir -and $r.Message -match 'exited 1') "gh exit 1: an error ($($r.Message))"

    # Metadata of another pull request, another head, another base: refused.
    foreach ($case in @(@('pr', '{"pr":8,"head_sha":"abc","base_ref":"main"}'), @('head', '{"pr":7,"head_sha":"xyz","base_ref":"main"}'),
        @('base', '{"pr":7,"head_sha":"abc","base_ref":"stack"}'), @('garbage', '{not json'))) {
      $d = Join-Path $tmp "meta-$($case[0])"
      $f = 'param($s) New-Item -ItemType Directory -Force -Path (Join-Path $s "stamps") | Out-Null; ' +
          "Set-Content -LiteralPath (Join-Path `$s 'reuse-meta.json') -Value '$($case[1])'; " + '[PSCustomObject]@{Pr=7;HeadSha="abc";Run="1"}'
      $r = Get-PrBinariesWithin $d 10 ([scriptblock]::Create($f)) @()
      Check ($null -eq $r.Dir -and -not (Test-Path -LiteralPath $d)) "meta $($case[0]): refused ($($r.Message))"
    }

    # A lookup that writes to stderr (as gh does for notices) and then succeeds is a success.
    $d = Join-Path $tmp 'stderr'
    $r = Get-PrBinariesWithin $d 10 ([scriptblock]::Create($want + '[Console]::Error.WriteLine("notice"); Write-Error "a notice" -ErrorAction Continue; [PSCustomObject]@{Pr=7;HeadSha="abc";Run="1"}')) @()
    Check ($r.Dir -eq $d) "stderr chatter, then success: in place ($($r.Message))"
    Remove-Item -Recurse -Force -LiteralPath $d -ErrorAction SilentlyContinue

    # The good case moves the download in place (the arguments reach the lookup one by one, as the workflow passes them).
    $d = Join-Path $tmp 'good'
    $r = Get-PrBinariesWithin $d 10 ([scriptblock]::Create(
        'param($s, $repo, $sha) ' + $want.Substring('param($s) '.Length) + '[PSCustomObject]@{Pr=7;HeadSha=$sha;Run=$repo}')) @('o/r', 'abc')
    Check ($r.Message -eq 'pull request #7, run o/r on abc') "arguments passed apart ($($r.Message))"
    Check ($r.Dir -eq $d -and (Test-Path -LiteralPath (Join-Path $d 'stamps'))) "good: in place ($($r.Message))"
    Check (@(Get-ChildItem -LiteralPath $tmp -Filter '*.partial-*').Count -eq 0) 'no staging directory left behind'

    # Programs: an empty stamp, a stamp of another fingerprint, a missing or empty program are not taken.
    $st = Join-Path $d 'stamps'; $bin = Join-Path $d 'bin'
    New-Item -ItemType Directory -Force -Path $bin | Out-Null
    Set-Content -NoNewline -LiteralPath (Join-Path $st 'empty.sha256') -Value ''
    Set-Content -NoNewline -LiteralPath (Join-Path $st 'other.sha256') -Value 'f00'
    Set-Content -NoNewline -LiteralPath (Join-Path $st 'nobin.sha256') -Value 'f1'
    Set-Content -NoNewline -LiteralPath (Join-Path $st 'zerobin.sha256') -Value 'f1'
    Set-Content -NoNewline -LiteralPath (Join-Path $bin 'zerobin.exe') -Value ''
    Set-Content -NoNewline -LiteralPath (Join-Path $st 'good.sha256') -Value "f1`n"
    Set-Content -NoNewline -LiteralPath (Join-Path $bin 'good.exe') -Value 'MZ'
    Set-Content -NoNewline -LiteralPath (Join-Path $st 'check.sha256') -Value 'f1'
    Check ($null -eq (Get-ReusableProgram $d 'empty' 'bin/empty.exe' 'f1')) '0-byte stamp: built, no error'
    Check ($null -eq (Get-ReusableProgram $d 'other' 'bin/other.exe' 'f1')) 'other fingerprint: built'
    Check ($null -eq (Get-ReusableProgram $d 'nobin' 'bin/nobin.exe' 'f1')) 'missing program: built'
    Check ($null -eq (Get-ReusableProgram $d 'zerobin' 'bin/zerobin.exe' 'f1')) 'empty program: built'
    Check ($null -eq (Get-ReusableProgram $d 'absent' 'bin/absent.exe' 'f1')) 'no stamp: built'
    Check ($null -eq (Get-ReusableProgram $null 'good' 'bin/good.exe' 'f1')) 'no artifact: built'
    Check ((Get-ReusableProgram $d 'good' 'bin/good.exe' 'f1') -eq (Join-Path $d 'bin/good.exe')) 'matching stamp and program: taken'
    Check ((Get-ReusableProgram $d 'check' $null 'f1') -eq '') 'matching check that writes no program: taken'
  } finally {
    Remove-Item -Recurse -Force -LiteralPath $tmp -ErrorAction SilentlyContinue
  }
  if ($script:fail -gt 0) { Write-Host "ci-win-reuse self-test: $($script:fail) failed"; return 1 }
  Write-Host 'ci-win-reuse self-test: all passed'
  return 0
}

$script:SelfPath = $PSCommandPath
if ($SelfTest) { exit (Invoke-ReuseSelfTest) }
