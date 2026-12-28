# Called after the probe build with the same Pion toolchain and cache.
#   ci-win-updater.ps1             the updater by itself (chains A, B and C)
#   ci-win-updater.ps1 -App <exe> -Prepare  after that: the builds of a real app (examples/backdrop_probe) the next takes
#   ci-win-updater.ps1 -App <exe>  after that: that app opened while it is being updated
param([string]$App = '', [switch]$Prepare)
$ErrorActionPreference = 'Stop'
$root = (Get-Location).Path
$work = "$root\build_win_embed\updater_e2e"
if ($Prepare -and -not $App) { throw '-Prepare needs -App' }
$apps = "$work\apps"
if ($Prepare) {
  $swPrepare = [Diagnostics.Stopwatch]::StartNew()
  Add-Type -Namespace Probe -Name Res -MemberDefinition @'
[DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] public static extern IntPtr BeginUpdateResourceW(string f, bool wipe);
[DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] public static extern bool UpdateResourceW(IntPtr h, IntPtr type, string name, ushort lang, byte[] data, int n);
[DllImport("kernel32.dll", SetLastError = true)] public static extern bool EndUpdateResourceW(IntPtr h, bool drop);
'@
  if (Test-Path $apps) { Remove-Item -Recurse -Force $apps }
  # A build of the app as a release has it: its number and what it is in its own INVAR_ENV resource, the updater beside it.
  function New-Build([int]$build, [string]$how) {
    $dir = "$apps\build$build"
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    Copy-Item $App "$dir\app.exe"
    Copy-Item "$work\invar-updater.exe" "$dir\invar-updater.exe"
    foreach ($f in 'aaa.dat', 'zzz.dat') { Set-Content -NoNewline -Encoding utf8 "$dir\$f" "$build" }
    $text = "INVAR_BUILD=$build`nBACKDROP_PROBE_MODE=update`nUPDATE_APP=$how`nINVAR_SCHEMES=upprobe`n"
    $bytes = [Text.Encoding]::UTF8.GetBytes($text)
    $h = [Probe.Res]::BeginUpdateResourceW("$dir\app.exe", $false)
    if ($h -eq [IntPtr]::Zero -or -not [Probe.Res]::UpdateResourceW($h, [IntPtr]10, 'INVAR_ENV', 0, $bytes, $bytes.Length) -or
        -not [Probe.Res]::EndUpdateResourceW($h, $false)) { throw "INVAR_ENV not written into build $build" }
    if ($build -ne 100) { [IO.Compression.ZipFile]::CreateFromDirectory($dir, "$apps\app-$build.zip", 'Fastest', $false) }
  }
  Add-Type -AssemblyName System.IO.Compression.FileSystem
  New-Build 100 'good'
  New-Build 101 'good'
  New-Build 102 'crash'
  Write-Host "win update app builds: $($swPrepare.ElapsedMilliseconds)ms"
  exit 0
}
if ($App) {
  # The updater is held in the middle of its swap by a file it has to move, kept open here as a virus scanner might; the
  # app is opened by "its person" then, and the file let go. Each case has a folder, an app id and data of its own, and
  # they run at once: they mostly wait.
  foreach ($f in 'build100\app.exe', 'app-101.zip', 'app-102.zip') {
    if (-not (Test-Path "$apps\$f")) { throw "$f is not there: run ci-win-updater.ps1 -App <exe> -Prepare first" }
  }
  $cases = @(
    @{ Name = 'new_file';  Build = 101; Hold = 'zzz'; End = 101; Say = 'opened from the new program, half way through the swap' },
    @{ Name = 'old_file';  Build = 101; Hold = 'aaa'; End = 101; Say = 'opened from the old program, as the swap begins' },
    @{ Name = 'rollback';  Build = 102; Hold = 'zzz'; End = 100; Say = 'the new build crashes, and goes back under the one that waits' },
    @{ Name = 'cut_off';   Build = 101; Hold = 'zzz'; End = 100; Say = 'the updater ends half way through the swap'; Kill = $true }
  )
  $sw = [Diagnostics.Stopwatch]::StartNew()
  $results = $cases | ForEach-Object -ThrottleLimit 4 -Parallel {
    $c = $_; $apps = $using:apps; $work = $using:work
    $dir = "$apps\$($c.Name)"; $install = "$dir\install"; $data = "$dir\data"; $state = "$data\updater"
    $said = [Collections.Generic.List[string]]::new(); $bad = [Collections.Generic.List[string]]::new()
    $held = $null; $upd = $null; $old = $null; $reader = $null
    # Started with an environment of its own: the cases share this process's.
    function Start-In([string]$exe, [string[]]$list) {
      $i = [Diagnostics.ProcessStartInfo]::new($exe)
      $i.UseShellExecute = $false; $i.CreateNoWindow = $true; $i.WorkingDirectory = $dir
      foreach ($a in $list) { $i.ArgumentList.Add($a) }
      $i.Environment['INVAR_APP_ID'] = "dev.invar.update-probe.$($c.Name)"
      $i.Environment['INVAR_DATA_DIR'] = $data
      [Diagnostics.Process]::Start($i)
    }
    function Wait-For([int]$ms, [scriptblock]$test) {
      $t = [Diagnostics.Stopwatch]::StartNew()
      do { if (& $test) { return $true }; Start-Sleep -Milliseconds 50 } while ($t.ElapsedMilliseconds -lt $ms)
      return $false
    }
    # (a program renamed while it runs is said by its new name, in the backup: under $dir all the same)
    function Get-Apps {
      $updId = if ($upd) { $upd.Id } else { -1 }
      @(Get-Process | Where-Object {
        try {
          $p = $_.Path
          $p -and $p.StartsWith("$dir\") -and $_.Id -ne $updId -and (Split-Path -Leaf $p) -notmatch 'updater'
        } catch { $false }
      })
    }
    function Get-AppLog { (Get-ChildItem "$data\logs\log-*.log" -ErrorAction SilentlyContinue | ForEach-Object { try { $s = [IO.File]::Open($_.FullName, 'Open', 'Read', 'ReadWrite,Delete'); $r = [IO.StreamReader]::new($s); $r.ReadToEnd(); $r.Dispose() } catch {} }) -join "`n" }
    try {
      if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
      New-Item -ItemType Directory -Force -Path $state | Out-Null
      Copy-Item -Recurse "$apps\build100" $install
      Copy-Item "$apps\app-$($c.Build).zip" "$dir\app-0.1.$($c.Build)-x64-win.zip"
      $zip = "$dir\app-0.1.$($c.Build)-x64-win.zip"
      $sha = (Get-FileHash -Algorithm SHA256 $zip).Hash.ToLowerInvariant()
      # The run the updater waits for, which stands for the app that asked for the update.
      $old = Start-In "$env:SystemRoot\System32\ping.exe" @('-n', '60', '127.0.0.1')
      $upd = Start-In "$work\invar-updater.exe" @('apply-win', '--state-dir', $state, '--install-dir', $install, '--exe-name', 'app.exe',
        '--archive', $zip, '--sha256', $sha, '--build', "$($c.Build)", '--prev-build', '100', '--wait-pid', "$($old.Id)", '--reopen', '1',
        '--accept-file', "$dir\accept")
      if (-not (Wait-For 15000 { Test-Path "$dir\accept" })) { throw 'the updater did not take the update' }
      $file = if ($c.Hold -eq 'aaa') { "$install\aaa.dat" } else { (Get-ChildItem -Recurse "$state\stage" -Filter zzz.dat | Select-Object -First 1).FullName }
      $held = [IO.File]::Open($file, 'Open', 'Read', 'Read')
      $old.Kill()
      # The swap under way: the journal says so, and the program there is the one wanted.
      $want = if ($c.Hold -eq 'aaa') { 100 } else { $c.Build }
      $size = (Get-FileHash "$apps\build$want\app.exe").Hash
      if (-not (Wait-For 4000 { ((Get-Content -Raw "$state\state.json" -ErrorAction SilentlyContinue) -match '"swapping"') -and
            (Get-FileHash "$install\app.exe" -ErrorAction SilentlyContinue).Hash -eq $size })) { throw 'the swap was not caught half way' }
      $person = Start-In "$install\app.exe" @("upprobe://$($c.Name)/opened?by=person")
      Start-Sleep -Milliseconds 1500
      if ((Get-AppLog) -match 'update app: build') { $bad.Add('the app ran on files half put in place') }
      if ($person.HasExited) { $bad.Add("the app opened then ended at once ($($person.ExitCode))") }
      if ($c.Kill) { $upd.Kill(); $upd.WaitForExit(5000) | Out-Null }
      # The journal read by another as the updater writes the trial down, by one that shares it for deleting (as the app
      # does, all the while) or by one that does not (a scanner, for a moment): no reason to take the update back.
      $share = @{ new_file = 'ReadWrite,Delete'; old_file = 'ReadWrite' }[$c.Name]
      if ($share) { $reader = [IO.File]::Open("$state\state.json", 'Open', 'Read', $share) }
      $held.Dispose(); $held = $null
      if ($c.Name -eq 'old_file') { Start-Sleep -Milliseconds 1000; $reader.Dispose() }
      # The build that crashed is a while in going: what makes it the app's one run is held here (as its process holds it
      # till all of it is gone) until the two started after it, by the updater and by the one that waited, are both there.
      $gone = $null
      if ($c.Name -eq 'rollback') {
        $one = "Local\mbui dev.invar.update-probe.$($c.Name)"
        $null = Wait-For 15000 { [Threading.Mutex]::TryOpenExisting($one, [ref]$gone) -or $upd.HasExited }
        if (-not $gone) { $bad.Add('the new build was never seen to run') }
        $null = Wait-For 5000 { $upd.HasExited -and $person.HasExited -and (Get-Apps).Count -ge 2 }
        Start-Sleep -Milliseconds 300
        if ($gone) { $gone.Dispose() }
      }
      if (-not $upd.WaitForExit(25000)) { $bad.Add('the updater did not end') }
      elseif (-not $c.Kill) {
        $rc = if ($c.End -eq $c.Build) { 0 } else { 1 }
        if ($upd.ExitCode -ne $rc) { $bad.Add("the updater's exit $($upd.ExitCode), not $rc") }
      }
      # One app in the end, with its window, and (where the update ran its course) told the link its person opened.
      $link = [regex]::Escape("upprobe // $($c.Name)/opened?by=person")
      $null = Wait-For 10000 {
        $a = Get-Apps
        $a.Count -eq 1 -and $a[0].MainWindowHandle -ne 0 -and ($c.Kill -or (Get-AppLog) -match $link)
      }
      Start-Sleep -Milliseconds 300
      $a = Get-Apps; $log = Get-AppLog
      if ($a.Count -ne 1) { $bad.Add("$($a.Count) processes of the app: $(($a | ForEach-Object Path) -join ', ')") }
      elseif ($a[0].MainWindowHandle -eq 0) { $bad.Add('the app has no window') }
      elseif ($a[0].Path -ne "$install\app.exe") { $bad.Add("the app runs from $($a[0].Path)") }
      if (-not $c.Kill -and $log -notmatch "build $($c.End) told .*$link") { $bad.Add("build $($c.End) was not told the link") }
      $ms = [regex]::Matches($log, 'update app: build (\d+) started')
      if ($ms.Count -gt 0 -and $ms[$ms.Count - 1].Groups[1].Value -ne "$($c.End)") { $bad.Add('another build ran last') }
      $j = Get-Content -Raw "$state\state.json"
      if ($j -notmatch "`"currentBuild`"\s*:\s*$($c.End)\b") { $bad.Add("not at build $($c.End)") }
      $quarantined = $j -match "`"badBuilds`"\s*:\s*\[[^\]]*$($c.Build)"
      # (a build that crashed once may be tried again)
      if ($quarantined) { $bad.Add("build $($c.Build) quarantined") }
      foreach ($f in 'app.exe', 'invar-updater.exe', 'aaa.dat', 'zzz.dat') {
        if (-not (Test-Path "$install\$f")) { $bad.Add("$f is gone") }
        elseif ((Get-FileHash "$install\$f").Hash -ne (Get-FileHash "$apps\build$($c.End)\$f").Hash) { $bad.Add("$f is not build $($c.End)'s") }
      }
    } catch {
      $pos = ($_.InvocationInfo.PositionMessage -replace '\s+', ' ').Trim()
      if ($pos) { $bad.Add("$_ [$pos]") } else { $bad.Add("$_") }
    } finally {
      if ($held) { $held.Dispose() }
      if ($reader) { $reader.Dispose() }
      if ($bad.Count) {
        $said.Add("state.json: $(Get-Content -Raw "$state\state.json" -ErrorAction SilentlyContinue)")
        foreach ($f in "$state\host-update.log", "$state\updater.log") { if (Test-Path $f) { $said.Add("--- $f"); $said.Add((Get-Content -Raw $f)) } }
        $said.Add('--- the app'); $said.Add((Get-AppLog))
      }
      foreach ($p in @($upd, $old) + (Get-Apps)) { try { if ($p -and -not $p.HasExited) { $p.Kill() } } catch {} }
    }
    [pscustomobject]@{ Name = $c.Name; Say = $c.Say; Bad = @($bad); Said = @($said) }
  }
  $red = @($results | Where-Object { $_.Bad.Count })
  foreach ($r in $results | Sort-Object Name) {
    if ($r.Bad.Count) { Write-Host "WIN_UPDATE_APP_FAILED $($r.Name) ($($r.Say)): $($r.Bad -join '; ')"; $r.Said | ForEach-Object { Write-Host $_ } }
    else { Write-Host "WIN_UPDATE_APP_OK $($r.Name) ($($r.Say))" }
  }
  Write-Host "win update app timing: $($sw.ElapsedMilliseconds)ms"
  if (@($results).Count -ne $cases.Count) { throw "$(@($results).Count) of $($cases.Count) cases ran" }
  if ($red.Count) { throw "the app opened during its update: $($red.Name -join ', ') failed" }
  exit 0
}
if (Test-Path $work) { Remove-Item -Recurse -Force $work }
New-Item -ItemType Directory -Force -Path $work | Out-Null

$updaterExe = "$work\invar-updater.exe"
& $env:PIONC build packages/updater_cli -o $updaterExe
if ($LASTEXITCODE -ne 0) { throw "pionc build packages/updater_cli failed ($LASTEXITCODE)" }
$verOut = & $updaterExe --version
if ($LASTEXITCODE -ne 0) { throw "invar-updater --version failed" }
Write-Host "Built: $verOut"

# Minimal native Windows trial app fixture (supports v100 old, v101 good commit-health, v102 immediate crash)
$trialSrc = "$work\trial_app.c"
@"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
int main(void) {
#if defined(TRIAL_MODE_OLD)
  const char *mode = "old";
#elif defined(TRIAL_MODE_GOOD)
  const char *mode = "good";
#elif defined(TRIAL_MODE_CRASH)
  const char *mode = "crash";
#else
#error "TRIAL_MODE_OLD, TRIAL_MODE_GOOD, or TRIAL_MODE_CRASH must be defined"
#endif
  const char *sdir = getenv("INVAR_UPDATER_STATE_DIR");
  const char *build = getenv("INVAR_UPDATER_BUILD");
  const char *nonce = getenv("INVAR_UPDATER_NONCE");
  if (strcmp(mode, "crash") == 0) return 42;
  if (strcmp(mode, "good") == 0) {
    if (!nonce || !*nonce) {
      if (sdir && *sdir) {
        char logp[MAX_PATH * 2];
        snprintf(logp, sizeof logp, "%s\\reopen.log", sdir);
        FILE *f = fopen(logp, "ab");
        if (f) { fprintf(f, "reopened-good\n"); fclose(f); }
      }
      return 0;
    }
    if (!sdir || !*sdir || !build || !*build) return 11;
    char helper[MAX_PATH * 2], cmd[MAX_PATH * 4];
    GetModuleFileNameA(NULL, helper, sizeof helper);
    char *sep = strrchr(helper, '\\');
    if (!sep) return 12;
    strcpy(sep + 1, "invar-updater.exe");
    snprintf(cmd, sizeof cmd, "\"%s\" commit-health --state-dir \"%s\" --build %s --pid %lu",
             helper, sdir, build, (unsigned long)GetCurrentProcessId());
    STARTUPINFOA si; ZeroMemory(&si, sizeof si); si.cb = sizeof si;
    PROCESS_INFORMATION pi; ZeroMemory(&pi, sizeof pi);
    if (!CreateProcessA(helper, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, sdir, &si, &pi)) return 13;
    WaitForSingleObject(pi.hProcess, 5000);
    DWORD ec = 1; GetExitCodeProcess(pi.hProcess, &ec);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    Sleep(250);
    return (int)ec;
  }
  if (sdir && *sdir) {
    char logp[MAX_PATH * 2];
    snprintf(logp, sizeof logp, "%s\\reopen.log", sdir);
    FILE *f = fopen(logp, "ab");
    if (f) { fprintf(f, "reopened-%s\n", mode); fclose(f); }
  }
  return 0;
}
"@ | Set-Content -Encoding utf8 $trialSrc

$trialSpecs = @(
  @{ Name = 'app_old.exe';   Macro = 'TRIAL_MODE_OLD';   Obj = "$work\old.obj";   Exe = "$work\app_old.exe";   Out = "$work\cl_old.out";   Err = "$work\cl_old.err" },
  @{ Name = 'app_good.exe';  Macro = 'TRIAL_MODE_GOOD';  Obj = "$work\good.obj";  Exe = "$work\app_good.exe";  Out = "$work\cl_good.out";  Err = "$work\cl_good.err" },
  @{ Name = 'app_crash.exe'; Macro = 'TRIAL_MODE_CRASH'; Obj = "$work\crash.obj"; Exe = "$work\app_crash.exe"; Out = "$work\cl_crash.out"; Err = "$work\cl_crash.err" }
)
$trialProcs = @()
$trialFailures = @()
$trialLaunchErr = $null
$trialCapMs = 60000
try {
  foreach ($spec in $trialSpecs) {
    $clArgs = @(
      '/nologo', '/Od', '/W3', '/WX', '/D_CRT_SECURE_NO_WARNINGS',
      "/D$($spec.Macro)",
      "`"$trialSrc`"", "/Fo:`"$($spec.Obj)`"", "/Fe:`"$($spec.Exe)`""
    )
    $startedUtc = [DateTimeOffset]::UtcNow
    $p = Start-Process -FilePath 'cl.exe' -NoNewWindow -PassThru -ArgumentList $clArgs `
      -RedirectStandardOutput $spec.Out -RedirectStandardError $spec.Err
    $null = $p.Handle
    try { $startedUtc = $p.StartTime.ToUniversalTime() } catch {}
    $trialProcs += @{ Spec = $spec; Proc = $p; StartedUtc = $startedUtc }
  }
} catch {
  $trialLaunchErr = $_
  foreach ($item in $trialProcs) {
    try { if (-not $item.Proc.HasExited) { $item.Proc.Kill($true) } } catch {}
  }
} finally {
  foreach ($item in $trialProcs) {
    $spec = $item.Spec
    $proc = $item.Proc
    $startUtc = $item.StartedUtc
    $failedThis = $false
    if (-not $proc.HasExited) {
      $remMs = [int][Math]::Max(0, $trialCapMs - ([DateTimeOffset]::UtcNow - $startUtc).TotalMilliseconds)
      if (-not $proc.WaitForExit($remMs)) {
        try { $proc.Kill($true) } catch {}
        try { $proc.WaitForExit(5000) | Out-Null } catch {}
        $elapsedMs = [int]([DateTimeOffset]::UtcNow - $startUtc).TotalMilliseconds
        $trialFailures += "$($spec.Name) (timeout after ${elapsedMs}ms, cap ${trialCapMs}ms)"
        $failedThis = $true
      }
    }
    if (-not $failedThis) {
      try { $proc.WaitForExit(5000) | Out-Null } catch {}
      $endUtc = [DateTimeOffset]::UtcNow
      try { $endUtc = $proc.ExitTime.ToUniversalTime() } catch {}
      $runMs = [int]($endUtc - $startUtc).TotalMilliseconds
      $ec = $proc.ExitCode
      if ($runMs -gt $trialCapMs) {
        $trialFailures += "$($spec.Name) (exceeded cap: ${runMs}ms > ${trialCapMs}ms, exit $ec)"
        $failedThis = $true
      } elseif ($null -eq $ec -or $ec -ne 0) {
        $trialFailures += "$($spec.Name) (exit $ec)"
        $failedThis = $true
      }
    }
    if ($failedThis) {
      if (Test-Path $spec.Out) { Get-Content $spec.Out }
      if (Test-Path $spec.Err) { Get-Content $spec.Err }
    }
  }
}
$allTrialErrs = @()
if ($null -ne $trialLaunchErr) { $allTrialErrs += "compile trial fixture launch failed: $($trialLaunchErr.Exception.Message)" }
if ($trialFailures.Count -gt 0) { $allTrialErrs += "compile trial fixture(s) failed: $($trialFailures -join ', ')" }
if ($allTrialErrs.Count -gt 0) { throw ($allTrialErrs -join '; ') }

# Chain A: happy path (commit-health + preserve unrelated user file + clean backup)
$installDir = "$work\install"
$stateDir = "$work\state"
New-Item -ItemType Directory -Force -Path $installDir, $stateDir | Out-Null
Copy-Item "$work\app_old.exe" "$installDir\app.exe"
Copy-Item $updaterExe "$installDir\invar-updater.exe"
Set-Content -NoNewline -Encoding utf8 "$installDir\keep-user-note.txt" "precious-user-data"

$pkg101 = "$work\pkg101"
New-Item -ItemType Directory -Force -Path "$pkg101\assets" | Out-Null
Copy-Item "$work\app_good.exe" "$pkg101\app.exe"
Copy-Item $updaterExe "$pkg101\invar-updater.exe"
Set-Content -NoNewline -Encoding utf8 "$pkg101\assets\ver.txt" "101"
$zip101 = "$work\app-0.1.101-x64-win.zip"
Compress-Archive -Path "$pkg101\*" -DestinationPath $zip101
$sha101 = (Get-FileHash -Algorithm SHA256 -Path $zip101).Hash.ToLowerInvariant()
# (the updater removes the archive of a build that was well: chain C has a copy of its own)
$zip101c = "$work\app-0.1.101-x64-win-c.zip"
Copy-Item $zip101 $zip101c
$acceptA = "$stateDir\accept-a.ok"

& $updaterExe apply-win --state-dir $stateDir --install-dir $installDir --exe-name app.exe --archive $zip101 --sha256 $sha101 --build 101 --prev-build 100 --reopen 1 --accept-file $acceptA
if ($LASTEXITCODE -ne 0) { throw "Chain A apply-win failed ($LASTEXITCODE)" }
if (-not (Test-Path $acceptA)) { throw "Chain A accept-file missing" }
$stA = Get-Content -Raw "$stateDir\state.json"
if ($stA -notmatch '"phase"\s*:\s*"committed"' -or $stA -notmatch '"currentBuild"\s*:\s*101') {
  throw "Chain A unexpected state.json: $stA"
}
if ((Get-Content -Raw "$installDir\assets\ver.txt") -ne "101") { throw "Chain A asset missing" }
if ((Get-Content -Raw "$installDir\keep-user-note.txt") -ne "precious-user-data") { throw "Chain A user file corrupted!" }
Write-Host "WIN_UPDATER_E2E_CHAIN_A_OK (committed build 101, user file preserved)"

# Chain B: crash rollback + badBuilds quarantine + reopen old + preserve unrelated user file
$pkg102 = "$work\pkg102"
New-Item -ItemType Directory -Force -Path $pkg102 | Out-Null
Copy-Item "$work\app_crash.exe" "$pkg102\app.exe"
Copy-Item $updaterExe "$pkg102\invar-updater.exe"
Set-Content -NoNewline -Encoding utf8 "$pkg102\crash_only.dat" "should-be-removed"
$zip102 = "$work\app-0.1.102-x64-win.zip"
Compress-Archive -Path "$pkg102\*" -DestinationPath $zip102
$sha102 = (Get-FileHash -Algorithm SHA256 -Path $zip102).Hash.ToLowerInvariant()

# (it is told apart from one crash by chance: quarantined only the second time)
foreach ($bad in '', '102') {
  & $updaterExe apply-win --state-dir $stateDir --install-dir $installDir --exe-name app.exe --archive $zip102 --sha256 $sha102 --build 102 --prev-build 101 --reopen 1
  if ($LASTEXITCODE -eq 0) { throw "Chain B apply-win unexpectedly succeeded on crashing trial" }
  $stB = Get-Content -Raw "$stateDir\state.json"
  if ($stB -notmatch '"currentBuild"\s*:\s*101' -or $stB -notmatch "`"badBuilds`"\s*:\s*\[$bad\]") {
    throw "Chain B unexpected state.json (badBuilds not [$bad]): $stB"
  }
}
if (Test-Path "$installDir\crash_only.dat") { throw "Chain B new-only file not cleaned on rollback" }
if ((Get-Content -Raw "$installDir\keep-user-note.txt") -ne "precious-user-data") { throw "Chain B user file corrupted on rollback!" }
$reopened = $false
for ($k = 0; $k -lt 40; $k++) {
  if ((Test-Path "$stateDir\reopen.log") -and ((Get-Content -Raw "$stateDir\reopen.log") -match 'reopened-good')) {
    $reopened = $true
    break
  }
  Start-Sleep -Milliseconds 50
}
if (-not $reopened) { throw "Chain B did not reopen previous known-good build 101" }
Write-Host "WIN_UPDATER_E2E_CHAIN_B_OK (rolled back to 101, quarantined 102, reopened 101, user file preserved)"

# Chain C: the fixed layout. The program is <root>\current\app.exe at every build, the build before it stays in \lkg; one
# that crashes goes, and its predecessor is in \current again. No link anywhere.
$fixedRoot = "$work\fixed"
$fixedState = "$work\fixed_state"
New-Item -ItemType Directory -Force -Path "$fixedRoot\current", $fixedState | Out-Null
Copy-Item "$work\app_old.exe" "$fixedRoot\current\app.exe"
Copy-Item $updaterExe "$fixedRoot\current\invar-updater.exe"
Set-Content -NoNewline -Encoding utf8 "$fixedRoot\Uninstall.txt" "beside"
New-Item -ItemType File -Force -Path "$fixedRoot\.updater-fixed-layout" | Out-Null
function Test-Fixed([string]$when, [int]$build, [string]$current, [string]$lkg) {
  $st = Get-Content -Raw "$fixedState\state.json"
  if ($st -notmatch "`"currentBuild`"\s*:\s*$build\b") { throw "Chain C ($when) not at build ${build}: $st" }
  if ((Get-FileHash "$fixedRoot\current\app.exe").Hash -ne (Get-FileHash $current).Hash) { throw "Chain C ($when): current is not $current" }
  if ($lkg -and (Get-FileHash "$fixedRoot\lkg\app.exe").Hash -ne (Get-FileHash $lkg).Hash) { throw "Chain C ($when): lkg is not $lkg" }
  if (Test-Path "$fixedRoot\staged") { throw "Chain C ($when): staged is left" }
  if ((Get-Content -Raw "$fixedRoot\Uninstall.txt") -ne 'beside') { throw "Chain C ($when): a file beside the builds changed" }
  if (-not (Test-Path -PathType Leaf "$fixedRoot\.updater-fixed-layout")) { throw "Chain C ($when): the layout's mark is gone" }
  $links = @(Get-ChildItem -Recurse -Force $fixedRoot | Where-Object { $_.Attributes -band [IO.FileAttributes]::ReparsePoint })
  if ($links.Count) { throw "Chain C ($when): links in the layout: $($links.FullName -join ', ')" }
}
& $updaterExe apply-win --state-dir $fixedState --root $fixedRoot --exe-name app.exe --archive $zip101c --sha256 $sha101 --build 101 --prev-build 100 --reopen 1
if ($LASTEXITCODE -ne 0) { throw "Chain C apply-win failed ($LASTEXITCODE)" }
Test-Fixed 'applied' 101 "$work\app_good.exe" "$work\app_old.exe"
& $updaterExe apply-win --state-dir $fixedState --root $fixedRoot --exe-name app.exe --archive $zip102 --sha256 $sha102 --build 102 --prev-build 101 --reopen 1
if ($LASTEXITCODE -eq 0) { throw "Chain C apply-win unexpectedly succeeded on crashing trial" }
Test-Fixed 'rolled back' 101 "$work\app_good.exe" ''
Write-Host "WIN_UPDATER_E2E_CHAIN_C_OK (current\ switched to 101, lkg\ kept 100, 102 rolled back)"
# Chain C expects a nonzero exit from its last apply-win.
exit 0
