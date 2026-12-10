# The DevTools protocol probe on Windows (exp/win-cdp-probe's host). First the steps it will tell, listed
# (CDPPROBE_DUMP=1: nothing opened); then one run, about 2 minutes, its standard output to a file; then every CDPPROBE
# line again, grouped by question, and last a self-check of the run (CDPPROBE_SELFCHECK): each step's tag seen or
# not, how many lines were calls with no method (an order read as a call), orders the host did not know, orders told
# before a view's web view was made (done once it was). Send back everything from "===== q1" on.
param([string]$Exe = ".\cdp_probe.exe")
$ErrorActionPreference = "Continue"
$dir = Join-Path $env:TEMP "cdp_probe"
Remove-Item -Recurse -Force $dir -ErrorAction SilentlyContinue
New-Item -ItemType Directory $dir | Out-Null
$env:CDPPROBE_DUMP = "1"
$d = Start-Process -FilePath $Exe -PassThru -RedirectStandardOutput (Join-Path $dir "steps.txt") -RedirectStandardError (Join-Path $dir "steps_err.txt")
if (-not $d.WaitForExit(30000)) { Stop-Process -Id $d.Id -Force }
Remove-Item Env:\CDPPROBE_DUMP
$steps = @(Get-Content (Join-Path $dir "steps.txt") -ErrorAction SilentlyContinue | Where-Object { $_ -like "CDPSTEP *" })
$out = Join-Path $dir "stdout.txt"
$p = Start-Process -FilePath $Exe -PassThru -RedirectStandardOutput $out -RedirectStandardError (Join-Path $dir "stderr.txt")
if (-not $p.WaitForExit(220000)) { "CDPPROBE harness timeout: killed after 220 s"; Stop-Process -Id $p.Id -Force }
"CDPPROBE harness exit=$($p.ExitCode)"
$lines = @(Get-Content $out -ErrorAction SilentlyContinue | Where-Object { $_ -like "CDPPROBE*" })
foreach ($q in @("q1", "q2", "q3", "q4", "q5", "q6")) {
  "===== $q"
  $lines | Where-Object { $_ -match "^CDPPROBE (event )?$q" }
}
"===== other"
$lines | Where-Object { $_ -notmatch "^CDPPROBE (event )?q[1-6]" }
"===== self-check"
$tags = @($steps | ForEach-Object { if ($_ -match '"tag":"([^"]+)"') { $Matches[1] } } | Sort-Object -Unique)
$missing = @($tags | Where-Object { $t = [regex]::Escape($_); -not ($lines | Where-Object { $_ -match "^CDPPROBE (event )?$t " -or $_ -match "^CDPPROBE $t-create " }) })
$empty = @($lines | Where-Object { $_ -match " method= " }).Count
$unknown = @($lines | Where-Object { $_ -match " op=unknown" }).Count
$deferred = @($lines | Where-Object { $_ -match "deferred-no-web" }).Count
$valid = [int]($steps.Count -gt 0 -and $missing.Count -eq 0 -and $empty -eq 0 -and $unknown -eq 0)
"CDPPROBE_SELFCHECK valid=$valid steps=$($steps.Count) tags=$($tags.Count) missing=$($missing.Count) [$($missing -join ',')] empty_method=$empty unknown_op=$unknown deferred=$deferred"
