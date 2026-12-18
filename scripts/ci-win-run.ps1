param(
  [Parameter(Mandatory)][ValidateSet('shaders', 'host')][string]$Suite,
  [string]$BuildDir = $(if ($Suite -eq 'shaders') { 'build_win_shaders' } else { 'build_win_host' })
)

$jobName = if ($Suite -eq 'shaders') { 'win-shaders' } else { 'win-host-tests' }
$ErrorActionPreference = 'Stop'
$stepSw = [System.Diagnostics.Stopwatch]::StartNew()
$root = (Get-Location).Path
$binDir = "$root\$BuildDir\bin"

# A test with a Live pattern writes its stdout and stderr straight into files (its own handles, given to it by
# CreateProcess below), which this thread reads on (Read-LiveLines, each pass of the loop below): the lines
# matching the pattern are shown at once, so a test killed by the job's timeout still leaves them
# (win_player_test's hang stacks). All of its output is shown with the rest when it ends. No pipe: a 4 KiB
# pipe drained by this Normal-priority PowerShell held the AboveNormal win_player_test's UI thread in
# WriteFile for 2.5-9.6 s whenever the CPU-bound tests beside it starved the drain; a write to a file returns
# at once. .NET's Process redirects only to pipes, hence CreateProcess here: the program starts suspended so
# the Process object holds its handle (exit code, Kill) before it can run, let alone end.
$liveLaunchCs = @'
using System;
using System.Collections;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

public static class InvarFileOutProcess {
  [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
  struct STARTUPINFO {
    public int cb;
    public string lpReserved, lpDesktop, lpTitle;
    public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
    public short wShowWindow, cbReserved2;
    public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
  }

  [StructLayout(LayoutKind.Sequential)]
  struct PROCESS_INFORMATION {
    public IntPtr hProcess, hThread;
    public int dwProcessId, dwThreadId;
  }

  [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
  static extern bool CreateProcessW(string app, StringBuilder cmd, IntPtr pattr, IntPtr tattr, bool inherit,
    uint flags, IntPtr env, string cwd, ref STARTUPINFO si, out PROCESS_INFORMATION pi);
  [DllImport("kernel32.dll", SetLastError = true)] static extern uint ResumeThread(IntPtr thread);
  [DllImport("kernel32.dll", SetLastError = true)] static extern bool TerminateProcess(IntPtr process, uint code);
  [DllImport("kernel32.dll", SetLastError = true)] static extern bool CloseHandle(IntPtr handle);
  [DllImport("kernel32.dll")] static extern IntPtr GetStdHandle(int which);

  const uint CREATE_SUSPENDED = 0x4, CREATE_UNICODE_ENVIRONMENT = 0x400;
  const int STARTF_USESTDHANDLES = 0x100, STD_INPUT_HANDLE = -10;

  // One argument as CommandLineToArgvW reads it back (what .NET's ArgumentList writes).
  public static void Quote(StringBuilder sb, string a) {
    if (a.Length > 0 && a.IndexOfAny(new[] { ' ', '\t', '\n', '\v', '"' }) < 0) { sb.Append(a); return; }
    sb.Append('"');
    int slashes = 0;
    foreach (char c in a) {
      if (c == '\\') { slashes++; continue; }
      sb.Append('\\', c == '"' ? slashes * 2 + 1 : slashes);
      slashes = 0;
      sb.Append(c);
    }
    sb.Append('\\', slashes * 2);
    sb.Append('"');
  }

  // This process's environment with env over it (a null value removes the name), as CreateProcess takes it.
  public static string EnvBlock(IDictionary env) {
    var vars = new SortedDictionary<string, string>(StringComparer.OrdinalIgnoreCase);
    foreach (DictionaryEntry e in Environment.GetEnvironmentVariables()) vars[(string)e.Key] = (string)e.Value;
    if (env != null) foreach (DictionaryEntry e in env) {
      if (e.Value == null) vars.Remove((string)e.Key); else vars[(string)e.Key] = e.Value.ToString();
    }
    var block = new StringBuilder();
    foreach (var kv in vars) block.Append(kv.Key).Append('=').Append(kv.Value).Append('\0');
    return block.Append('\0').ToString();
  }

  public static Process Start(string exe, string[] args, string cwd, IDictionary env, string outPath, string errPath) {
    var cmd = new StringBuilder();
    Quote(cmd, exe);
    foreach (string a in args) { cmd.Append(' '); Quote(cmd, a); }
    // Synchronous handles (the C runtime's writes need them), inheritable, shared with the reader. This
    // process closes its copies once the program has its own.
    var share = FileShare.ReadWrite | FileShare.Delete | FileShare.Inheritable;
    using (var stdout = new FileStream(outPath, FileMode.Create, FileAccess.Write, share))
    using (var stderr = new FileStream(errPath, FileMode.Create, FileAccess.Write, share)) {
      var si = new STARTUPINFO();
      si.cb = Marshal.SizeOf(typeof(STARTUPINFO));
      si.dwFlags = STARTF_USESTDHANDLES;
      si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
      si.hStdOutput = stdout.SafeFileHandle.DangerousGetHandle();
      si.hStdError = stderr.SafeFileHandle.DangerousGetHandle();
      PROCESS_INFORMATION pi;
      IntPtr envBlock = Marshal.StringToHGlobalUni(EnvBlock(env));
      try {
        if (!CreateProcessW(null, cmd, IntPtr.Zero, IntPtr.Zero, true, CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
            envBlock, cwd, ref si, out pi)) {
          throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateProcess " + exe);
        }
      } finally {
        Marshal.FreeHGlobal(envBlock);
      }
      try {
        Process p = Process.GetProcessById(pi.dwProcessId);
        IntPtr held = p.Handle;
        if (ResumeThread(pi.hThread) == uint.MaxValue) {
          throw new Win32Exception(Marshal.GetLastWin32Error(), "ResumeThread " + exe);
        }
        return p;
      } catch {
        TerminateProcess(pi.hProcess, 1);
        throw;
      } finally {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
      }
    }
  }
}
'@

function Start-TestProc($spec) {
  $live = if ($spec.ContainsKey('Live')) { $spec.Live } else { $null }
  # FileOut: its stdout and stderr go to $logPath and $errPath. Live: those lines are also read as it runs.
  $p = $null; $fileOut = $false; $tail = $null; $logPath = $null; $errPath = $null
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  if ($live) {
    try {
      if (-not ('InvarFileOutProcess' -as [type])) { Add-Type -TypeDefinition $liveLaunchCs -Language CSharp }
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
if ($Suite -eq 'shaders') {
  New-Item -ItemType Directory -Force -Path "$root\$BuildDir\gen_cso", "$root\$BuildDir\empty_verify" | Out-Null
  $specs = @(
    # Prioritize the 26-shader runtime D3DCompile critical path on 2-core runners.
    @{ Name = 'pass1_warp_smoke'; Exe = "$binDir\win_render_test.exe"; Args = @('--pass1'); Priority = 'AboveNormal'; Env = @{
      INVAR_NO_WARM = '1'
      INVAR_IGNORE_BAKED = '1'
      INVAR_SHADERS = "$root\$BuildDir\gen_cso"
    }},
    @{ Name = 'win_vbuf_test'; Exe = "$binDir\win_vbuf_test.exe"; Args = @(); Env = @{ INVAR_NO_WARM = '1'; INVAR_REQUIRE_BAKED = '1' }},
    # pass2_baked_default runs the full numerical suite; atlas1024 checks only INVAR_ATLAS_SIZE=1024, the 26 baked
    # shader hits, the V-text-gamma atlas upload and V18-GlassOverlayDamage.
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
      INVAR_SHADERS = "$root\$BuildDir\empty_verify"
    }}
  )
} else {
  $specs = @(
    @{ Name = 'win_player_test'; Exe = "$binDir\win_player_test.exe"; Args = @(); Env = @{}; Priority = 'AboveNormal'; Live = 'still running after|overslept|hang stacks:' }
    @{ Name = 'win_views_cookie_test'; Exe = "$binDir\win_views_cookie_test.exe"; Args = @(); Env = @{ INVAR_REQUIRE_WEBVIEW2 = '1' }}
    @{ Name = 'win_text_test'; Exe = "$binDir\win_text_test.exe"; Args = @(); Env = @{} }
    # The entry-point check needs MSVC and clang, available on a cache miss.
    if ($env:BIN_CACHE_HIT -ne 'true') {
      $pwsh = (Get-Process -Id $PID).Path
      @{ Name = 'pe_entry_check'; Exe = $pwsh; Args = @('-NoProfile', '-NonInteractive', '-File', "$root\scripts\ci-win-pe-entry-check.ps1", '-BuildDir', $BuildDir); Env = @{} }
    }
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
    @{ Name = 'win_round_panel_test'; Exe = "$binDir\win_round_panel_test.exe"; Args = @(); Env = @{ INVAR_REQUIRE_ROUND_PANEL = '1' }; Desktop = $true }
    @{ Name = 'win_film_bridge_test'; Exe = "$binDir\win_film_bridge_test.exe"; Args = @(); Env = @{} }
    @{ Name = 'win_embed_sched_test'; Exe = "$binDir\win_embed_sched_test.exe"; Args = @(); Env = @{} }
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
