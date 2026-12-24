# Called after the probe build with the same Pion toolchain and cache.
$ErrorActionPreference = 'Stop'
$root = (Get-Location).Path
$work = "$root\build_win_embed\updater_e2e"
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
$acceptA = "$stateDir\accept-a.ok"

& $updaterExe apply-win --state-dir $stateDir --install-dir $installDir --exe-name app.exe --archive $zip101 --sha256 $sha101 --build 101 --prev-build 100 --reopen 1 --health-timeout-ms 10000 --accept-file $acceptA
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

& $updaterExe apply-win --state-dir $stateDir --install-dir $installDir --exe-name app.exe --archive $zip102 --sha256 $sha102 --build 102 --prev-build 101 --reopen 1 --health-timeout-ms 5000
if ($LASTEXITCODE -eq 0) { throw "Chain B apply-win unexpectedly succeeded on crashing trial" }
$stB = Get-Content -Raw "$stateDir\state.json"
if ($stB -notmatch '"currentBuild"\s*:\s*101' -or $stB -notmatch '"badBuilds"\s*:\s*\[102\]') {
  throw "Chain B unexpected state.json: $stB"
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
# Chain B expects a nonzero exit from apply-win.
exit 0
