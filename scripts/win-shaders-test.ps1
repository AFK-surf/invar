# The test step of win-shaders.yml (and of win-shaders-tests, on the programs win-shaders built when it only built):
# runs the tests the build step did not run beside the builds, each test's output printed as it ends.
$ErrorActionPreference = 'Stop'
$stepSw = [System.Diagnostics.Stopwatch]::StartNew()
$root = (Get-Location).Path
$binDir = "$root\build_win_shaders\bin"
New-Item -ItemType Directory -Force -Path "$root\build_win_shaders\gen_cso", "$root\build_win_shaders\empty_verify" | Out-Null
. .\build_win_shaders\tests.ps1
$early = @()
if (Test-Path build_win_shaders\tests-run-early.txt) {
  $early = @(Get-Content build_win_shaders\tests-run-early.txt | Where-Object { $_ })
}
$earlyFailedNames = @()
if (Test-Path build_win_shaders\tests-failed-early.txt) {
  $earlyFailedNames = @(Get-Content build_win_shaders\tests-failed-early.txt | Where-Object { $_ })
}
$earlyFailed = $earlyFailedNames.Count
$rest = @($specs | Where-Object { $early -notcontains $_.Name })
Write-Host "win-shaders: $($early.Count) tests ran beside the builds ($earlyFailed failed); running the other $($rest.Count)"
$maxProcs = [Math]::Max(2, [Environment]::ProcessorCount)
$running = [System.Collections.Generic.List[object]]::new()
$done = [System.Collections.Generic.List[object]]::new()
$nextIdx = 0
while ($nextIdx -lt $rest.Count -or $running.Count -gt 0) {
  while ($nextIdx -lt $rest.Count -and $running.Count -lt $maxProcs) {
    $running.Add((Start-TestProc $rest[$nextIdx]))
    $nextIdx++
  }
  $exited = $false
  for ($i = $running.Count - 1; $i -ge 0; $i--) {
    if ($running[$i].Proc.HasExited) {
      $r = $running[$i]
      $r.Sw.Stop()
      $r.Ended = $stepSw.Elapsed.TotalSeconds
      # Each test's output as it ends: a run cut off by the time limit still shows what finished.
      $out = $r.OutTask.GetAwaiter().GetResult()
      $err = $r.ErrTask.GetAwaiter().GetResult()
      Write-Host ("=== {0} (exit {1}, {2}ms, +{3:N1}s..+{4:N1}s) ===" -f $r.Name, $r.Proc.ExitCode, $r.Sw.ElapsedMilliseconds, $r.Started, $r.Ended)
      if ($out) { Write-Host $out.TrimEnd() }
      if ($err) { Write-Host $err.TrimEnd() }
      $done.Add($r)
      $running.RemoveAt($i)
      $exited = $true
    }
  }
  if (-not $exited -and $running.Count -gt 0) {
    Start-Sleep -Milliseconds 25
  }
}
$failed = $earlyFailed -gt 0
foreach ($r in $done) {
  if ($r.Proc.ExitCode -ne 0) { $failed = $true }
}
if ($earlyFailed -gt 0) {
  Write-Host "::error::Run beside the builds and failed (output in the build step's log): $($earlyFailedNames -join ', ')"
}
if ($failed) { exit 1 }
