param(
  [Parameter(Mandatory)][ValidateSet('shaders', 'shaders-bake', 'host')][string]$Suite,
  [string]$BuildDir = $(switch ($Suite) { 'shaders-bake' { 'build_win_shaders_bake' } 'shaders' { 'build_win_shaders' } default { 'build_win_host' } }),
  [switch]$SkipPass1
)

$jobName = switch ($Suite) { 'shaders-bake' { 'win-shaders-bake' } 'shaders' { 'win-shaders' } default { 'win-host-tests' } }
$ErrorActionPreference = 'Stop'
$stepSw = [System.Diagnostics.Stopwatch]::StartNew()
$root = (Get-Location).Path
$binDir = "$root\$BuildDir\bin"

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
$liveLaunchCsPath = "$root\scripts\ci-win-live-launch.cs"
$liveLaunchDllPath = "$binDir\invar_live_launch.dll"

function Start-TestProc($spec) {
  $live = if ($spec.ContainsKey('Live')) { $spec.Live } else { $null }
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
      $logPath = "$root\$BuildDir\$($spec.Name).stdout.log"
      $errPath = "$root\$BuildDir\$($spec.Name).stderr.log"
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
    OutTask = if ($fileOut) { $null } else { $p.StandardOutput.ReadToEndAsync() }
    ErrTask = if ($fileOut) { $null } else { $p.StandardError.ReadToEndAsync() }
  }
}

function Read-LiveLines($r) {
  $text = $r.Partial + $r.Tail.ReadToEnd()
  $cut = $text.LastIndexOf("`n")
  if ($cut -lt 0) { $r.Partial = $text; return }
  $r.Partial = $text.Substring($cut + 1)
  foreach ($line in $text.Substring(0, $cut).Split("`n")) {
    if ($line -match $r.Live) {
      Write-Host "[$($r.Name) +$([Math]::Round($stepSw.Elapsed.TotalSeconds, 1))s] $($line.TrimEnd())"
    }
  }
}

# Read while anything else may still hold the file open for writing (a child the test left behind).
function Read-SharedText($path) {
  $reader = [System.IO.StreamReader]::new([System.IO.FileStream]::new($path, 'Open', 'Read', 'ReadWrite, Delete'))
  try { return $reader.ReadToEnd() } finally { $reader.Dispose() }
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
}

# Start the longest tests first in each suite. The media clock keeps running even
# when the player UI thread is starved, so keep that test at AboveNormal priority.
if ($Suite -eq 'shaders-bake') {
  New-Item -ItemType Directory -Force -Path "$root\$BuildDir\gen_cso" | Out-Null
  $specs = @()
  if (-not $SkipPass1) {
    # Prioritize the 26-shader runtime D3DCompile critical path on 2-core runners.
    $specs += @{ Name = 'win_bake_pass1'; Exe = "$binDir\win_bake_pass1.exe"; Args = @('--pass1'); Priority = 'AboveNormal'; Env = @{
      INVAR_NO_WARM = '1'
      INVAR_IGNORE_BAKED = '1'
      INVAR_SHADERS = "$root\$BuildDir\gen_cso"
      WIN_BAKE_LOG_TIMING = '1'
    }}
  }
} elseif ($Suite -eq 'shaders') {
  $pass2CacheDir = "$root\$BuildDir\pass2_runtime_cache"
  New-Item -ItemType Directory -Force -Path "$root\$BuildDir\empty_verify", $pass2CacheDir | Out-Null
  Get-ChildItem -LiteralPath $pass2CacheDir -Filter '*.cso' -File -ErrorAction SilentlyContinue | Remove-Item -Force
  $specs = @(
    @{ Name = 'win_vbuf_test'; Exe = "$binDir\win_vbuf_test.exe"; Args = @(); Env = @{ INVAR_NO_WARM = '1'; INVAR_REQUIRE_BAKED = '1' }},
    @{ Name = 'win_gpu3d_test'; Exe = "$binDir\win_gpu3d_test.exe"; Args = @(); Env = @{ INVAR_NO_WARM = '1'; INVAR_REQUIRE_BAKED = '1' }},
    @{ Name = 'win_d3d_core_test'; Exe = "$binDir\win_d3d_core_test.exe"; Args = @(); Env = @{ INVAR_NO_WARM = '1'; INVAR_REQUIRE_BAKED = '1' }},
    @{ Name = 'win_d3d_passes_test'; Exe = "$binDir\win_d3d_passes_test.exe"; Args = @(); Env = @{ INVAR_NO_WARM = '1'; INVAR_REQUIRE_BAKED = '1' }},
    @{ Name = 'iv_d3d11_test'; Exe = "$binDir\iv_d3d11_test.exe"; Args = @(); Env = @{ INVAR_NO_WARM = '1'; INVAR_REQUIRE_BAKED = '1' }},
    @{ Name = 'iv_d3d11_e2e_test'; Exe = "$binDir\iv_d3d11_e2e_test.exe"; Args = @(); Env = @{ INVAR_NO_WARM = '1'; INVAR_REQUIRE_BAKED = '1' }},
    # pass2_baked_default runs the full numerical suite (9 distinct custom PS shaders plus 2 mesh VS/PS
    # shaders cached into pass2_runtime_cache, asserted below); atlas1024 checks INVAR_ATLAS_SIZE=1024 and
    # keeps empty_verify at 0 .cso for baked core shaders.
    @{ Name = 'pass2_baked_atlas1024'; Exe = "$binDir\win_render_test.exe"; Args = @('--pass2-atlas'); Env = @{
      INVAR_NO_WARM = '1'
      INVAR_IGNORE_BAKED = $null
      INVAR_REQUIRE_BAKED = '1'
      INVAR_ATLAS_SIZE = '1024'
      INVAR_SHADERS = "$root\$BuildDir\empty_verify"
    }},
    @{ Name = 'pass2_baked_default'; Exe = "$binDir\win_render_test.exe"; Args = @('--pass2'); Env = @{
      INVAR_NO_WARM = '1'
      INVAR_IGNORE_BAKED = $null
      INVAR_REQUIRE_BAKED = '1'
      INVAR_ATLAS_SIZE = $null
      MBUI_ATLAS_SIZE = $null  # (its old name too: the renderer still reads it where the new one is unset)
      INVAR_SHADERS = $pass2CacheDir
    }}
  )
} else {
  $specs = @(
    @{ Name = 'win_views_cookie_test'; Exe = "$binDir\win_views_cookie_test.exe"; Args = @(); Env = @{ INVAR_REQUIRE_WEBVIEW2 = '1' }}
    @{ Name = 'win_player_test'; Exe = "$binDir\win_player_test.exe"; Args = @(); Env = @{}; Priority = 'AboveNormal'; Live = 'still running after|overslept|hang stacks:' }
    @{ Name = 'win_text_test'; Exe = "$binDir\win_text_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'iv_win_text_remote_test'; Exe = "$binDir\iv_win_text_remote_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'remote_win_test'; Exe = "$binDir\remote_win_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'win_image_test'; Exe = "$binDir\win_image_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'win_updater_test'; Exe = "$binDir\win_updater_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'updater_sys_test'; Exe = "$binDir\updater_sys_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'win_a11y_test'; Exe = "$binDir\win_a11y_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'win_files_test'; Exe = "$binDir\win_files_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'win_tray_menu_test'; Exe = "$binDir\win_tray_menu_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'win_system_tip_test'; Exe = "$binDir\win_system_tip_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'win_stream_test'; Exe = "$binDir\win_stream_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'win_badge_sched_test'; Exe = "$binDir\win_badge_sched_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'raw_premul_test'; Exe = "$binDir\small_tests_b.exe"; Args = @('raw_premul_test'); Env = @{} }
    @{ Name = 'bands_test'; Exe = "$binDir\small_tests_b.exe"; Args = @('bands_test'); Env = @{} }
    @{ Name = 'hotkey_and_single_instance_test'; Exe = "$binDir\small_tests_b.exe"; Args = @('hotkey_and_single_instance_test'); Env = @{} }
    @{ Name = 'window_place_test'; Exe = "$binDir\small_tests_b.exe"; Args = @('window_place_test'); Env = @{} }
    @{ Name = 'mic_dsp_test'; Exe = "$binDir\small_tests_b.exe"; Args = @('mic_dsp_test'); Env = @{} }
    @{ Name = 'win_mic_test'; Exe = "$binDir\win_mic_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'midi_buf_test'; Exe = "$binDir\small_tests_b.exe"; Args = @('midi_buf_test'); Env = @{} }
    @{ Name = 'locale_parse_test'; Exe = "$binDir\small_tests_b.exe"; Args = @('locale_parse_test'); Env = @{} }
    @{ Name = 'embed_flags_test'; Exe = "$binDir\small_tests_b.exe"; Args = @('embed_flags_test'); Env = @{} }
    @{ Name = 'win_embed_key_test'; Exe = "$binDir\small_tests_b.exe"; Args = @('win_embed_key_test'); Env = @{} }
    @{ Name = 'wake_slots_test'; Exe = "$binDir\small_tests_b.exe"; Args = @('wake_slots_test'); Env = @{} }
    @{ Name = 'win_midi_test'; Exe = "$binDir\win_midi_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'win_ime_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_ime_test'); Env = @{} }
    @{ Name = 'win_pointer_route_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_pointer_route_test'); Env = @{} }
    @{ Name = 'win_keep_stage_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_keep_stage_test'); Env = @{} }
    @{ Name = 'win_role_size_test'; Exe = "$binDir\win_role_size_test.exe"; Args = @(); Env = @{}; Desktop = $true }
    @{ Name = 'win_place_test'; Exe = "$binDir\win_place_test.exe"; Args = @(); Env = @{}; Desktop = $true }
    @{ Name = 'win_quit_test'; Exe = "$binDir\win_quit_test.exe"; Args = @(); Env = @{}; Desktop = $true }
    @{ Name = 'win_idle_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_idle_test'); Env = @{} }
    @{ Name = 'win_put_away_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_put_away_test'); Env = @{}; Desktop = $true }
    @{ Name = 'first_window_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('first_window_test'); Env = @{}; Desktop = $true }
    @{ Name = 'win_logs_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_logs_test'); Env = @{} }
    @{ Name = 'win_stepdown_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_stepdown_test'); Env = @{}; Desktop = $true }
    @{ Name = 'win_handover_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_handover_test'); Env = @{}; Desktop = $true }
    @{ Name = 'win_occlusion_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_occlusion_test'); Env = @{}; Desktop = $true }
    @{ Name = 'win_overlay_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_overlay_test'); Env = @{}; Desktop = $true }
    @{ Name = 'win_capture_owner_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_capture_owner_test'); Env = @{}; Desktop = $true }
    @{ Name = 'win_round_panel_test'; Exe = "$binDir\win_round_panel_test.exe"; Args = @(); Env = @{ INVAR_REQUIRE_ROUND_PANEL = '1' }; Desktop = $true }
    @{ Name = 'remote_common_test'; Exe = "$binDir\remote_common_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'remote_ops_test'; Exe = "$binDir\remote_ops_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'win_film_bridge_test'; Exe = "$binDir\win_film_bridge_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'win_embed_sched_test'; Exe = "$binDir\win_embed_sched_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'win_capture_support_test'; Exe = "$binDir\win_capture_support_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'win_shared_tex_test'; Exe = "$binDir\win_shared_tex_test.exe"; Args = @(); Env = @{} }
  )
}

$maxProcs = [Math]::Max(2, [Environment]::ProcessorCount)
Write-Host "${jobName}: running all $($specs.Count) tests (maxProcs=$maxProcs)"
$running = [System.Collections.Generic.List[object]]::new()
$failed = $false
# Tests whose windows take the real desktop (made foreground, put in front, closed: Desktop) run one at a time,
# the others beside them as before: two at once moved each other's windows (win_occlusion_test's).
$pending = [System.Collections.Generic.List[object]]::new()
foreach ($t in $specs) { $pending.Add($t) }
while ($pending.Count -gt 0 -or $running.Count -gt 0) {
  $desktopBusy = @($running | Where-Object { $_.Desktop }).Count -gt 0
  $j = 0
  while ($j -lt $pending.Count -and $running.Count -lt $maxProcs) {
    $t = $pending[$j]
    $desk = $t.ContainsKey('Desktop') -and $t.Desktop
    if ($desk -and $desktopBusy) { $j++; continue }
    $r = Start-TestProc $t
    $r | Add-Member -NotePropertyName Desktop -NotePropertyValue $desk -Force
    $running.Add($r)
    $pending.RemoveAt($j)
    if ($desk) { $desktopBusy = $true }
  }
  foreach ($r in $running) {
    if ($r.Live -and $r.Tail) { Read-LiveLines $r }
  }
  $exited = $false
  for ($i = $running.Count - 1; $i -ge 0; $i--) {
    if ($running[$i].Proc.HasExited) {
      $r = $running[$i]
      $r.Sw.Stop()
      $r.Ended = $stepSw.Elapsed.TotalSeconds
      Write-TestResult $r
      if ($r.Proc.ExitCode -ne 0) { $failed = $true }
      if ($Suite -eq 'shaders' -and $r.Name -eq 'pass2_baked_default' -and $r.Proc.ExitCode -eq 0) {
        $runtimeCso = @(Get-ChildItem -LiteralPath $pass2CacheDir -Filter '*.cso' -File -ErrorAction SilentlyContinue).Count
        Write-Host "${jobName}: pass2_runtime_cache .cso count: $runtimeCso"
        if ($runtimeCso -lt 11) {
          Write-Host "${jobName}: FAIL: expected pass2_baked_default to write >=11 custom/mesh .cso files (got $runtimeCso)"
          $failed = $true
        }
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
if ($failed) { exit 1 }
