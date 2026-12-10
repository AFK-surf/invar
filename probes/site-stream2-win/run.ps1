# Site stream probe, fourth round, on Windows (exp/win-site-stream2's host): one run, about a minute (two at most),
# its standard output to a file; then its SS2 lines (but the app's pushes, counted), what B saw while each of A's
# stuck answers was held (SS2 CROSS), the JUDGE lines again, and a self-check of the run (SS2_SELFCHECK valid=1|0).
# Send back everything from "===== SS2" on.
param([string]$Exe = ".\site_stream2_probe.exe")
$ErrorActionPreference = "Continue"
$dir = Join-Path $env:TEMP "site_stream2_probe"
Remove-Item -Recurse -Force $dir -ErrorAction SilentlyContinue
New-Item -ItemType Directory $dir | Out-Null
$out = Join-Path $dir "stdout.txt"
$p = Start-Process -FilePath $Exe -PassThru -RedirectStandardOutput $out -RedirectStandardError (Join-Path $dir "stderr.txt")
if (-not $p.WaitForExit(150000)) { "SS2 harness timeout: killed after 150 s"; Stop-Process -Id $p.Id -Force }
"SS2 harness exit=$($p.ExitCode)"
$all = @(Get-Content $out -ErrorAction SilentlyContinue)
"===== SS2"
$all | Where-Object { $_ -match "^(view: WebView2 runtime|SS2)" -and $_ -notmatch "^SS2 push " }
"SS2 pushes=$(@($all | Where-Object { $_ -match '^SS2 push ' }).Count)"
"===== CROSS"
# (B's fetches, by the host's clock, inside each of A's stuck windows: fast = done in 300 ms or less)
$page = @($all | Where-Object { $_ -match "^SS2PAGE " })
$cross = @()
foreach ($w in @("whole", "stream")) {
  $s = $page | Where-Object { $_ -match "A-stuck-$w-start" } | Select-Object -First 1
  $e = $page | Where-Object { $_ -match "A-stuck-$w-end" } | Select-Object -First 1
  if (-not $s -or -not $e) { "SS2 CROSS $w window=missing"; $cross += "SS2 CROSS JUDGE ${w}_blocks_other_view=unknown (no window)"; continue }
  $t0 = [double]($s -split " ")[1]; $t1 = [double]($e -split " ")[1]
  $fast = 0; $slow = 0; $fail = 0
  foreach ($l in $page) {
    if ($l -match "^SS2PAGE ([0-9.]+) B-small k=\d+ ok=(\d) ms=(\d+)") {
      $t = [double]$Matches[1]
      if ($t -lt $t0 -or $t -gt $t1) { continue }
      if ($Matches[2] -eq "0") { $fail++ } elseif ([int]$Matches[3] -le 300) { $fast++ } else { $slow++ }
    }
  }
  "SS2 CROSS $w window_ms=$([int]($t1 - $t0)) b_fast=$fast b_slow=$slow b_failed=$fail"
  $cross += "SS2 CROSS JUDGE ${w}_blocks_other_view=$([int]($fast -eq 0 -and ($slow + $fail) -gt 0)) b_fast=$fast b_slow=$slow b_failed=$fail"
}
"===== JUDGE"
$all | Where-Object { $_ -match "JUDGE" }
$cross
"===== self-check"
$names = @("sse_incremental", "channels", "loop_incremental", "whole_blocks_same_view", "stream_blocks_loop")
$missing = @($names | Where-Object { $n = $_; -not ($all | Where-Object { $_ -match "JUDGE $n" }) })
$aliveA = @($all | Where-Object { $_ -match "^SS2 app page alive" }).Count
$aliveB = @($all | Where-Object { $_ -match "^SS2 app page B alive" }).Count
$done = @($all | Where-Object { $_ -match "page done" }).Count
$fail = @($all | Where-Object { $_ -match "^SS2 app FAIL" })
$valid = [int]($aliveA -ge 1 -and $aliveB -ge 1 -and $missing.Count -eq 0 -and $done -ge 1 -and $fail.Count -eq 0)
"SS2_SELFCHECK valid=$valid alive_a=$aliveA alive_b=$aliveB page_done=$done missing=[$($missing -join ',')] fail=[$($fail -join ' | ')]"
