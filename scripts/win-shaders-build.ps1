# The build step of win-shaders.yml: builds the Windows test programs whose fingerprint changed, and runs the two
# longest tests beside the builds when their programs are not being rebuilt. When what is to build is heavy (see
# Test-BuildIsHeavy) and SPLIT_HEAVY=1, it builds only and says split=true: the win-shaders-tests job then runs the
# tests on these programs, in a job of its own, so neither job goes near the time limit. -BuildOnly builds and runs
# no test whatever is to build. Reads ENV_FP, BIN_CACHE_HIT and SPLIT_HEAVY; writes built, rebuilt and split to
# GITHUB_OUTPUT.
param([switch]$BuildOnly)
$ErrorActionPreference = 'Stop'

# Builds that took 40-87 s each on a slow runner (job logs of 2026-12-10/11): win_a11y_test, win_app_compile (it
# waits on the disk with the rest), win_views_cookie_test, win_vbuf_test. With one of them, or 4 targets or more, the
# builds and the tests after them no longer fit in one job of 180 s on such a runner (jobs of 167-181 s: #959
# rebuilding win_views_cookie_test alone, f306d08f rebuilding 14).
$heavyBuilds = @('win_a11y_test', 'win_app_compile', 'win_views_cookie_test', 'win_vbuf_test')
function Test-BuildIsHeavy([string[]]$names) {
  if ($names.Count -ge 4) { return $true }
  foreach ($n in $names) { if ($heavyBuilds -contains $n) { return $true } }
  return $false
}
$stepSw = [System.Diagnostics.Stopwatch]::StartNew()
if ($env:MEASURE_OBJ_ON_C -eq '1') {
  # (measuring: the compilers' objects and logs on C:, the programs stay where they are)
  New-Item -ItemType Directory -Force -Path build_win_shaders, 'C:\wsb\obj', 'C:\wsb\logs' | Out-Null
  foreach ($d in 'obj', 'logs') {
    if (-not (Test-Path "build_win_shaders\$d")) { New-Item -ItemType Junction -Path "build_win_shaders\$d" -Target "C:\wsb\$d" | Out-Null }
  }
  Write-Host "MEASURE objects and logs on C: ($((Get-Item build_win_shaders\obj).LinkType))"
}
New-Item -ItemType Directory -Force -Path build_win_shaders/bin, build_win_shaders/obj, build_win_shaders/logs, build_win_shaders/stamps | Out-Null
# Small C tests built as two programs, not one each: each test still its own translation unit with its own main
# (renamed by a wrapper file, the test's source untouched), one compiler process and one link per group, and the
# program runs the test it is named (`small_tests_a.exe win_idle_test`), one process per test as before. Each process
# that starts a compiler or a linker costs seconds of waiting on a slow runner's disk whatever it compiles.
$smallGroups = [ordered]@{
  'small_tests_a' = @{ Tests = @('win_ime_test','win_pointer_route_test','win_keep_stage_test','win_idle_test','win_put_away_test','first_window_test'); Flags = @('/nologo','/O2','/W4','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native'); Libs = @('user32.lib') }
  'small_tests_b' = @{ Tests = @('bands_test','raw_premul_test','mic_dsp_test','midi_buf_test','hotkey_and_single_instance_test'); Flags = @('/nologo','/O2','/W4','/WX','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native'); Libs = @() }
}
$smallTargets = @()
foreach ($g in $smallGroups.Keys) {
  $dir = "build_win_shaders\merged\$g"
  New-Item -ItemType Directory -Force -Path $dir | Out-Null
  $srcs = @()
  $decl = ''; $call = ''
  foreach ($t in $smallGroups[$g].Tests) {
    $w = "$dir\$t.c"
    Set-Content -Encoding ascii -Path $w -Value "#define main ${t}_main`n#include `"../../../packages/host/tests/$t.c`"`n"
    $srcs += $w
    $decl += "int ${t}_main(void);`n"
    $call += "  if (strcmp(argv[1], `"$t`") == 0) return ${t}_main();`n"
  }
  $r = "$dir\${g}_runner.c"
  Set-Content -Encoding ascii -Path $r -Value ("#include <stdio.h>`n#include <string.h>`n$decl" + "int main(int argc, char **argv) {`n  if (argc < 2) { fprintf(stderr, `"$g`: name a test`\n`"); return 2; }`n$call  fprintf(stderr, `"$g`: no test %s`\n`", argv[1]);`n  return 2;`n}`n")
  $srcs += $r
  $cargs = @($smallGroups[$g].Flags) + $srcs + @("/Fo:build_win_shaders\obj\$g\", "/Fe:build_win_shaders\bin\$g.exe")
  if ($smallGroups[$g].Libs.Count -gt 0) { $cargs += @('/link') + $smallGroups[$g].Libs }
  $smallTargets += @{ Name = $g; Out = "build_win_shaders\bin\$g.exe"; Args = $cargs }
}
# Ordered longest-first (LPT from CI measurements) to minimize cold-build tail on bounded workers.
$targets = @(
  @{ Name = 'win_a11y_test'; Out = 'build_win_shaders\bin\win_a11y_test.exe'; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_a11y_test.cpp','/Fo:build_win_shaders\obj\win_a11y_test\','/Fe:build_win_shaders\bin\win_a11y_test.exe','/link','ole32.lib','oleaut32.lib','uiautomationcore.lib','runtimeobject.lib','user32.lib') },
  @{ Name = 'win_app_compile'; Exe = 'clang'; Out = $null; Args = @('--target=x86_64-pc-windows-msvc','-c','-O2','-Ipackages/host/compat','-Ipackages/host/native','packages/host/native/win_app.c','-o','build_win_shaders/obj/win_app_compile/win_app.obj') },
  @{ Name = 'win_views_cookie_test'; Out = 'build_win_shaders\bin\win_views_cookie_test.exe'; Args = @('/nologo','/O2','/EHsc','/W3','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\compat','/Ipackages\host\native','/Ipackages\host\native\webview2\1.0.4258.31\build\native\include','packages\host\tests\win_views_cookie_test.cpp','/Fo:build_win_shaders\obj\win_views_cookie_test\','/Fe:build_win_shaders\bin\win_views_cookie_test.exe','/link','/LIBPATH:packages\host\native\webview2\1.0.4258.31\build\native\x64','mfplat.lib','mfreadwrite.lib','mfuuid.lib','d3d11.lib','dxgi.lib','dcomp.lib','advapi32.lib','ole32.lib','oleaut32.lib','shell32.lib','shlwapi.lib','user32.lib','version.lib','windowscodecs.lib') },
  @{ Name = 'win_vbuf_test'; Out = 'build_win_shaders\bin\win_vbuf_test.exe'; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_vbuf_test.cpp','/Fo:build_win_shaders\obj\win_vbuf_test\','/Fe:build_win_shaders\bin\win_vbuf_test.exe','/link','d3d11.lib','d3dcompiler.lib','dcomp.lib','dwmapi.lib','dxgi.lib','gdi32.lib','user32.lib','windowscodecs.lib','ole32.lib') },
  @{ Name = 'win_render_test'; Out = 'build_win_shaders\bin\win_render_test.exe'; Args = @('/nologo','/O2','/EHsc','/DMB_NO_MOONBIT_H','/Ipackages\host\native','packages\host\tests\win_render_test.cpp','packages\host\native\win_render.cpp','/Fo:build_win_shaders\obj\win_render_test\','/Fe:build_win_shaders\bin\win_render_test.exe') },
  @{ Name = 'win_image_test'; Out = 'build_win_shaders\bin\win_image_test.exe'; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_image_test.cpp','/Fo:build_win_shaders\obj\win_image_test\','/Fe:build_win_shaders\bin\win_image_test.exe','/link','d3d11.lib','windowscodecs.lib','ole32.lib','urlmon.lib','shlwapi.lib','shcore.lib','runtimeobject.lib') },
  @{ Name = 'win_a11y_compile'; Out = $null; Args = @('/nologo','/c','/O2','/EHsc','/W3','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\compat','/Ipackages\host\native','packages\host\native\win_a11y.cpp','/Fo:build_win_shaders\obj\win_a11y_compile\') },
  @{ Name = 'bake_win_shaders'; Out = 'build_win_shaders\bin\bake_win_shaders.exe'; Args = @('/nologo','/O2','packages\host\tools\bake_win_shaders.c','/Fo:build_win_shaders\obj\bake_win_shaders\','/Fe:build_win_shaders\bin\bake_win_shaders.exe') },
  @{ Name = 'win_text_test'; Out = 'build_win_shaders\bin\win_text_test.exe'; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','/Ipackages\host\compat','packages\host\tests\win_text_test.cpp','/Fo:build_win_shaders\obj\win_text_test\','/Fe:build_win_shaders\bin\win_text_test.exe','/link','dwrite.lib','d2d1.lib','windowscodecs.lib','user32.lib','ole32.lib') },
  @{ Name = 'win_player_test'; Out = 'build_win_shaders\bin\win_player_test.exe'; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_player_test.cpp','/Fo:build_win_shaders\obj\win_player_test\','/Fe:build_win_shaders\bin\win_player_test.exe','/link','mfplat.lib','mfreadwrite.lib','mfuuid.lib','d3d11.lib','dwmapi.lib','dxgi.lib','windowscodecs.lib','ole32.lib','oleaut32.lib','user32.lib') },
  @{ Name = 'win_stream_compile'; Out = $null; Args = @('/nologo','/c','/O2','/EHsc','/W3','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\compat','/Ipackages\host\native','packages\host\native\win_stream.cpp','/Fo:build_win_shaders\obj\win_stream_compile\') },
  @{ Name = 'win_badge_sched_test'; Out = 'build_win_shaders\bin\win_badge_sched_test.exe'; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_badge_sched_test.cpp','/Fo:build_win_shaders\obj\win_badge_sched_test\','/Fe:build_win_shaders\bin\win_badge_sched_test.exe') },
  @{ Name = 'win_stream_test'; Out = 'build_win_shaders\bin\win_stream_test.exe'; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','/Ipackages\host\compat','packages\host\tests\win_stream_test.cpp','/Fo:build_win_shaders\obj\win_stream_test\','/Fe:build_win_shaders\bin\win_stream_test.exe','/link','d3d11.lib','dxgi.lib','dcomp.lib','ole32.lib') },
  @{ Name = 'win_film_bridge_test'; Out = 'build_win_shaders\bin\win_film_bridge_test.exe'; Args = @('/nologo','/O2','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\compat','/Ipackages\film\native','packages\film\tests\win_film_bridge_test.c','packages\film\native\film_bridge.c','packages\host\native\film_none.c','/Fo:build_win_shaders\obj\win_film_bridge_test\','/Fe:build_win_shaders\bin\win_film_bridge_test.exe') },
  @{ Name = 'win_updater_test'; Out = 'build_win_shaders\bin\win_updater_test.exe'; Args = @('/nologo','/O2','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_updater_test.c','/Fo:build_win_shaders\obj\win_updater_test\','/Fe:build_win_shaders\bin\win_updater_test.exe','/link','shell32.lib','ole32.lib','advapi32.lib','user32.lib','winhttp.lib','bcrypt.lib','version.lib','ws2_32.lib') },
  @{ Name = 'win_files_test'; Out = 'build_win_shaders\bin\win_files_test.exe'; Args = @('/nologo','/O2','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_files_test.c','/Fo:build_win_shaders\obj\win_files_test\','/Fe:build_win_shaders\bin\win_files_test.exe','/link','shell32.lib','ole32.lib','user32.lib') },
  @{ Name = 'win_system_tip_test'; Out = 'build_win_shaders\bin\win_system_tip_test.exe'; Args = @('/nologo','/O2','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_system_tip_test.c','/Fo:build_win_shaders\obj\win_system_tip_test\','/Fe:build_win_shaders\bin\win_system_tip_test.exe','/link','user32.lib','comctl32.lib') },
  @{ Name = 'win_embed_host_compile'; Out = 'build_win_shaders\bin\host_win.exe'; Args = @('/nologo','/O2','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','examples\embed_host\host_win.c','/Fo:build_win_shaders\obj\win_embed_host_compile\','/Fe:build_win_shaders\bin\host_win.exe','/link','/STACK:16777216','user32.lib','gdi32.lib') },
  @{ Name = 'win_shared_tex_test'; Out = 'build_win_shaders\bin\win_shared_tex_test.exe'; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_shared_tex_test.cpp','/Fo:build_win_shaders\obj\win_shared_tex_test\','/Fe:build_win_shaders\bin\win_shared_tex_test.exe') },
  @{ Name = 'win_mic_test'; Out = 'build_win_shaders\bin\win_mic_test.exe'; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_mic_test.cpp','/Fo:build_win_shaders\obj\win_mic_test\','/Fe:build_win_shaders\bin\win_mic_test.exe','/link','ole32.lib') },
  @{ Name = 'win_film_bridge_compile'; Exe = 'clang'; Out = $null; Args = @('--target=x86_64-pc-windows-msvc','-c','-O2','-Wall','-Werror','-D_CRT_SECURE_NO_WARNINGS','-Ipackages/film/native','packages/film/native/film_bridge.c','-o','build_win_shaders/obj/win_film_bridge_compile/film_bridge.obj') },
  @{ Name = 'win_midi_test'; Out = 'build_win_shaders\bin\win_midi_test.exe'; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_midi_test.cpp','/Fo:build_win_shaders\obj\win_midi_test\','/Fe:build_win_shaders\bin\win_midi_test.exe','/link','winmm.lib','user32.lib') },
  @{ Name = 'win_embed_sched_test'; Out = 'build_win_shaders\bin\win_embed_sched_test.exe'; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_embed_sched_test.cpp','/Fo:build_win_shaders\obj\win_embed_sched_test\','/Fe:build_win_shaders\bin\win_embed_sched_test.exe') },
  @{ Name = 'win_quit_test'; Out = 'build_win_shaders\bin\win_quit_test.exe'; Args = @('/nologo','/O2','/W4','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_quit_test.c','/Fo:build_win_shaders\obj\win_quit_test\','/Fe:build_win_shaders\bin\win_quit_test.exe') }
)
$targets = @($targets) + $smallTargets

$root = (Get-Location).Path
$fileHashCache = @{}
$includeRegex = [regex]'^\s*#\s*include\s*"([^"]+)"'
function Get-FileSha256($fullPath) {
  if (-not $fileHashCache.ContainsKey($fullPath)) {
    $fileHashCache[$fullPath] = (Get-FileHash -Algorithm SHA256 -Path $fullPath).Hash
  }
  return $fileHashCache[$fullPath]
}
# A file's resolved includes depend only on the file and the -I list: most targets share headers, so each
# (file, -I list) is read and resolved once (the per-target walk took ~11 s of the step).
$includeCache = @{}
function Get-ResolvedIncludes($cur, $incDirs) {
  $key = "$cur|$($incDirs -join '|')"
  if ($includeCache.ContainsKey($key)) { return $includeCache[$key] }
  $list = [System.Collections.Generic.List[string]]::new()
  $ok = $true
  $curDir = [System.IO.Path]::GetDirectoryName($cur)
  foreach ($line in [System.IO.File]::ReadLines($cur)) {
    $m = $includeRegex.Match($line)
    if (-not $m.Success) { continue }
    $inc = $m.Groups[1].Value
    $resolved = $null
    $tryDirs = @($curDir) + $incDirs.ToArray()
    foreach ($d in $tryDirs) {
      $cand = [System.IO.Path]::GetFullPath((Join-Path $d $inc))
      if (Test-Path -LiteralPath $cand -PathType Leaf) {
        $resolved = $cand
        break
      }
    }
    if ($null -ne $resolved) {
      $list.Add($resolved)
    } elseif ($inc -ne 'moonbit.h') {
      $ok = $false
      break
    }
  }
  $res = [PSCustomObject]@{ Ok = $ok; List = $list }
  $includeCache[$key] = $res
  return $res
}
function Get-TargetFingerprint($t) {
  $exe = if ($t.ContainsKey('Exe')) { $t.Exe } else { 'cl.exe' }
  $incDirs = [System.Collections.Generic.List[string]]::new()
  $queue = [System.Collections.Generic.Queue[string]]::new()
  $seen = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
  foreach ($a in $t.Args) {
    if ($a.StartsWith('/I') -or $a.StartsWith('-I')) {
      $incDirs.Add([System.IO.Path]::GetFullPath((Join-Path $root $a.Substring(2))))
    } elseif ($a -match '\.(c|cpp|h)$') {
      $cand = [System.IO.Path]::GetFullPath((Join-Path $root $a))
      if (Test-Path -LiteralPath $cand -PathType Leaf) {
        if ($seen.Add($cand)) { $queue.Enqueue($cand) }
      }
    }
  }
  while ($queue.Count -gt 0) {
    $cur = $queue.Dequeue()
    # Hash fetched WebView2 SDK headers directly without recursing into their MIDL system-SDK includes (rpc.h, objidl.h, etc.).
    if ($cur.StartsWith($webviewRoot, [System.StringComparison]::OrdinalIgnoreCase)) { continue }
    $incs = Get-ResolvedIncludes $cur $incDirs
    # Fail closed on any unresolved repo-local header so we never serve a stale build.
    if (-not $incs.Ok) { return $null }
    foreach ($resolved in $incs.List) {
      if ($seen.Add($resolved)) { $queue.Enqueue($resolved) }
    }
  }
  $sb = [System.Text.StringBuilder]::new()
  [void]$sb.AppendLine("v4|$compilerId|$exe|$($t.Args -join ' ')")
  foreach ($p in ($seen | Sort-Object)) {
    $rel = [System.IO.Path]::GetRelativePath($root, $p).Replace('\', '/')
    [void]$sb.AppendLine("$rel=$(Get-FileSha256 $p)")
  }
  $bytes = [System.Text.Encoding]::UTF8.GetBytes($sb.ToString())
  $sha = [System.Security.Cryptography.SHA256]::Create()
  try {
    return ([BitConverter]::ToString($sha.ComputeHash($bytes)) -replace '-', '').ToLowerInvariant()
  } finally {
    $sha.Dispose()
  }
}

$dirty = [System.Collections.Generic.List[object]]::new()
$skipped = 0
if ($env:BIN_CACHE_HIT -ne 'true') {
  $fpSw = [System.Diagnostics.Stopwatch]::StartNew()
  # Only the fingerprints need these (starting clang took seconds on a slow runner, on the exact-hit path too).
  $webviewRoot = [System.IO.Path]::GetFullPath((Join-Path $root 'packages\host\native\webview2'))
  $clangVer = ((& clang --version 2>$null | Select-Object -First 1) -as [string])
  if (-not $clangVer) { $clangVer = 'unknown' }
  $compilerId = "$($env:ENV_FP)|$($env:VCToolsVersion)|$($env:WindowsSDKVersion)|$($env:VSCMD_ARG_TGT_ARCH)|$clangVer"
  foreach ($t in $targets) {
    $fp = Get-TargetFingerprint $t
    $stampPath = "build_win_shaders\stamps\$($t.Name).sha256"
    $outReady = ($null -eq $t.Out) -or (Test-Path -LiteralPath $t.Out -PathType Leaf)
    if ($env:MEASURE_BUILD -ne '1' -and $null -ne $fp -and $outReady -and (Test-Path -LiteralPath $stampPath -PathType Leaf)) {
      $prev = (Get-Content -Raw -LiteralPath $stampPath).Trim()
      if ($prev -eq $fp) {
        $skipped++
        continue
      }
    }
    $dirty.Add([PSCustomObject]@{ Target = $t; Fingerprint = $fp; StampPath = $stampPath })
  }
  Write-Host "win-shaders incremental build: $($dirty.Count) to build, $skipped cached (total $($targets.Count))"
  Write-Host "win-shaders fingerprints: $([Math]::Round($fpSw.Elapsed.TotalSeconds, 1))s"
  $dirtyNames = @($dirty | ForEach-Object { $_.Target.Name })
  if ($env:SPLIT_HEAVY -eq '1' -and (Test-BuildIsHeavy $dirtyNames)) {
    $BuildOnly = $true
    Write-Host "win-shaders: heavy build ($($dirtyNames -join ', ')): building only; the tests run in win-shaders-tests"
  }
} else {
  Write-Host "win-shaders binaries: exact cache hit, nothing to build"
}

$root = (Get-Location).Path
$binDir = "$root\build_win_shaders\bin"
New-Item -ItemType Directory -Force -Path "$root\build_win_shaders\gen_cso", "$root\build_win_shaders\empty_verify" | Out-Null

# The tests' launcher and table, shared with the test step below (it dot-sources the same file).
Set-Content -Encoding utf8 -Path build_win_shaders\tests.ps1 -Value @'
function Start-TestProc($spec) {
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
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  $p = [System.Diagnostics.Process]::new()
  $p.StartInfo = $psi
  [void]$p.Start()
  return [PSCustomObject]@{
    Kind = 'test'
    Name = $spec.Name
    Proc = $p
    Sw = $sw
    Started = $stepSw.Elapsed.TotalSeconds
    Ended = 0.0
    OutTask = $p.StandardOutput.ReadToEndAsync()
    ErrTask = $p.StandardError.ReadToEndAsync()
  }
}

# Ordered longest-first (LPT from CI measurements) so win_views_cookie_test (47s) runs alongside pass1_warp_smoke (62s).
$specs = @(
  @{ Name = 'pass1_warp_smoke'; Exe = "$binDir\win_render_test.exe"; Args = @('--pass1'); Env = @{
    MBUI_NO_WARM = '1'
    INVAR_IGNORE_BAKED = '1'
    MBUI_SHADERS = "$root\build_win_shaders\gen_cso"
  }},
  @{ Name = 'win_views_cookie_test'; Exe = "$binDir\win_views_cookie_test.exe"; Args = @(); Env = @{ INVAR_REQUIRE_WEBVIEW2 = '1' }},
  @{ Name = 'win_vbuf_test'; Exe = "$binDir\win_vbuf_test.exe"; Args = @(); Env = @{ MBUI_NO_WARM = '1' }},
  @{ Name = 'pass2_baked_default'; Exe = "$binDir\win_render_test.exe"; Args = @('--pass2'); Env = @{
    MBUI_NO_WARM = '1'
    INVAR_IGNORE_BAKED = $null
    MBUI_SHADERS = "$root\build_win_shaders\empty_verify"
  }},
  @{ Name = 'pass2_baked_atlas1024'; Exe = "$binDir\win_render_test.exe"; Args = @('--pass2'); Env = @{
    MBUI_NO_WARM = '1'
    INVAR_IGNORE_BAKED = $null
    MBUI_ATLAS_SIZE = '1024'
    MBUI_SHADERS = "$root\build_win_shaders\empty_verify"
  }},
  @{ Name = 'win_text_test'; Exe = "$binDir\win_text_test.exe"; Args = @(); Env = @{} },
  @{ Name = 'win_player_test'; Exe = "$binDir\win_player_test.exe"; Args = @(); Env = @{} },
  @{ Name = 'win_image_test'; Exe = "$binDir\win_image_test.exe"; Args = @(); Env = @{} },
  @{ Name = 'win_updater_test'; Exe = "$binDir\win_updater_test.exe"; Args = @(); Env = @{} },
  @{ Name = 'win_a11y_test'; Exe = "$binDir\win_a11y_test.exe"; Args = @(); Env = @{} },
  @{ Name = 'win_files_test'; Exe = "$binDir\win_files_test.exe"; Args = @(); Env = @{} },
  @{ Name = 'win_system_tip_test'; Exe = "$binDir\win_system_tip_test.exe"; Args = @(); Env = @{} },
  @{ Name = 'win_stream_test'; Exe = "$binDir\win_stream_test.exe"; Args = @(); Env = @{} },
  @{ Name = 'win_badge_sched_test'; Exe = "$binDir\win_badge_sched_test.exe"; Args = @(); Env = @{} },
  @{ Name = 'raw_premul_test'; Exe = "$binDir\small_tests_b.exe"; Args = @('raw_premul_test'); Env = @{} },
  @{ Name = 'bands_test'; Exe = "$binDir\small_tests_b.exe"; Args = @('bands_test'); Env = @{} },
  @{ Name = 'hotkey_and_single_instance_test'; Exe = "$binDir\small_tests_b.exe"; Args = @('hotkey_and_single_instance_test'); Env = @{} },
  @{ Name = 'mic_dsp_test'; Exe = "$binDir\small_tests_b.exe"; Args = @('mic_dsp_test'); Env = @{} },
  @{ Name = 'win_mic_test'; Exe = "$binDir\win_mic_test.exe"; Args = @(); Env = @{} },
  @{ Name = 'midi_buf_test'; Exe = "$binDir\small_tests_b.exe"; Args = @('midi_buf_test'); Env = @{} },
  @{ Name = 'win_midi_test'; Exe = "$binDir\win_midi_test.exe"; Args = @(); Env = @{} },
  @{ Name = 'win_ime_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_ime_test'); Env = @{} },
  @{ Name = 'win_pointer_route_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_pointer_route_test'); Env = @{} },
  @{ Name = 'win_keep_stage_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_keep_stage_test'); Env = @{} },
  @{ Name = 'win_quit_test'; Exe = "$binDir\win_quit_test.exe"; Args = @(); Env = @{} },
  @{ Name = 'win_idle_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_idle_test'); Env = @{} },
  @{ Name = 'win_put_away_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('win_put_away_test'); Env = @{} },
  @{ Name = 'first_window_test'; Exe = "$binDir\small_tests_a.exe"; Args = @('first_window_test'); Env = @{} },
  @{ Name = 'win_film_bridge_test'; Exe = "$binDir\win_film_bridge_test.exe"; Args = @(); Env = @{} },
  @{ Name = 'win_embed_sched_test'; Exe = "$binDir\win_embed_sched_test.exe"; Args = @(); Env = @{} },
  @{ Name = 'win_shared_tex_test'; Exe = "$binDir\win_shared_tex_test.exe"; Args = @(); Env = @{} }
)
'@
. .\build_win_shaders\tests.ps1

# The builds share the runner with the two longest tests (pass1_warp_smoke and win_views_cookie_test, ~50 s
# each) when their programs are cached: they start with the builds and nothing else starts here, so they run
# side by side, as on a run with nothing to build, instead of one here and one in the test step. A long test
# whose program is being rebuilt runs in the test step and no shorter test takes its place (a few seconds of
# gain for a build slot). The step ends when all of them have; the cache is saved (next step) and the test
# step runs the rest.
function Start-BuildItem($entry) {
  $t = $entry.Target
  New-Item -ItemType Directory -Force -Path "build_win_shaders\obj\$($t.Name)" | Out-Null
  $outLog = "build_win_shaders\logs\$($t.Name).out.log"
  $errLog = "build_win_shaders\logs\$($t.Name).err.log"
  if ($env:MEASURE_OUT_ON_C -eq '1') {
    New-Item -ItemType Directory -Force -Path "C:\wsb\obj\$($t.Name)", 'C:\wsb\bin', 'C:\wsb\logs' | Out-Null
    $outLog = "C:\wsb\logs\$($t.Name).out.log"; $errLog = "C:\wsb\logs\$($t.Name).err.log"
  }
  $exe = if ($t.ContainsKey('Exe')) { $t.Exe } else { 'cl.exe' }
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  $started = $stepSw.Elapsed.TotalSeconds
  $argv = @($t.Args)
  if ($env:MEASURE_OUT_ON_C -eq '1') {
    # (measuring: objects, programs and logs written to C:, the programs copied back once the builds end)
    $argv = @($argv | ForEach-Object { ([string]$_) -replace '^/Fo:build_win_shaders\\', '/Fo:C:\wsb\' -replace '^/Fe:build_win_shaders\\', '/Fe:C:\wsb\' -replace '^build_win_shaders/obj/', 'C:/wsb/obj/' })
  }
  if ($env:MEASURE_BUILD -eq '1') {
    # (measuring only: where a build's time goes; the fingerprint is of $t.Args, untouched)
    if ($exe -eq 'clang') {
      $argv = @('-ftime-trace') + $(if ($env:MEASURE_INCLUDES -eq '1') { @('-H') } else { @() }) + $argv
    } else {
      $li = [Array]::IndexOf($argv, '/link')
      if ($li -ge 0) {
        $argv = @($argv[0..($li - 1)]) + @('/Bt+') + $(if ($env:MEASURE_INCLUDES -eq '1') { @('/showIncludes') } else { @() }) + @($argv[$li..($argv.Count - 1)]) + @('/time')
      } else {
        $argv = $argv + @('/Bt+') + $(if ($env:MEASURE_INCLUDES -eq '1') { @('/showIncludes') } else { @() })
      }
    }
  }
  $p = Start-Process -FilePath $exe -ArgumentList $argv -NoNewWindow -PassThru -RedirectStandardOutput $outLog -RedirectStandardError $errLog
  $null = $p.Handle # keep the handle so ExitCode and TotalProcessorTime stay readable after exit
  return [PSCustomObject]@{ Kind = 'build'; Entry = $entry; Name = $t.Name; Proc = $p; Out = $outLog; Err = $errLog; Sw = $sw; Started = $started; Ended = 0.0 }
}
$dirtyOut = @{}
$buildState = @{}
foreach ($e in $dirty) {
  $buildState[$e.Target.Name] = 'queued'
  if ($null -ne $e.Target.Out) {
    $dirtyOut[[System.IO.Path]::GetFullPath((Join-Path $root $e.Target.Out)).ToLowerInvariant()] = $e.Target.Name
  }
}
$running = [System.Collections.Generic.List[object]]::new()
$completed = [System.Collections.Generic.List[object]]::new()
$done = [System.Collections.Generic.List[object]]::new()
$nextIdx = 0
$early = @()
if ($dirty.Count -gt 0 -and -not $BuildOnly) {
  # (specs are listed longest first)
  $early = @($specs | Select-Object -First 2 | Where-Object {
    -not $dirtyOut.ContainsKey([System.IO.Path]::GetFullPath($_.Exe).ToLowerInvariant())
  })
  foreach ($spec in $early) { $running.Add((Start-TestProc $spec)) }
}
# --- Runner load while the builds run (only when there is something to build) ---------------------------------
# Every 3 s: the processor queue length, and the processes whose CPU time grew most since the previous sample.
# Started before the builds, stopped after them; printed at the end of this step.
$loadSampler = $null
$loadFlag = Join-Path $env:RUNNER_TEMP 'win-shaders-sampling'
if ($dirty.Count -gt 0) {
  Set-Content -Path $loadFlag -Value '1'
  # Diagnostics only: if the sampler cannot start or report, the step says so and goes on.
  try {
  $loadSampler = Start-ThreadJob -ArgumentList $loadFlag -ScriptBlock {
    param($flag)
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    # Real-time scanning reads every file a compiler opens, and its process (protected) shows no CPU time below.
    try {
      $mp = Get-MpComputerStatus -ErrorAction Stop
      '  defender: real-time protection {0}, on-access {1}' -f $mp.RealTimeProtectionEnabled, $mp.OnAccessProtectionEnabled
    } catch { '  defender: status not readable ({0})' -f $_.Exception.Message }
    $prev = @{}
    foreach ($p in Get-Process) { if ($null -ne $p.CPU) { $prev["$($p.Id)"] = $p.CPU } }
    while (Test-Path $flag) {
      # (3 s between samples, but the step is not held up by more than half a second once the builds end)
      for ($k = 0; $k -lt 6 -and (Test-Path $flag); $k++) { Start-Sleep -Milliseconds 500 }
      if (-not (Test-Path $flag)) { break }
      # Queue length, how busy the processors were, and the disk: busy time and queue (a compiler that waits
      # with the processors idle is waiting on something else).
      $q = 'n/a'; $cpuPct = 'n/a'; $diskBusy = 'n/a'; $diskQ = 'n/a'; $vol = ''
      try {
        $c = (Get-Counter -ErrorAction Stop -Counter @('\System\Processor Queue Length',
          '\Processor(_Total)\% Processor Time', '\PhysicalDisk(_Total)\% Idle Time',
          '\PhysicalDisk(_Total)\Avg. Disk Queue Length', '\LogicalDisk(C:)\% Idle Time', '\LogicalDisk(D:)\% Idle Time',
          '\LogicalDisk(C:)\Disk Read Bytes/sec', '\LogicalDisk(D:)\Disk Read Bytes/sec',
          '\LogicalDisk(C:)\Disk Write Bytes/sec', '\LogicalDisk(D:)\Disk Write Bytes/sec',
          '\Memory\Available MBytes', '\Memory\Pages/sec', '\Paging File(_Total)\% Usage',
          '\LogicalDisk(D:)\Disk Transfers/sec', '\LogicalDisk(D:)\Avg. Disk Bytes/Transfer',
          '\LogicalDisk(D:)\Disk Writes/sec', '\LogicalDisk(C:)\Disk Transfers/sec')).CounterSamples
        foreach ($x in $c) {
          if ($x.Path -like '*\processor queue length') { $q = [int]$x.CookedValue }
          elseif ($x.Path -like '*\% processor time') { $cpuPct = '{0:N0}%' -f $x.CookedValue }
          elseif ($x.Path -like '*\% idle time') { $diskBusy = '{0:N0}%' -f (100 - [Math]::Min(100, $x.CookedValue)) }
          elseif ($x.Path -like '*\avg. disk queue length') { $diskQ = '{0:N1}' -f $x.CookedValue }
          elseif ($x.Path -like '*logicaldisk(*)\% idle time') { $vol += ' {0}busy={1:N0}%' -f ($x.InstanceName.ToUpper()), (100 - [Math]::Min(100, $x.CookedValue)) }
          elseif ($x.Path -like '*logicaldisk(*)\disk read bytes/sec') { $vol += ' {0}r={1:N1}MB/s' -f ($x.InstanceName.ToUpper()), ($x.CookedValue / 1MB) }
          elseif ($x.Path -like '*logicaldisk(*)\disk transfers/sec') { $vol += ' {0}xfer/s={1:N0}' -f ($x.InstanceName.ToUpper()), $x.CookedValue }
          elseif ($x.Path -like '*logicaldisk(*)\avg. disk bytes/transfer') { $vol += ' {0}B/xfer={1:N0}' -f ($x.InstanceName.ToUpper()), $x.CookedValue }
          elseif ($x.Path -like '*logicaldisk(*)\disk writes/sec') { $vol += ' {0}writes/s={1:N0}' -f ($x.InstanceName.ToUpper()), $x.CookedValue }
          elseif ($x.Path -like '*\available mbytes') { $vol += ' free={0:N0}MB' -f $x.CookedValue }
          elseif ($x.Path -like '*\pages/sec') { $vol += ' pages/s={0:N0}' -f $x.CookedValue }
          elseif ($x.Path -like '*paging file(*)\% usage') { $vol += ' pagefile={0:N0}%' -f $x.CookedValue }
          elseif ($x.Path -like '*logicaldisk(*)\disk write bytes/sec') { $vol += ' {0}w={1:N1}MB/s' -f ($x.InstanceName.ToUpper()), ($x.CookedValue / 1MB) }
        }
      } catch {}
      $grew = @()
      $cur = @{}
      foreach ($p in Get-Process) {
        if ($null -eq $p.CPU) { continue }
        $id = "$($p.Id)"
        $cur[$id] = $p.CPU
        $before = if ($prev.ContainsKey($id)) { $prev[$id] } else { 0.0 }
        $d = $p.CPU - $before
        if ($d -gt 0.05) { $grew += [PSCustomObject]@{ Name = $p.ProcessName; D = $d } }
      }
      $prev = $cur
      $top = ($grew | Sort-Object D -Descending | Select-Object -First 5 |
        ForEach-Object { '{0} {1:N1}s' -f $_.Name, $_.D }) -join ', '
      $io = ''
      if ($env:MEASURE_BUILD -eq '1') {
        try {
          $io = (Get-CimInstance Win32_PerfFormattedData_PerfProc_Process -ErrorAction Stop |
            Where-Object { $_.Name -ne '_Total' -and $_.Name -ne 'Idle' -and ($_.IOWriteOperationsPersec -gt 0 -or $_.IODataBytesPersec -gt 0) } |
            Sort-Object IOWriteOperationsPersec -Descending | Select-Object -First 5 |
            ForEach-Object { '{0} w{1:N0}/s {2:N1}MB/s' -f $_.Name, $_.IOWriteOperationsPersec, ($_.IODataBytesPersec / 1MB) }) -join ', '
        } catch {}
      }
      '  +{0,5:N1}s  queue={1} cpu={2} disk busy={3} disk queue={4}{6}  cpu grew: {5}{7}' -f $sw.Elapsed.TotalSeconds,
        $q, $cpuPct, $diskBusy, $diskQ, $top, $vol, $(if ($io) { "  io: $io" } else { '' })
    }
  }
  } catch {
    Write-Host "runner load sampling not started: $($_.Exception.Message)"
    $loadSampler = $null
  }
}
while ($nextIdx -lt $dirty.Count -or $running.Count -gt 0) {
  # Tests still running count against the cores, so builds that compute do not crowd tests that have time
  # limits; their slots go back to the builds as each ends (job 149401728568 built 13 programs two at a time
  # for 79 s after its two tests beside them had ended at +10 s).
  $maxBuilds = [Math]::Max(2, [Environment]::ProcessorCount - @($running | Where-Object { $_.Kind -eq 'test' }).Count)
  while ($nextIdx -lt $dirty.Count -and @($running | Where-Object { $_.Kind -eq 'build' }).Count -lt $maxBuilds) {
    $buildState[$dirty[$nextIdx].Target.Name] = 'running'
    $running.Add((Start-BuildItem $dirty[$nextIdx]))
    $nextIdx++
  }
  $exited = $false
  for ($i = $running.Count - 1; $i -ge 0; $i--) {
    $r = $running[$i]
    if ($r.Proc.HasExited) {
      $r.Sw.Stop()
      $r.Ended = $stepSw.Elapsed.TotalSeconds
      if ($r.Kind -eq 'build') {
        $buildState[$r.Name] = if ($r.Proc.ExitCode -eq 0) { 'ok' } else { 'failed' }
        $completed.Add($r)
      } else {
        $done.Add($r)
      }
      $running.RemoveAt($i)
      $exited = $true
    }
  }
  if (-not $exited -and $running.Count -gt 0) {
    Start-Sleep -Milliseconds 25
  }
}

if ($null -ne $loadSampler) {
  Remove-Item -Path $loadFlag -ErrorAction SilentlyContinue
  $cores = 'n/a'
  try {
    $cpus = @(Get-CimInstance Win32_Processor -ErrorAction Stop)
    $cores = '{0} physical, {1} logical' -f ($cpus | Measure-Object NumberOfCores -Sum).Sum, ($cpus | Measure-Object NumberOfLogicalProcessors -Sum).Sum
  } catch {}
  Write-Host "=== runner load while building (every 3 s; the clock starts with the builds; cores: $cores) ==="
  try {
    Receive-Job -Job $loadSampler -Wait -AutoRemoveJob | ForEach-Object { Write-Host $_ }
  } catch {
    Write-Host "runner load sampling failed: $($_.Exception.Message)"
  }
}

$buildFailed = $false
foreach ($item in $completed) {
  $rc = $item.Proc.ExitCode
  $cpu = $(try { "$([int]$item.Proc.TotalProcessorTime.TotalMilliseconds)ms" } catch { 'n/a' })
  # cpu is the compiler process's own (cl.exe compiles in-process; clang's -cc1 child is not counted).
  Write-Host ("=== build {0} (exit {1}, {2}ms, cpu {3}, +{4:N1}s..+{5:N1}s) ===" -f $item.Name, $rc, $item.Sw.ElapsedMilliseconds, $cpu, $item.Started, $item.Ended)
  if ($env:MEASURE_BUILD -eq '1') { try {
    $lines = @()
    if (Test-Path $item.Out) { $lines += @(Get-Content $item.Out) }
    if (Test-Path $item.Err) { $lines += @(Get-Content $item.Err) }
    $inc = @($lines | Where-Object { $_ -match '^Note: including file:' -or $_ -match '^\.+ ' })
    $uniq = @($inc | ForEach-Object { ($_ -replace '^Note: including file:\s*', '' -replace '^\.+ ', '').Trim().ToLowerInvariant() } | Sort-Object -Unique)
    $sdk = @($uniq | Where-Object { $_ -notmatch 'packages[\\/]' })
    $sumOf = { param($pat) $acc = 0.0; foreach ($l in $lines) { $m = [regex]::Match([string]$l, $pat); if ($m.Success) { $acc += [double]$m.Groups[1].Value } }; $acc }
    $t1 = & $sumOf 'time\(.*c1(?:xx)?\.dll\)=([0-9.]+)s'
    $t2 = & $sumOf 'time\(.*c2\.dll\)=([0-9.]+)s'
    $tl = & $sumOf 'Final: Total time = ([0-9.]+)'
    if ($null -eq $script:incSize) { $script:incSize = @{}; $script:incAll = @{}; $script:catTot = @{} }
    $cat = @{ sdk = 0L; msvc = 0L; ours = 0L; other = 0L }
    foreach ($f in $uniq) {
      if (-not $script:incSize.ContainsKey($f)) { $script:incSize[$f] = $(try { (Get-Item -LiteralPath $f -ErrorAction Stop).Length } catch { 0L }) }
      $k = if ($f -match 'windows kits') { 'sdk' } elseif ($f -match '\\vc\\tools\\msvc|\\vc\\auxiliary') { 'msvc' } elseif ($f -match 'packages[\\/]|examples[\\/]|build_win_shaders') { 'ours' } else { 'other' }
      $cat[$k] += $script:incSize[$f]
      $script:incAll[$f] = $k
    }
    foreach ($k in $cat.Keys) { $script:catTot[$k] = [long]($script:catTot[$k]) + $cat[$k] }
    Write-Host ("MEASURE {0} bytes read: sdk {1:N1} MB, msvc/stl {2:N1} MB, ours {3:N2} MB, other {4:N1} MB" -f $item.Name, ($cat.sdk / 1MB), ($cat.msvc / 1MB), ($cat.ours / 1MB), ($cat.other / 1MB))
    Write-Host ("MEASURE {0} front={1:N1}s back={2:N1}s link={3:N1}s includes={4} (outside packages {5}) wall={6:N1}s" -f $item.Name, $t1, $t2, $tl, $uniq.Count, $sdk.Count, ($item.Sw.ElapsedMilliseconds / 1000.0))
    $lines | Where-Object { $_ -notmatch '^Note: including file:' -and $_ -notmatch '^\.+ ' -and $_ -notmatch '^time\(' } | Select-Object -First 40
    if ($item.Name -eq 'win_app_compile') {
      $tj = Get-ChildItem -Path "build_win_shaders\obj\$($item.Name)" -Filter *.json -ErrorAction SilentlyContinue | Select-Object -First 1
      if ($tj) {
        $ev = (Get-Content -Raw $tj.FullName | ConvertFrom-Json).traceEvents
        foreach ($k in @('Total Frontend', 'Total Backend', 'Total Source', 'Total ExecuteCompiler')) {
          $e = @($ev | Where-Object { $_.name -eq $k }) | Select-Object -First 1
          if ($e) { Write-Host ("MEASURE {0} clang {1}={2:N1}s" -f $item.Name, $k, ($e.dur / 1e6)) }
        }
      }
    }
  } catch { Write-Host "MEASURE $($item.Name): could not read ($($_.Exception.Message))" } } else {
    if (Test-Path $item.Out) { Get-Content $item.Out }
    if (Test-Path $item.Err) { Get-Content $item.Err }
  }
  if ($rc -ne 0) {
    $buildFailed = $true
  } elseif ($null -ne $item.Entry.Fingerprint) {
    Set-Content -NoNewline -Encoding ascii -Path $item.Entry.StampPath -Value $item.Entry.Fingerprint
  }
}
if ($env:BIN_CACHE_HIT -ne 'true' -and -not $buildFailed) {
  "built=true" | Out-File -FilePath $env:GITHUB_OUTPUT -Encoding utf8 -Append
}
# How many programs this run compiled.
if ($env:MEASURE_BUILD -eq '1' -and $null -ne $script:incAll) {
  $u = @{ sdk = 0L; msvc = 0L; ours = 0L; other = 0L }; $un = @{ sdk = 0; msvc = 0; ours = 0; other = 0 }
  foreach ($f in $script:incAll.Keys) { $k = $script:incAll[$f]; $u[$k] += $script:incSize[$f]; $un[$k]++ }
  foreach ($k in 'sdk', 'msvc', 'ours', 'other') {
    Write-Host ("MEASURE headers {0}: read by all targets together {1:N1} MB; distinct files {2}, {3:N1} MB" -f $k, ([long]$script:catTot[$k] / 1MB), $un[$k], ($u[$k] / 1MB))
  }
}
if ($env:MEASURE_BUILD -eq '1') {
  # (measuring: what the builds wrote, by kind, and for a few small tests file by file)
  $all = @(Get-ChildItem -Recurse -File -Path build_win_shaders\obj, build_win_shaders\bin -ErrorAction SilentlyContinue)
  $all | Group-Object { $_.Extension.ToLowerInvariant() } | Sort-Object Count -Descending | ForEach-Object {
    Write-Host ("MEASURE written {0}: {1} files, {2:N1} MB" -f $_.Name, $_.Count, (($_.Group | Measure-Object Length -Sum).Sum / 1MB))
  }
  foreach ($n in 'small_tests_a', 'small_tests_b', 'win_quit_test', 'win_mic_test') {
    $f = @(Get-ChildItem -Recurse -File -Path "build_win_shaders\obj\$n", "build_win_shaders\bin\$n*" -ErrorAction SilentlyContinue | ForEach-Object { '{0} {1:N0}KB' -f $_.Name, ($_.Length / 1KB) })
    Write-Host "MEASURE written by ${n}: $($f -join ', ')"
  }
  $tmpNew = @(Get-ChildItem -File -Path $env:TEMP -ErrorAction SilentlyContinue | Where-Object { $_.LastWriteTime -gt (Get-Date).AddMinutes(-5) })
  Write-Host ("MEASURE TEMP ({0}): {1} files written in the last 5 min, {2:N1} MB" -f $env:TEMP, $tmpNew.Count, (($tmpNew | Measure-Object Length -Sum).Sum / 1MB))
  $tmpNew | Sort-Object Length -Descending | Select-Object -First 5 | ForEach-Object { Write-Host ("MEASURE TEMP file {0} {1:N1} MB written {2:HH:mm:ss}Z created {3:HH:mm:ss}Z" -f $_.Name, ($_.Length / 1MB), $_.LastWriteTimeUtc, $_.CreationTimeUtc) }
}
if ($env:MEASURE_OUT_ON_C -eq '1' -and (Test-Path 'C:\wsb\bin')) {
  $cp = [System.Diagnostics.Stopwatch]::StartNew()
  Copy-Item -Path 'C:\wsb\bin\*' -Destination 'build_win_shaders\bin' -Force
  Write-Host ("MEASURE programs copied from C: to the workspace in {0:N1} s" -f $cp.Elapsed.TotalSeconds)
}
"rebuilt=$($completed.Count)" | Out-File -FilePath $env:GITHUB_OUTPUT -Encoding utf8 -Append
"split=$(if ($BuildOnly -and $env:SPLIT_HEAVY -eq '1') { 'true' } else { 'false' })" | Out-File -FilePath $env:GITHUB_OUTPUT -Encoding utf8 -Append
# The tests run here are reported here; the test step does not run them again and counts their failures.
$earlyFailedNames = [System.Collections.Generic.List[string]]::new()
foreach ($r in $done) {
  $out = $r.OutTask.GetAwaiter().GetResult()
  $err = $r.ErrTask.GetAwaiter().GetResult()
  Write-Host ("=== {0} (exit {1}, {2}ms, +{3:N1}s..+{4:N1}s, beside the builds) ===" -f $r.Name, $r.Proc.ExitCode, $r.Sw.ElapsedMilliseconds, $r.Started, $r.Ended)
  if ($out) { Write-Host $out.TrimEnd() }
  if ($err) { Write-Host $err.TrimEnd() }
  if ($r.Proc.ExitCode -ne 0) { $earlyFailedNames.Add($r.Name) }
}
$earlyFailed = $earlyFailedNames.Count
Set-Content -Encoding utf8 -Path build_win_shaders\tests-run-early.txt -Value (@($done | ForEach-Object { $_.Name }) -join "`n")
Set-Content -Encoding utf8 -Path build_win_shaders\tests-failed-early.txt -Value ($earlyFailedNames -join "`n")
Write-Host "win-shaders: $($completed.Count) built, $($done.Count) tests run beside the builds ($earlyFailed failed), step ends at +$([Math]::Round($stepSw.Elapsed.TotalSeconds, 1))s"
if ($buildFailed) {
  foreach ($spec in $specs) {
    $exeKey = [System.IO.Path]::GetFullPath($spec.Exe).ToLowerInvariant()
    if ($dirtyOut.ContainsKey($exeKey) -and $buildState[$dirtyOut[$exeKey]] -eq 'failed') {
      Write-Host "=== $($spec.Name) (not run: the build of its program failed) ==="
    }
  }
  exit 1
}
