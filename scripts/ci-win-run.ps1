param(
  [Parameter(Mandatory)][ValidateSet('shaders', 'shaders-bake', 'host')][string]$Suite,
  [string]$BuildDir = $(switch ($Suite) { 'shaders-bake' { 'build_win_shaders_bake' } 'shaders' { 'build_win_shaders' } default { 'build_win_host' } }),
  [switch]$SkipPass1,
  [switch]$LoadOnly
)

# A test with a Live pattern writes its stdout and stderr straight into files (its own handles, given to it by
# CreateProcess in scripts/ci-win-live-launch.cs), which this thread reads on (Read-LiveLines, each pass of the
# loop below): the lines matching the pattern are shown at once, so a test killed by the job's timeout still leaves
# them (win_player_test's hang stacks). All of its output is shown with the rest when it ends. No pipe: a 4 KiB
# pipe drained by this Normal-priority PowerShell held the AboveNormal win_player_test's UI thread in
# WriteFile for 2.5-9.6 s whenever the CPU-bound tests beside it starved the drain; a write to a file returns
# at once. .NET's Process redirects only to pipes, hence CreateProcess here: the program starts suspended so
# the Process object holds its handle (exit code, Kill) before it can run, let alone end.
# ci-win-build.ps1 precompiles scripts/ci-win-live-launch.cs into $binDir\invar_live_launch.dll so this step loads
# it in <50 ms instead of paying ~11 s for Roslyn Add-Type before launching the first test.

function Start-TestProc($spec, $jobName, $root, $buildDir, $stepSw) {
  $liveLaunchCsPath = "$root\scripts\ci-win-live-launch.cs"
  $liveLaunchDllPath = "$root\$buildDir\bin\invar_live_launch.dll"
  $live = if ($spec.ContainsKey('Live')) { $spec.Live } else { $null }
  $desk = $spec.ContainsKey('Desktop') -and $spec.Desktop
  # FileOut: its stdout and stderr go to $logPath and $errPath. Live: those lines are also read as it runs.
  $p = $null; $fileOut = $false; $tail = $null; $logPath = $null; $errPath = $null
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  if ($live) {
    try {
      if (-not ('InvarFileOutProcess' -as [type])) {
        if (Test-Path -LiteralPath $liveLaunchDllPath -PathType Leaf) {
          try {
            [void][System.Reflection.Assembly]::LoadFrom($liveLaunchDllPath)
          } catch {
            Write-Host "${jobName}: precompiled invar_live_launch.dll failed to load, falling back to Add-Type: $_"
          }
        }
        if (-not ('InvarFileOutProcess' -as [type])) {
          Add-Type -Path $liveLaunchCsPath
        }
      }
      $logPath = "$root\$buildDir\$($spec.Name).stdout.log"
      $errPath = "$root\$buildDir\$($spec.Name).stderr.log"
      $p = [InvarFileOutProcess]::Start($spec.Exe, [string[]]@($spec.Args), $root, $spec.Env, $logPath, $errPath)
      $fileOut = $true
    } catch {
      # Not started (a failed start ends the suspended program before it runs): it runs on pipes as any
      # other test, its output shown only when it ends.
      Write-Host "${jobName}: $($spec.Name) output not on files, not shown live: $_"
      $live = $null; $p = $null
    }
  }
  if ($fileOut) {
    # It runs already: a reader that cannot open only loses the live lines, never the run or its output.
    try {
      $tail = [System.IO.StreamReader]::new([System.IO.FileStream]::new($logPath, 'Open', 'Read', 'ReadWrite, Delete'))
    } catch {
      Write-Host "${jobName}: $($spec.Name) output not shown live: $_"
      $live = $null; $tail = $null
    }
  }
  if (-not $p) {
    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $spec.Exe
    $psi.WorkingDirectory = $root
    foreach ($a in $spec.Args) { [void]$psi.ArgumentList.Add($a) }
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    foreach ($k in $spec.Env.Keys) {
      $v = $spec.Env[$k]
      if ($null -eq $v) {
        $psi.Environment.Remove($k) | Out-Null
      } else {
        $psi.Environment[$k] = $v
      }
    }
    $p = [System.Diagnostics.Process]::new()
    $p.StartInfo = $psi
    [void]$p.Start()
  }
  if ($spec.ContainsKey('Priority')) {
    try { $p.PriorityClass = $spec.Priority } catch { Write-Host "${jobName}: $($spec.Name) keeps its priority: $_" }
  }
  return [PSCustomObject]@{
    Kind = 'test'
    Name = $spec.Name
    Desktop = $desk
    WebView = $spec.ContainsKey('WebView') -and $spec.WebView
    Sleeps = $spec.ContainsKey('Sleeps') -and $spec.Sleeps
    Proc = $p
    Sw = $sw
    Started = $stepSw.Elapsed.TotalSeconds
    Ended = 0.0
    Live = $live
    FileOut = $fileOut
    LogPath = $logPath
    ErrPath = $errPath
    Tail = $tail
    Partial = ''
    Said = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
    OutTask = if ($fileOut) { $null } else { $p.StandardOutput.ReadToEndAsync() }
    ErrTask = if ($fileOut) { $null } else { $p.StandardError.ReadToEndAsync() }
  }
}

function Read-LiveLines($r, $stepSw) {
  $text = $r.Partial + $r.Tail.ReadToEnd()
  $cut = $text.LastIndexOf("`n")
  if ($cut -lt 0) { $r.Partial = $text; return }
  $r.Partial = $text.Substring($cut + 1)
  foreach ($line in $text.Substring(0, $cut).Split("`n")) {
    if ($line -match $r.Live) {
      $line = $line.TrimEnd()
      [void]$r.Said.Add($line)
      Write-Host "[$($r.Name) +$([Math]::Round($stepSw.Elapsed.TotalSeconds, 1))s] $line"
    }
  }
}

# Whether a test may start as far as its After goes: another test has said a line (a whole one, of those its Live
# pattern shows), or is over, or has run MaxSec, whichever comes first. The last is said: the line never came in time.
function Test-AfterOpen($spec, $pending, $running, $jobName) {
  if (-not $spec.ContainsKey('After')) { return $true }
  $after = $spec.After
  if (@($pending | Where-Object { $_.Name -ceq $after.Name }).Count -gt 0) { return $false }
  $r = @($running | Where-Object { $_.Kind -eq 'test' -and $_.Name -ceq $after.Name })
  if ($r.Count -eq 0 -or $r[0].Said.Contains($after.Line)) { return $true }
  if ($r[0].Sw.Elapsed.TotalSeconds -lt $after.MaxSec) { return $false }
  if (-not $after.ContainsKey('Late')) {
    $after.Late = $true
    Write-Host "${jobName}: $($spec.Name) waits no longer: $($after.Name) has not said '$($after.Line)' in $($after.MaxSec) s"
  }
  return $true
}

# Whether a test (its spec, or running) takes one of the places. One that spends its time waiting (Sleeps: on timers, on
# a clip that plays, on a browser) does not: it runs beside the builds and the tests that work.
function Test-TakesPlace($test) { return -not $test.Sleeps }

function Get-PlacesTaken($running) {
  return @($running | Where-Object { Test-TakesPlace $_ }).Count
}

# Read while anything else may still hold the file open for writing (a child the test left behind).
function Read-SharedText($path) {
  $reader = [System.IO.StreamReader]::new([System.IO.FileStream]::new($path, 'Open', 'Read', 'ReadWrite, Delete'))
  try { return $reader.ReadToEnd() } finally { $reader.Dispose() }
}

function Get-TailSummary($out, $err, $maxLines = 4, $maxLen = 200) {
  $lines = [System.Collections.Generic.List[string]]::new()
  foreach ($chunk in @($out, $err)) {
    if (-not $chunk) { continue }
    foreach ($line in ($chunk -split "`r?`n")) {
      $t = $line.Trim()
      if ($t) {
        if ($t.Length -gt $maxLen) { $t = $t.Substring(0, $maxLen) + '...' }
        $lines.Add($t)
      }
    }
  }
  if ($lines.Count -eq 0) { return '' }
  $start = [Math]::Max(0, $lines.Count - $maxLines)
  return ($lines.GetRange($start, $lines.Count - $start) -join ' // ')
}

function Write-TestResult($r, $context = '') {
  if ($r.FileOut) {
    if ($r.Tail) { $r.Tail.Dispose() }
    $out = Read-SharedText $r.LogPath
    $err = Read-SharedText $r.ErrPath
  } else {
    $out = $r.OutTask.GetAwaiter().GetResult()
    $err = $r.ErrTask.GetAwaiter().GetResult()
  }
  Write-Host ("=== {0} (exit {1}, {2}ms, +{3:N1}s..+{4:N1}s{5}) ===" -f $r.Name, $r.Proc.ExitCode, $r.Sw.ElapsedMilliseconds, $r.Started, $r.Ended, $context)
  if ($out) { Write-Host $out.TrimEnd() }
  if ($err) { Write-Host $err.TrimEnd() }
  return [PSCustomObject]@{
    Name = $r.Name
    ExitCode = $r.Proc.ExitCode
    ElapsedMs = $r.Sw.ElapsedMilliseconds
    Tail = Get-TailSummary $out $err
    Note = ''
  }
}

function Write-FailedTestsSummary($jobName, $failedTests) {
  if ($null -eq $failedTests -or $failedTests.Count -eq 0) { return }
  $parts = @()
  foreach ($f in $failedTests) {
    $note = if ($f.Note) { ", $($f.Note)" } else { '' }
    $tail = if ($f.Tail) { ": $($f.Tail)" } else { '' }
    $parts += ("{0} (exit {1}, {2}ms{3}){4}" -f $f.Name, $f.ExitCode, $f.ElapsedMs, $note, $tail)
  }
  Write-Host "${jobName}: FAILED TESTS ($($failedTests.Count)): $($parts -join ' | ')"
}

function Get-InvarWinTestSpecs($suite, $root, $buildDir, [switch]$SkipPass1) {
  $binDir = "$root\$buildDir\bin"
  $pass2CacheDir = $null
  # Start the longest tests first in each suite. The media clock keeps running even
  # when the player UI thread is starved, so keep that test at AboveNormal priority.
  if ($suite -eq 'shaders-bake') {
    $specs = @()
    if (-not $SkipPass1) {
      # Prioritize the 26-shader runtime D3DCompile critical path on 2-core runners.
      $specs += @{ Name = 'win_bake_pass1'; Deps = @('win_bake_pass1'); EstSec = 30.0; Exe = "$binDir\win_bake_pass1.exe"; Args = @('--pass1'); Priority = 'AboveNormal'; Env = @{
        INVAR_NO_WARM = '1'
        INVAR_IGNORE_BAKED = '1'
        INVAR_SHADERS = "$root\$buildDir\gen_cso"
        WIN_BAKE_LOG_TIMING = '1'
      }}
    }
  } elseif ($suite -eq 'shaders') {
    $pass2CacheDir = "$root\$buildDir\pass2_runtime_cache"
    $specs = @(
      @{ Name = 'iv_d3d11_test'; Deps = @('iv_d3d11_test'); EstSec = 20.6; Exe = "$binDir\iv_d3d11_test.exe"; Args = @(); Env = @{ INVAR_NO_WARM = '1'; INVAR_REQUIRE_BAKED = '1' }},
      @{ Name = 'win_vbuf_test'; Deps = @('win_vbuf_test'); EstSec = 20.1; Exe = "$binDir\win_vbuf_test.exe"; Args = @(); Env = @{ INVAR_NO_WARM = '1'; INVAR_REQUIRE_BAKED = '1' }},
      @{ Name = 'iv_d3d11_e2e_test'; Deps = @('iv_d3d11_e2e_test'); EstSec = 19.3; Exe = "$binDir\iv_d3d11_e2e_test.exe"; Args = @(); Env = @{ INVAR_NO_WARM = '1'; INVAR_REQUIRE_BAKED = '1' }},
      # pass2_baked_default runs the full numerical suite (9 distinct custom PS shaders plus 2 mesh VS/PS
      # shaders cached into pass2_runtime_cache, asserted below); atlas1024 checks INVAR_ATLAS_SIZE=1024 and
      # keeps empty_verify at 0 .cso for baked core shaders.
      @{ Name = 'pass2_baked_default'; Deps = @('win_render_test'); EstSec = 8.5; Exe = "$binDir\win_render_test.exe"; Args = @('--pass2'); Env = @{
        INVAR_NO_WARM = '1'
        INVAR_IGNORE_BAKED = $null
        INVAR_REQUIRE_BAKED = '1'
        INVAR_ATLAS_SIZE = $null
        INVAR_SHADERS = $pass2CacheDir
      }},
      @{ Name = 'pass2_baked_atlas1024'; Deps = @('win_render_test'); EstSec = 5.7; Exe = "$binDir\win_render_test.exe"; Args = @('--pass2-atlas'); Env = @{
        INVAR_NO_WARM = '1'
        INVAR_IGNORE_BAKED = $null
        INVAR_REQUIRE_BAKED = '1'
        INVAR_ATLAS_SIZE = '1024'
        INVAR_SHADERS = "$root\$buildDir\empty_verify"
      }},
      @{ Name = 'win_d3d_core_test'; Deps = @('win_d3d_core_test'); EstSec = 4.7; Exe = "$binDir\win_d3d_core_test.exe"; Args = @(); Env = @{ INVAR_NO_WARM = '1'; INVAR_REQUIRE_BAKED = '1' }},
      @{ Name = 'win_d3d_passes_test'; Deps = @('win_d3d_passes_test'); EstSec = 1.7; Exe = "$binDir\win_d3d_passes_test.exe"; Args = @(); Env = @{ INVAR_NO_WARM = '1'; INVAR_REQUIRE_BAKED = '1' }},
      @{ Name = 'win_gpu3d_test'; Deps = @('win_gpu3d_test'); EstSec = 0.7; Exe = "$binDir\win_gpu3d_test.exe"; Args = @(); Env = @{ INVAR_NO_WARM = '1'; INVAR_REQUIRE_BAKED = '1' }}
    )
  } else {
    # The first browser started on a machine takes long to have its network (2.8-6 s after it is made, once 19 s), and
    # the others started meanwhile wait as long, each against a time limit of its own. So one part starts it, its first
    # cookie written under a limit made for that; the others start once it is, their browsers up in a few seconds. That
    # came 9-20 s after the part started; 25 s leaves the parts still to start their time within the job's 3 minutes.
    # What a browser keeps it writes through to the disk, each cookie and each profile made, and a part makes some twenty:
    # on the runner's system disk the parts stood in line for that (its queue 20 long, the processors idle). They keep it
    # on the disk of the runner's own temporary folder, which the compilers write to and little else does.
    $webEnv = @{ INVAR_REQUIRE_WEBVIEW2 = '1' }
    if ($env:RUNNER_TEMP) {
      foreach ($name in 'TMP', 'TEMP', 'INVAR_TEST_LOCAL_DIR') { $webEnv[$name] = $env:RUNNER_TEMP }
    }
    $firstCookie = @{ Name = 'win_views_cookie_test'; Line = 'win_views_cookie_test: first cookie written'; MaxSec = 25.0 }
    # Let win_player_test warm up the first IMFMediaEngine before the threads part starts,
    # avoiding dual cold-start contention while keeping threads inside win_player_test's duration.
    $firstPlayer = @{ Name = 'win_player_test'; Line = 'win_player_test: first media engine ready'; MaxSec = 35.0 }
    $cookieLive = '^win_views_cookie_test: (test_|first cookie written)|^view \d+: (open browser|web view made|first page asked for|page loaded|browser page failed)'
    $specs = @(
      @{ Name = 'win_views_cookie_test'; Deps = @('win_views_cookie_test', 'win_views_exit_dll', 'invar_live_launch'); EstSec = 26.0; Sleeps = $true; WebView = $true; Exe = "$binDir\win_views_cookie_test.exe"; Args = @('--part=1'); Env = $webEnv; Live = $cookieLive }
      @{ Name = 'win_views_cookie_test_2'; Deps = @('win_views_cookie_test', 'invar_live_launch'); EstSec = 30.0; Sleeps = $true; WebView = $true; Exe = "$binDir\win_views_cookie_test.exe"; Args = @('--part=2'); Env = $webEnv; Live = $cookieLive; After = $firstCookie.Clone() }
      @{ Name = 'win_views_cookie_test_kept'; Deps = @('win_views_cookie_test', 'invar_live_launch'); EstSec = 32.0; Sleeps = $true; WebView = $true; Exe = "$binDir\win_views_cookie_test.exe"; Args = @('--part=4'); Env = $webEnv; Live = $cookieLive; After = $firstCookie.Clone() }
      @{ Name = 'win_views_cookie_test_popups'; Deps = @('win_views_cookie_test', 'invar_live_launch'); EstSec = 25.0; Sleeps = $true; WebView = $true; Exe = "$binDir\win_views_cookie_test.exe"; Args = @('--part=5'); Env = $webEnv; Live = $cookieLive; After = $firstCookie.Clone() }
      @{ Name = 'win_views_cookie_test_keys'; Deps = @('win_views_cookie_test', 'invar_live_launch'); EstSec = 25.0; Sleeps = $true; WebView = $true; Exe = "$binDir\win_views_cookie_test.exe"; Args = @('--part=3'); Env = $webEnv; Desktop = $true; Live = $cookieLive; After = $firstCookie.Clone() }
      @{ Name = 'win_webview_test_1'; Deps = @('win_webview_test'); EstSec = 20.0; Sleeps = $true; WebView = $true; Exe = "$binDir\win_webview_test.exe"; Args = @('--part=1'); Env = $webEnv; After = $firstCookie.Clone() }
      @{ Name = 'win_webview_test_2'; Deps = @('win_webview_test'); EstSec = 20.0; Sleeps = $true; WebView = $true; Exe = "$binDir\win_webview_test.exe"; Args = @('--part=2'); Env = $webEnv; After = $firstCookie.Clone() }
      @{ Name = 'win_webview_test_3'; Deps = @('win_webview_test'); EstSec = 25.0; Sleeps = $true; WebView = $true; Exe = "$binDir\win_webview_test.exe"; Args = @('--part=3'); Env = $webEnv; After = $firstCookie.Clone() }
      @{ Name = 'win_webview_test_4'; Deps = @('win_webview_test'); EstSec = 30.0; Sleeps = $true; WebView = $true; Exe = "$binDir\win_webview_test.exe"; Args = @('--part=4'); Env = $webEnv; After = $firstCookie.Clone() }
      @{ Name = 'win_player_test'; Deps = @('win_player_test', 'invar_live_launch'); EstSec = 65.0; Sleeps = $true; Exe = "$binDir\win_player_test.exe"; Args = @(); Env = @{}; Priority = 'AboveNormal'; Live = 'win_player_test: first media engine ready|still running after|overslept|hang stacks:' }
      @{ Name = 'win_player_test_threads'; Deps = @('win_player_test', 'invar_live_launch'); EstSec = 40.0; Sleeps = $true; Exe = "$binDir\win_player_test.exe"; Args = @('--part=threads'); Env = @{}; Priority = 'AboveNormal'; Live = 'still running after|overslept|^thread|FAILED|failed waiting'; After = $firstPlayer.Clone() }
      @{ Name = 'win_text_test'; Deps = @('win_text_test'); EstSec = 14.3; Exe = "$binDir\win_text_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'iv_win_text_remote_test'; Deps = @('iv_win_text_remote_test'); EstSec = 0.5; Exe = "$binDir\iv_win_text_remote_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'remote_win_test'; Deps = @('remote_win_test'); EstSec = 4.9; Exe = "$binDir\remote_win_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'win_image_test'; Deps = @('win_image_test'); EstSec = 3.2; Exe = "$binDir\win_image_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'win_updater_test'; Deps = @('win_updater_test'); EstSec = 31.0; Sleeps = $true; Exe = "$binDir\win_updater_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'win_a11y_test'; Deps = @('win_a11y_test'); EstSec = 2.5; Exe = "$binDir\win_a11y_test.exe"; Args = @(); Env = @{}; Desktop = $true }
      @{ Name = 'win_files_test'; Deps = @('win_files_test'); EstSec = 0.2; Exe = "$binDir\win_files_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'win_tray_menu_test'; Deps = @('win_tray_menu_test'); EstSec = 0.1; Exe = "$binDir\win_tray_menu_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'win_system_tip_test'; Deps = @('win_system_tip_test'); EstSec = 0.2; Exe = "$binDir\win_system_tip_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'win_stream_test'; Deps = @('win_stream_test'); EstSec = 0.1; Exe = "$binDir\win_stream_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'win_badge_sched_test'; Deps = @('win_badge_sched_test'); EstSec = 0.1; Exe = "$binDir\win_badge_sched_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'raw_premul_test'; Deps = @('small_tests_b'); EstSec = 0.1; Exe = "$binDir\small_tests_b.exe"; Args = @('raw_premul_test'); Env = @{} }
      @{ Name = 'bands_test'; Deps = @('small_tests_b'); EstSec = 0.1; Exe = "$binDir\small_tests_b.exe"; Args = @('bands_test'); Env = @{} }
      @{ Name = 'hotkey_and_single_instance_test'; Deps = @('small_tests_b'); EstSec = 0.1; Exe = "$binDir\small_tests_b.exe"; Args = @('hotkey_and_single_instance_test'); Env = @{} }
      @{ Name = 'window_place_test'; Deps = @('small_tests_b'); EstSec = 0.1; Exe = "$binDir\small_tests_b.exe"; Args = @('window_place_test'); Env = @{} }
      @{ Name = 'mic_dsp_test'; Deps = @('small_tests_b'); EstSec = 0.1; Exe = "$binDir\small_tests_b.exe"; Args = @('mic_dsp_test'); Env = @{} }
      @{ Name = 'win_mic_test'; Deps = @('win_mic_test'); EstSec = 0.1; Exe = "$binDir\win_mic_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'midi_buf_test'; Deps = @('small_tests_b'); EstSec = 0.1; Exe = "$binDir\small_tests_b.exe"; Args = @('midi_buf_test'); Env = @{} }
      @{ Name = 'locale_parse_test'; Deps = @('small_tests_b'); EstSec = 0.1; Exe = "$binDir\small_tests_b.exe"; Args = @('locale_parse_test'); Env = @{} }
      @{ Name = 'embed_flags_test'; Deps = @('small_tests_b'); EstSec = 0.1; Exe = "$binDir\small_tests_b.exe"; Args = @('embed_flags_test'); Env = @{} }
      @{ Name = 'win_embed_key_test'; Deps = @('small_tests_b'); EstSec = 0.1; Exe = "$binDir\small_tests_b.exe"; Args = @('win_embed_key_test'); Env = @{} }
      @{ Name = 'win_altgr_test'; Deps = @('small_tests_b'); EstSec = 5.9; Exe = "$binDir\small_tests_b.exe"; Args = @('win_altgr_test'); Env = @{}; Desktop = $true }
      @{ Name = 'win_cf_html_test'; Deps = @('small_tests_b'); EstSec = 0.1; Exe = "$binDir\small_tests_b.exe"; Args = @('win_cf_html_test'); Env = @{} }
      @{ Name = 'wake_slots_test'; Deps = @('small_tests_b'); EstSec = 0.2; Exe = "$binDir\small_tests_b.exe"; Args = @('wake_slots_test'); Env = @{} }
      @{ Name = 'embed_prepare_test'; Deps = @('small_tests_b'); EstSec = 0.1; Exe = "$binDir\small_tests_b.exe"; Args = @('embed_prepare_test'); Env = @{} }
      @{ Name = 'win_midi_test'; Deps = @('win_midi_test'); EstSec = 0.8; Exe = "$binDir\win_midi_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'win_ime_test'; Deps = @('small_tests_a'); EstSec = 0.1; Exe = "$binDir\small_tests_a.exe"; Args = @('win_ime_test'); Env = @{} }
      @{ Name = 'win_pointer_route_test'; Deps = @('small_tests_a'); EstSec = 0.1; Exe = "$binDir\small_tests_a.exe"; Args = @('win_pointer_route_test'); Env = @{} }
      @{ Name = 'win_keep_stage_test'; Deps = @('small_tests_a'); EstSec = 0.2; Exe = "$binDir\small_tests_a.exe"; Args = @('win_keep_stage_test'); Env = @{} }
      @{ Name = 'win_role_size_test'; Deps = @('win_role_size_test'); EstSec = 1.1; Exe = "$binDir\win_role_size_test.exe"; Args = @(); Env = @{}; Desktop = $true }
      @{ Name = 'win_place_test'; Deps = @('win_place_test'); EstSec = 0.3; Exe = "$binDir\win_place_test.exe"; Args = @(); Env = @{}; Desktop = $true }
      @{ Name = 'win_quit_test'; Deps = @('win_quit_test'); EstSec = 1.4; Exe = "$binDir\win_quit_test.exe"; Args = @(); Env = @{}; Desktop = $true }
      @{ Name = 'win_idle_test'; Deps = @('small_tests_a'); EstSec = 0.1; Exe = "$binDir\small_tests_a.exe"; Args = @('win_idle_test'); Env = @{} }
      @{ Name = 'win_put_away_test'; Deps = @('small_tests_a'); EstSec = 0.1; Exe = "$binDir\small_tests_a.exe"; Args = @('win_put_away_test'); Env = @{}; Desktop = $true }
      @{ Name = 'first_window_test'; Deps = @('small_tests_a'); EstSec = 0.1; Exe = "$binDir\small_tests_a.exe"; Args = @('first_window_test'); Env = @{}; Desktop = $true }
      @{ Name = 'win_logs_test'; Deps = @('small_tests_a'); EstSec = 0.1; Exe = "$binDir\small_tests_a.exe"; Args = @('win_logs_test'); Env = @{} }
      @{ Name = 'win_stepdown_test'; Deps = @('small_tests_a'); EstSec = 0.2; Exe = "$binDir\small_tests_a.exe"; Args = @('win_stepdown_test'); Env = @{}; Desktop = $true }
      @{ Name = 'win_handover_test'; Deps = @('small_tests_a'); EstSec = 0.1; Exe = "$binDir\small_tests_a.exe"; Args = @('win_handover_test'); Env = @{}; Desktop = $true }
      @{ Name = 'win_occlusion_test'; Deps = @('small_tests_a'); EstSec = 3.0; Exe = "$binDir\small_tests_a.exe"; Args = @('win_occlusion_test'); Env = @{}; Desktop = $true }
      @{ Name = 'win_overlay_test'; Deps = @('small_tests_a'); EstSec = 0.1; Exe = "$binDir\small_tests_a.exe"; Args = @('win_overlay_test'); Env = @{}; Desktop = $true }
      @{ Name = 'win_capture_owner_test'; Deps = @('small_tests_a'); EstSec = 0.1; Exe = "$binDir\small_tests_a.exe"; Args = @('win_capture_owner_test'); Env = @{}; Desktop = $true }
      @{ Name = 'win_round_panel_test'; Deps = @('win_round_panel_test'); EstSec = 3.7; Exe = "$binDir\win_round_panel_test.exe"; Args = @(); Env = @{ INVAR_REQUIRE_ROUND_PANEL = '1' }; Desktop = $true }
      @{ Name = 'remote_common_test'; Deps = @('remote_common_test'); EstSec = 0.1; Exe = "$binDir\remote_common_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'remote_ops_test'; Deps = @('remote_ops_test'); EstSec = 0.1; Exe = "$binDir\remote_ops_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'iv_ax_test'; Deps = @('iv_ax_test'); EstSec = 0.1; Exe = "$binDir\iv_ax_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'win_film_bridge_test'; Deps = @('win_film_bridge_test'); EstSec = 0.1; Exe = "$binDir\win_film_bridge_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'win_embed_sched_test'; Deps = @('win_embed_sched_test'); EstSec = 0.1; Exe = "$binDir\win_embed_sched_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'win_capture_support_test'; Deps = @('win_capture_support_test'); EstSec = 0.1; Exe = "$binDir\win_capture_support_test.exe"; Args = @(); Env = @{} }
      @{ Name = 'win_shared_tex_test'; Deps = @('win_shared_tex_test'); EstSec = 0.1; Exe = "$binDir\win_shared_tex_test.exe"; Args = @(); Env = @{} }
    )
  }
  return [PSCustomObject]@{ Specs = $specs; Pass2CacheDir = $pass2CacheDir }
}

function Initialize-InvarWinSuiteRun($suite, $root, $buildDir, [switch]$SkipPass1) {
  $res = Get-InvarWinTestSpecs $suite $root $buildDir -SkipPass1:$SkipPass1
  if ($suite -eq 'shaders-bake') {
    New-Item -ItemType Directory -Force -Path "$root\$buildDir\gen_cso" | Out-Null
  } elseif ($suite -eq 'shaders') {
    New-Item -ItemType Directory -Force -Path "$root\$buildDir\empty_verify", $res.Pass2CacheDir | Out-Null
    Get-ChildItem -LiteralPath $res.Pass2CacheDir -Filter '*.cso' -File -ErrorAction SilentlyContinue | Remove-Item -Force
  }
  return $res
}

function Test-InvarWinSpecPostCheck($r, $suite, $jobName, $pass2CacheDir) {
  if ($suite -eq 'shaders' -and $r.Name -eq 'pass2_baked_default' -and $r.Proc.ExitCode -eq 0) {
    $runtimeCso = @(Get-ChildItem -LiteralPath $pass2CacheDir -Filter '*.cso' -File -ErrorAction SilentlyContinue).Count
    Write-Host "${jobName}: pass2_runtime_cache .cso count: $runtimeCso"
    if ($runtimeCso -lt 11) {
      Write-Host "${jobName}: FAIL: expected pass2_baked_default to write >=11 custom/mesh .cso files (got $runtimeCso)"
      return $false
    }
  }
  if ($r.Name -eq 'win_views_cookie_test') {
    # A test written and neither put in the table nor called by one that is would never run, and be missed by no one.
    $code = [regex]::Replace([IO.File]::ReadAllText("$PSScriptRoot\..\packages\host\tests\win_views_cookie_test.cpp"), '//[^\n]*', '')
    $tests = @([regex]::Matches($code, '(?m)^static void (test_\w+)\(void\)\s*\{') | ForEach-Object { $_.Groups[1].Value })
    $unrun = @($tests | Where-Object { [regex]::Matches($code, "(?<!static void )\b$_\b").Count -eq 0 })
    Write-Host "${jobName}: win_views_cookie_test.cpp: $($tests.Count) tests written, $($unrun.Count) never run"
    if ($tests.Count -eq 0 -or $unrun.Count -gt 0) {
      Write-Host "${jobName}: FAIL: not in kTests, nor called by a test that is: $($unrun -join ', ')"
      return $false
    }
  }
  return $true
}

if ($LoadOnly) {
  return
}

$jobName = switch ($Suite) { 'shaders-bake' { 'win-shaders-bake' } 'shaders' { 'win-shaders' } default { 'win-host-tests' } }
$ErrorActionPreference = 'Stop'
$stepSw = [System.Diagnostics.Stopwatch]::StartNew()
$root = (Get-Location).Path
$suiteRun = Initialize-InvarWinSuiteRun $Suite $root $BuildDir -SkipPass1:$SkipPass1
$specs = $suiteRun.Specs

$maxProcs = [Math]::Max(2, [Environment]::ProcessorCount)
Write-Host "${jobName}: running all $($specs.Count) tests (maxProcs=$maxProcs)"
$running = [System.Collections.Generic.List[object]]::new()
$failedTests = [System.Collections.Generic.List[object]]::new()
$failed = $false
# Tests whose windows take the real desktop (made foreground, put in front, closed: Desktop) run one at a time,
# the others beside them as before: two at once moved each other's windows (win_occlusion_test's).
# Cap all 9 WebView2 shards to 3..4 concurrent instances (4 on 4-core, 3 on 2-core)
# so non-overlap runs stay within the 180s job timeout.
$maxWebView = [Math]::Max(3, [Math]::Min(4, $maxProcs))
$pending = [System.Collections.Generic.List[object]]::new()
foreach ($t in $specs) { $pending.Add($t) }
while ($pending.Count -gt 0 -or $running.Count -gt 0) {
  $desktopBusy = @($running | Where-Object { $_.Desktop }).Count -gt 0
  $webViewRunning = @($running | Where-Object { $_.WebView }).Count
  $taken = Get-PlacesTaken $running
  $j = 0
  while ($j -lt $pending.Count) {
    $t = $pending[$j]
    $takes = Test-TakesPlace $t
    if ($takes -and $taken -ge $maxProcs) { $j++; continue }
    $desk = $t.ContainsKey('Desktop') -and $t.Desktop
    if ($desk -and $desktopBusy) { $j++; continue }
    $wv = $t.ContainsKey('WebView') -and $t.WebView
    if ($wv -and $webViewRunning -ge $maxWebView) { $j++; continue }
    if (-not (Test-AfterOpen $t $pending $running $jobName)) { $j++; continue }
    $r = Start-TestProc $t $jobName $root $BuildDir $stepSw
    $running.Add($r)
    if ($takes) { $taken++ }
    $pending.RemoveAt($j)
    if ($desk) { $desktopBusy = $true }
    if ($wv) { $webViewRunning++ }
  }
  foreach ($r in $running) {
    if ($r.Live -and $r.Tail) { Read-LiveLines $r $stepSw }
  }
  $exited = $false
  for ($i = $running.Count - 1; $i -ge 0; $i--) {
    if ($running[$i].Proc.HasExited) {
      $r = $running[$i]
      $r.Sw.Stop()
      $r.Ended = $stepSw.Elapsed.TotalSeconds
      $res = Write-TestResult $r
      $failedHere = $false
      if ($r.Proc.ExitCode -ne 0) { $failedHere = $true }
      if (-not (Test-InvarWinSpecPostCheck $r $Suite $jobName $suiteRun.Pass2CacheDir)) {
        $res.Note = 'post-check failed'
        $failedHere = $true
      }
      if ($failedHere) {
        $failedTests.Add($res)
        $failed = $true
      }
      $running.RemoveAt($i)
      $exited = $true
    }
  }
  if (-not $exited -and $running.Count -gt 0) {
    Start-Sleep -Milliseconds 25
  }
}
Write-Host "${jobName}: all $($specs.Count) tests finished at +$([Math]::Round($stepSw.Elapsed.TotalSeconds, 1))s"
Write-FailedTestsSummary $jobName $failedTests
if ($failed) { exit 1 }
