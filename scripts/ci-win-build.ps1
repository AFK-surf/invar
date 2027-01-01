param(
  [Parameter(Mandatory)][ValidateSet('shaders', 'shaders-bake', 'host')][string]$Suite,
  [Parameter(Mandatory)][string]$EnvFp,
  [string]$BuildDir = $(switch ($Suite) { 'shaders-bake' { 'build_win_shaders_bake' } 'shaders' { 'build_win_shaders' } default { 'build_win_host' } }),
  [switch]$OverlapTests
)

$jobName = switch ($Suite) { 'shaders-bake' { 'win-shaders-bake' } 'shaders' { 'win-shaders' } default { 'win-host-tests' } }
$ErrorActionPreference = 'Stop'
if ($OverlapTests -and $Suite -eq 'shaders-bake') {
  throw "-OverlapTests is not supported for suite 'shaders-bake'"
}
$stepSw = [System.Diagnostics.Stopwatch]::StartNew()
$root = (Get-Location).Path
$pwshExe = (Get-Process -Id $PID).Path
New-Item -ItemType Directory -Force -Path "$BuildDir/bin", "$BuildDir/obj", "$BuildDir/logs", "$BuildDir/stamps" | Out-Null

$quote = { param($a) "@(" + (($a | ForEach-Object { "'" + $_.Replace("'", "''") + "'" }) -join ',') + ")" }
if ($Suite -eq 'shaders-bake') {
  $targets = @(
    @{ Name = 'win_bake_pass1'; Out = "$BuildDir\bin\win_bake_pass1.exe"; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tools\win_bake_pass1.cpp',"/Fo:$BuildDir\obj\win_bake_pass1\","/Fe:$BuildDir\bin\win_bake_pass1.exe",'/link','d3d11.lib','d3dcompiler.lib') },
    @{ Name = 'bake_win_shaders'; Out = "$BuildDir\bin\bake_win_shaders.exe"; Args = @('/nologo','/O2','packages\host\tools\bake_win_shaders.c',"/Fo:$BuildDir\obj\bake_win_shaders\","/Fe:$BuildDir\bin\bake_win_shaders.exe") }
  )
} elseif ($Suite -eq 'shaders') {
  # The remote device on Direct3D 11 (remote/iv_d3d11.cpp, on the passes and core alone) with the wire compiled as
  # C11 at /W4 /WX, linked with d3d11.lib and d3dcompiler.lib alone, and driven by its test on WARP.
  $ivD3d11Obj = "$BuildDir\obj\iv_d3d11_test"
  $ivD3d11C = @('/nologo','/c','/O2','/std:c11','/W4','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','packages\host\wire\iv_wire.c',"/Fo:$ivD3d11Obj\")
  $ivD3d11GpuC = @('/nologo','/c','/O2','/DPION_GPU_HOST_ONLY',"/I$BuildDir\gpu_native","$BuildDir\gpu_native\pion_gpu.c","$BuildDir\gpu_native\pion_gpu_d3d11.c","/Fo:$ivD3d11Obj\")
  $ivD3d11Cpp = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/DIV_D3D11_TEST','/Ipackages\host\native','/Ipackages\host\remote',"/I$BuildDir\gpu_native",'packages\host\tests\iv_d3d11_test.cpp','packages\host\remote\iv_d3d11.cpp',"$ivD3d11Obj\iv_wire.obj","$ivD3d11Obj\pion_gpu.obj","$ivD3d11Obj\pion_gpu_d3d11.obj","/Fo:$ivD3d11Obj\","/Fe:$BuildDir\bin\iv_d3d11_test.exe",'/link','d3d11.lib','d3dcompiler.lib')
  $ivD3d11Cmd = "`$ErrorActionPreference = 'Stop'; New-Item -ItemType Directory -Force -Path '$ivD3d11Obj' | Out-Null; & cl.exe $(& $quote $ivD3d11C); if (`$LASTEXITCODE) { exit `$LASTEXITCODE }; & cl.exe $(& $quote $ivD3d11GpuC); if (`$LASTEXITCODE) { exit `$LASTEXITCODE }; & cl.exe $(& $quote $ivD3d11Cpp); exit `$LASTEXITCODE"
  $ivD3d11Encoded = [Convert]::ToBase64String([System.Text.Encoding]::Unicode.GetBytes($ivD3d11Cmd))
  # The Windows producer (remote_win.cpp, DirectWrite text, WIC, iv_host.c and the wire) replayed by the device end to
  # end: the C core as C11 at /W4 /WX (its own objects: not remote_win_test's), then the test, the producer, its text
  # and the device with MSVC, on WARP and a hardware adapter where there is one (iv_d3d11_e2e_test.cpp).
  $ivE2eObj = "$BuildDir\obj\iv_d3d11_e2e_test"
  # (C4310: utf8_sanitize.h's (char)0xef bytes, as remote_win_test)
  $ivE2eC = @('/nologo','/c','/O2','/std:c11','/W4','/WX','/wd4310','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/DINVAR_HOST_TEXT_ONLY','/Ipackages\host\native','/Ipackages\host\compat','/Ipackages\host\remote','/Ipackages\host\wire','/Ipackages\host_remote\native','packages\host\remote\iv_host.c','packages\host\wire\iv_wire.c','packages\host_remote\native\remote_common.c','packages\host_remote\native\remote_ops.c','packages\host\compat\pion_mb_compat.c',"/Fo:$ivE2eObj\")
  $ivE2eGpuC = @('/nologo','/c','/O2','/DPION_GPU_HOST_ONLY',"/I$BuildDir\gpu_native","$BuildDir\gpu_native\pion_gpu.c","$BuildDir\gpu_native\pion_gpu_d3d11.c","/Fo:$ivE2eObj\")
  $ivE2eCpp = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/DIV_D3D11_TEST','/DIV_REMOTE_WIN_TEST_HOOKS','/Ipackages\host\native','/Ipackages\host\compat','/Ipackages\host\remote','/Ipackages\host_remote\native',"/I$BuildDir\gpu_native",'packages\host\tests\iv_d3d11_e2e_test.cpp','packages\host_remote\native\remote_win.cpp','packages\host\native\win_text.cpp','packages\host\remote\iv_d3d11.cpp',"$ivE2eObj\iv_host.obj","$ivE2eObj\iv_wire.obj","$ivE2eObj\remote_common.obj","$ivE2eObj\remote_ops.obj","$ivE2eObj\pion_mb_compat.obj","$ivE2eObj\pion_gpu.obj","$ivE2eObj\pion_gpu_d3d11.obj","/Fo:$ivE2eObj\","/Fe:$BuildDir\bin\iv_d3d11_e2e_test.exe",'/link','d3d11.lib','d3dcompiler.lib','dwrite.lib','d2d1.lib','windowscodecs.lib','ole32.lib','user32.lib')
  $ivE2eCmd = "`$ErrorActionPreference = 'Stop'; New-Item -ItemType Directory -Force -Path '$ivE2eObj' | Out-Null; & cl.exe $(& $quote $ivE2eC); if (`$LASTEXITCODE) { exit `$LASTEXITCODE }; & cl.exe $(& $quote $ivE2eGpuC); if (`$LASTEXITCODE) { exit `$LASTEXITCODE }; & cl.exe $(& $quote $ivE2eCpp); exit `$LASTEXITCODE"
  $ivE2eEncoded = [Convert]::ToBase64String([System.Text.Encoding]::Unicode.GetBytes($ivE2eCmd))
  $targets = @(
    @{ Name = 'win_render_test'; Out = "$BuildDir\bin\win_render_test.exe"; Args = @('/nologo','/O2','/MP','/EHsc','/DMB_NO_MOONBIT_H','/Ipackages\host\native','packages\host\tests\win_render_test.cpp','packages\host\tests\win_import_fixture.cpp','packages\host\native\win_render.cpp',"/Fo:$BuildDir\obj\win_render_test\","/Fe:$BuildDir\bin\win_render_test.exe") },
    @{ Name = 'win_gpu3d_test'; Out = "$BuildDir\bin\win_gpu3d_test.exe"; Args = @('/nologo','/O2','/MP','/EHsc','/DMB_NO_MOONBIT_H','/DPION_GPU_HOST_ONLY','/Ipackages\host\native',"/I$BuildDir\gpu_native",'packages\host\tests\win_gpu3d_test.cpp','packages\host\native\win_render.cpp',"$BuildDir\gpu_native\pion_gpu.c","$BuildDir\gpu_native\pion_gpu_d3d11.c","/Fo:$BuildDir\obj\win_gpu3d_test\","/Fe:$BuildDir\bin\win_gpu3d_test.exe") },
    @{ Name = 'win_vbuf_test'; Out = "$BuildDir\bin\win_vbuf_test.exe"; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_vbuf_test.cpp',"/Fo:$BuildDir\obj\win_vbuf_test\","/Fe:$BuildDir\bin\win_vbuf_test.exe",'/link','d3d11.lib','d3dcompiler.lib','dcomp.lib','dwmapi.lib','dxgi.lib','gdi32.lib','user32.lib','windowscodecs.lib','ole32.lib') },
    # (the core alone: d3d11.lib and d3dcompiler.lib, no window, composition or host linked)
    @{ Name = 'win_d3d_core_test'; Out = "$BuildDir\bin\win_d3d_core_test.exe"; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_d3d_core_test.cpp',"/Fo:$BuildDir\obj\win_d3d_core_test\","/Fe:$BuildDir\bin\win_d3d_core_test.exe",'/link','d3d11.lib','d3dcompiler.lib') },
    # (the passes on the core alone, the same: no window or host linked)
    @{ Name = 'win_d3d_passes_test'; Out = "$BuildDir\bin\win_d3d_passes_test.exe"; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_d3d_passes_test.cpp',"/Fo:$BuildDir\obj\win_d3d_passes_test\","/Fe:$BuildDir\bin\win_d3d_passes_test.exe",'/link','d3d11.lib','d3dcompiler.lib') },
    @{
      Name = 'iv_d3d11_test'
      Exe = $pwshExe
      Out = "$BuildDir\bin\iv_d3d11_test.exe"
      CustomFingerprint = { Get-TargetFingerprint @{ Args = @('iv-d3d11-v1') + $ivD3d11C + $ivD3d11GpuC + $ivD3d11Cpp } }
      Args = @('-NoProfile', '-NonInteractive', '-EncodedCommand', $ivD3d11Encoded)
    },
    @{
      Name = 'iv_d3d11_e2e_test'
      Exe = $pwshExe
      Out = "$BuildDir\bin\iv_d3d11_e2e_test.exe"
      CustomFingerprint = { Get-TargetFingerprint @{ Args = @('iv-d3d11-e2e-v1') + $ivE2eC + $ivE2eGpuC + $ivE2eCpp } }
      Args = @('-NoProfile', '-NonInteractive', '-EncodedCommand', $ivE2eEncoded)
    }
  )
} else {
  # Small C tests built as two programs, not one each: each test still its own translation unit with its own main
  # (renamed by a wrapper file, the test's source untouched), one compiler process and one link per group, and the
  # program runs the test it is named (`small_tests_a.exe win_idle_test`), one process per test as before. Each process
  # that starts a compiler or a linker costs seconds of waiting on a slow runner's disk whatever it compiles.
  $smallGroups = [ordered]@{
    'small_tests_a' = @{ Tests = @('win_ime_test','win_pointer_route_test','win_keep_stage_test','win_idle_test','win_put_away_test','first_window_test','win_logs_test','win_stepdown_test','win_handover_test','win_occlusion_test','win_overlay_test','win_capture_owner_test'); Flags = @('/nologo','/O2','/W4','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native'); Libs = @('user32.lib','shell32.lib','ole32.lib','dwmapi.lib') }
    'small_tests_b' = @{ Tests = @('bands_test','raw_premul_test','mic_dsp_test','midi_buf_test','hotkey_and_single_instance_test','window_place_test','locale_parse_test','embed_flags_test','win_embed_key_test','win_altgr_test','win_cf_html_test','wake_slots_test','embed_prepare_test'); Flags = @('/nologo','/O2','/W4','/WX','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native'); Libs = @() }
  }
  $smallTargets = @()
  foreach ($g in $smallGroups.Keys) {
    $dir = "$BuildDir\merged\$g"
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
    $cargs = @($smallGroups[$g].Flags) + $srcs + @("/Fo:$BuildDir\obj\$g\", "/Fe:$BuildDir\bin\$g.exe")
    if ($smallGroups[$g].Libs.Count -gt 0) { $cargs += @('/link') + $smallGroups[$g].Libs }
    $smallTargets += @{ Name = $g; Out = "$BuildDir\bin\$g.exe"; Args = $cargs }
  }
  $liveLaunchDll = "$BuildDir\bin\invar_live_launch.dll"
  $liveLaunchCmd = "`$ErrorActionPreference = 'Stop'; Remove-Item -LiteralPath '$liveLaunchDll' -Force -ErrorAction SilentlyContinue; Add-Type -Path 'scripts\ci-win-live-launch.cs' -OutputAssembly '$liveLaunchDll' -OutputType Library"
  $liveLaunchEncoded = [Convert]::ToBase64String([System.Text.Encoding]::Unicode.GetBytes($liveLaunchCmd))
  # A remote producer's text on Windows: iv_host.c and iv_wire.c compiled as C11 at /W4 /WX, then linked with
  # win_text.cpp and its test, no win_render.cpp or Direct3D 11 (iv_win_text_remote_test.cpp).
  $remoteTextObj = "$BuildDir\obj\iv_win_text_remote_test"
  $remoteTextC = @('/nologo','/c','/O2','/std:c11','/W4','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\remote\iv_host.c','packages\host\wire\iv_wire.c',"/Fo:$remoteTextObj\")
  $remoteTextCpp = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','/Ipackages\host\compat','/Ipackages\host\remote','packages\host\tests\iv_win_text_remote_test.cpp','packages\host\native\win_text.cpp',"$remoteTextObj\iv_host.obj","$remoteTextObj\iv_wire.obj","/Fo:$remoteTextObj\","/Fe:$BuildDir\bin\iv_win_text_remote_test.exe",'/link','dwrite.lib','d2d1.lib','windowscodecs.lib','user32.lib','ole32.lib')
  # The remote host on Windows: remote_win.cpp with the same C11 core and wire, win_text.cpp and WIC, no window, no
  # win_render.cpp or Direct3D 11 (remote_win_test.cpp).
  $remoteWinObj = "$BuildDir\obj\remote_win_test"
  # (C4310: utf8_sanitize.h's (char)0xef bytes, left as they are: every native host includes that header)
  $remoteWinC = @('/nologo','/c','/O2','/std:c11','/W4','/WX','/wd4310','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/DINVAR_HOST_TEXT_ONLY','/Ipackages\host\native','/Ipackages\host\compat','/Ipackages\host\remote','/Ipackages\host\wire','/Ipackages\host_remote\native','packages\host\remote\iv_host.c','packages\host\wire\iv_wire.c','packages\host_remote\native\remote_common.c','packages\host_remote\native\remote_ops.c','packages\host\compat\pion_mb_compat.c',"/Fo:$remoteWinObj\")
  $remoteWinCpp = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/DIV_REMOTE_WIN_TEST_HOOKS','/Ipackages\host\native','/Ipackages\host\compat','/Ipackages\host\remote','/Ipackages\host_remote\native','packages\host_remote\tests\remote_win_test.cpp','packages\host_remote\native\remote_win.cpp','packages\host\native\win_text.cpp',"$remoteWinObj\iv_host.obj","$remoteWinObj\iv_wire.obj","$remoteWinObj\remote_common.obj","$remoteWinObj\remote_ops.obj","$remoteWinObj\pion_mb_compat.obj","/Fo:$remoteWinObj\","/Fe:$BuildDir\bin\remote_win_test.exe",'/link','dwrite.lib','d2d1.lib','windowscodecs.lib','ole32.lib','user32.lib')
  $remoteTextCmd = "`$ErrorActionPreference = 'Stop'; New-Item -ItemType Directory -Force -Path '$remoteTextObj' | Out-Null; & cl.exe $(& $quote $remoteTextC); if (`$LASTEXITCODE) { exit `$LASTEXITCODE }; & cl.exe $(& $quote $remoteTextCpp); exit `$LASTEXITCODE"
  $remoteTextEncoded = [Convert]::ToBase64String([System.Text.Encoding]::Unicode.GetBytes($remoteTextCmd))
  $remoteWinCmd = "`$ErrorActionPreference = 'Stop'; New-Item -ItemType Directory -Force -Path '$remoteWinObj' | Out-Null; & cl.exe $(& $quote $remoteWinC); if (`$LASTEXITCODE) { exit `$LASTEXITCODE }; & cl.exe $(& $quote $remoteWinCpp); if (`$LASTEXITCODE) { exit `$LASTEXITCODE }; `$imps = & dumpbin /nologo /imports '$BuildDir\bin\remote_win_test.exe'; if (`$LASTEXITCODE) { exit `$LASTEXITCODE }; `$dlls = (`$imps | Where-Object { `$_ -match '^\s+[A-Za-z0-9._-]+\.dll\s*$' } | ForEach-Object { `$_.Trim() }); Write-Host ('remote_win_test imports: ' + (`$dlls -join ', ')); foreach (`$bad in @('d3d11.dll','dxgi.dll','dcomp.dll')) { if (`$dlls -contains `$bad) { Write-Error `"remote_win_test.exe must not import `$bad`"; exit 1 } }; exit 0"
  $remoteWinEncoded = [Convert]::ToBase64String([System.Text.Encoding]::Unicode.GetBytes($remoteWinCmd))
  # Ordered longest-first (LPT from CI measurements) to minimize cold-build tail on bounded workers.
  $targets = @(
    @{
      Name = 'pe_entry_check'
      Exe = $pwshExe
      Out = $null
      StampName = 'pe_entry_check.stamp'
      CustomFingerprint = {
        "v1|$compilerId|script=$(Get-FileSha256 (Join-Path $root 'scripts\ci-win-pe-entry-check.ps1'))|host_pion_toml=$(Get-FileSha256 (Join-Path $root 'packages\host\pion.toml'))"
      }
      Args = @('-NoProfile', '-NonInteractive', '-File', "$root\scripts\ci-win-pe-entry-check.ps1", '-BuildDir', $BuildDir)
    },
    @{
      Name = 'invar_live_launch'
      Exe = $pwshExe
      Out = $liveLaunchDll
      CustomFingerprint = {
        $dotnetDesc = [System.Runtime.InteropServices.RuntimeInformation]::FrameworkDescription
        "v1|$EnvFp|$($PSVersionTable.PSVersion)|$dotnetDesc|live_launch=$(Get-FileSha256 (Join-Path $root 'scripts\ci-win-live-launch.cs'))"
      }
      Args = @('-NoProfile', '-NonInteractive', '-EncodedCommand', $liveLaunchEncoded)
    },
    @{
      Name = 'iv_win_text_remote_test'
      Exe = $pwshExe
      Out = "$BuildDir\bin\iv_win_text_remote_test.exe"
      CustomFingerprint = { Get-TargetFingerprint @{ Args = @('remote-text-v1') + $remoteTextC + $remoteTextCpp } }
      Args = @('-NoProfile', '-NonInteractive', '-EncodedCommand', $remoteTextEncoded)
    },
    @{
      Name = 'remote_win_test'
      Exe = $pwshExe
      Out = "$BuildDir\bin\remote_win_test.exe"
      CustomFingerprint = { Get-TargetFingerprint @{ Args = @('remote-win-v1') + $remoteWinC + $remoteWinCpp } }
      Args = @('-NoProfile', '-NonInteractive', '-EncodedCommand', $remoteWinEncoded)
    },
    # /Od: both targets include heavy WinRT/WebView2 headers and are dominated by compile CPU rather than test compute; win_a11y.cpp and win_views.cpp keep their -O2 build in win-embed-smoke (packages/host/pion.toml cc_flags).
    @{ Name = 'win_a11y_test'; Out = "$BuildDir\bin\win_a11y_test.exe"; Args = @('/nologo','/Od','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_a11y_test.cpp',"/Fo:$BuildDir\obj\win_a11y_test\","/Fe:$BuildDir\bin\win_a11y_test.exe",'/link','ole32.lib','oleaut32.lib','uiautomationcore.lib','runtimeobject.lib','user32.lib') },
    @{ Name = 'win_app_compile'; Exe = 'clang'; Out = $null; Args = @('--target=x86_64-pc-windows-msvc','-fsyntax-only','-O2','-Ipackages/host/compat','-Ipackages/host/native','packages/host/native/win_app.c') },
    @{ Name = 'win_views_cookie_test'; Out = "$BuildDir\bin\win_views_cookie_test.exe"; Args = @('/nologo','/Od','/EHsc','/W3','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\compat','/Ipackages\host\native','/Ipackages\host\native\webview2\1.0.4258.31\build\native\include','packages\host\tests\win_views_cookie_test.cpp',"/Fo:$BuildDir\obj\win_views_cookie_test\","/Fe:$BuildDir\bin\win_views_cookie_test.exe",'/link','/LIBPATH:packages\host\native\webview2\1.0.4258.31\build\native\x64','mfplat.lib','mfreadwrite.lib','mfuuid.lib','d3d11.lib','dxgi.lib','dcomp.lib','advapi32.lib','ole32.lib','oleaut32.lib','shell32.lib','shlwapi.lib','user32.lib','version.lib','windowscodecs.lib') },
    @{ Name = 'win_webview_test'; Out = "$BuildDir\bin\win_webview_test.exe"; Args = @('/nologo','/Od','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\compat','/Ipackages\host\native','/Ipackages\host\native\webview2\1.0.4258.31\build\native\include','packages\host\native\win_webview.cpp','packages\host\tests\win_webview_test.cpp',"/Fo:$BuildDir\obj\win_webview_test\","/Fe:$BuildDir\bin\win_webview_test.exe",'/link','/LIBPATH:packages\host\native\webview2\1.0.4258.31\build\native\x64','advapi32.lib','gdi32.lib','ole32.lib','oleaut32.lib','shlwapi.lib','user32.lib','version.lib','ws2_32.lib') },
    @{ Name = 'win_views_exit_dll'; Out = "$BuildDir\bin\win_views_exit_dll.dll"; Args = @('/nologo','/Od','/EHsc','/W3','/utf-8','/LD','/D_CRT_SECURE_NO_WARNINGS','/DMB_WIN_VIEWS_EXIT_DLL','/Ipackages\host\compat','/Ipackages\host\native','/Ipackages\host\native\webview2\1.0.4258.31\build\native\include','packages\host\tests\win_views_cookie_test.cpp',"/Fo:$BuildDir\obj\win_views_exit_dll\","/Fe:$BuildDir\bin\win_views_exit_dll.dll",'/link','/LIBPATH:packages\host\native\webview2\1.0.4258.31\build\native\x64','mfplat.lib','mfreadwrite.lib','mfuuid.lib','d3d11.lib','dxgi.lib','dcomp.lib','advapi32.lib','ole32.lib','oleaut32.lib','shell32.lib','shlwapi.lib','user32.lib','version.lib','windowscodecs.lib') },
    @{ Name = 'win_image_test'; Out = "$BuildDir\bin\win_image_test.exe"; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_image_test.cpp',"/Fo:$BuildDir\obj\win_image_test\","/Fe:$BuildDir\bin\win_image_test.exe",'/link','d3d11.lib','d2d1.lib','dwrite.lib','windowscodecs.lib','ole32.lib','urlmon.lib','shlwapi.lib','shcore.lib','runtimeobject.lib') },
    @{ Name = 'win_a11y_compile'; Out = $null; Args = @('/nologo','/Zs','/O2','/EHsc','/W3','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\compat','/Ipackages\host\native','packages\host\native\win_a11y.cpp') },
    @{ Name = 'win_text_test'; Out = "$BuildDir\bin\win_text_test.exe"; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','/Ipackages\host\compat','packages\host\tests\win_text_test.cpp',"/Fo:$BuildDir\obj\win_text_test\","/Fe:$BuildDir\bin\win_text_test.exe",'/link','dwrite.lib','d2d1.lib','windowscodecs.lib','user32.lib','ole32.lib') },
    @{ Name = 'win_player_test'; Out = "$BuildDir\bin\win_player_test.exe"; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_player_test.cpp',"/Fo:$BuildDir\obj\win_player_test\","/Fe:$BuildDir\bin\win_player_test.exe",'/link','mfplat.lib','mfreadwrite.lib','mfuuid.lib','d3d11.lib','dwmapi.lib','dxgi.lib','windowscodecs.lib','ole32.lib','oleaut32.lib','user32.lib') },
    @{ Name = 'win_stream_compile'; Out = $null; Args = @('/nologo','/Zs','/O2','/EHsc','/W3','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\compat','/Ipackages\host\native','packages\host\native\win_stream.cpp') },
    @{ Name = 'win_badge_sched_test'; Out = "$BuildDir\bin\win_badge_sched_test.exe"; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_badge_sched_test.cpp',"/Fo:$BuildDir\obj\win_badge_sched_test\","/Fe:$BuildDir\bin\win_badge_sched_test.exe") },
    @{ Name = 'win_stream_test'; Out = "$BuildDir\bin\win_stream_test.exe"; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','/Ipackages\host\compat','packages\host\tests\win_stream_test.cpp',"/Fo:$BuildDir\obj\win_stream_test\","/Fe:$BuildDir\bin\win_stream_test.exe",'/link','d3d11.lib','dxgi.lib','dcomp.lib','ole32.lib') },
    @{ Name = 'win_film_bridge_test'; Out = "$BuildDir\bin\win_film_bridge_test.exe"; Args = @('/nologo','/O2','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\compat','/Ipackages\film\native','packages\film\tests\win_film_bridge_test.c','packages\film\native\film_bridge.c','packages\host\native\film_none.c',"/Fo:$BuildDir\obj\win_film_bridge_test\","/Fe:$BuildDir\bin\win_film_bridge_test.exe") },
    @{ Name = 'win_updater_test'; Out = "$BuildDir\bin\win_updater_test.exe"; Args = @('/nologo','/O2','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_updater_test.c',"/Fo:$BuildDir\obj\win_updater_test\","/Fe:$BuildDir\bin\win_updater_test.exe",'/link','shell32.lib','ole32.lib','advapi32.lib','user32.lib','winhttp.lib','bcrypt.lib','version.lib','ws2_32.lib') },
    @{ Name = 'win_files_test'; Out = "$BuildDir\bin\win_files_test.exe"; Args = @('/nologo','/O2','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_files_test.c',"/Fo:$BuildDir\obj\win_files_test\","/Fe:$BuildDir\bin\win_files_test.exe",'/link','shell32.lib','ole32.lib','user32.lib') },
    @{ Name = 'win_tray_menu_test'; Out = "$BuildDir\bin\win_tray_menu_test.exe"; Args = @('/nologo','/O2','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_tray_menu_test.c',"/Fo:$BuildDir\obj\win_tray_menu_test\","/Fe:$BuildDir\bin\win_tray_menu_test.exe",'/link','user32.lib') },
    @{ Name = 'win_system_tip_test'; Out = "$BuildDir\bin\win_system_tip_test.exe"; Args = @('/nologo','/O2','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_system_tip_test.c',"/Fo:$BuildDir\obj\win_system_tip_test\","/Fe:$BuildDir\bin\win_system_tip_test.exe",'/link','user32.lib','comctl32.lib') },
    @{ Name = 'win_embed_host_compile'; Out = $null; Args = @('/nologo','/Zs','/O2','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','examples\embed_host\host_win.c') },
    @{ Name = 'win_shared_tex_test'; Out = "$BuildDir\bin\win_shared_tex_test.exe"; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_shared_tex_test.cpp',"/Fo:$BuildDir\obj\win_shared_tex_test\","/Fe:$BuildDir\bin\win_shared_tex_test.exe") },
    @{ Name = 'win_mic_test'; Out = "$BuildDir\bin\win_mic_test.exe"; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_mic_test.cpp',"/Fo:$BuildDir\obj\win_mic_test\","/Fe:$BuildDir\bin\win_mic_test.exe",'/link','ole32.lib') },
    @{ Name = 'win_film_bridge_compile'; Exe = 'clang'; Out = $null; Args = @('--target=x86_64-pc-windows-msvc','-fsyntax-only','-O2','-Wall','-Werror','-D_CRT_SECURE_NO_WARNINGS','-Ipackages/film/native','packages/film/native/film_bridge.c') },
    @{ Name = 'win_midi_test'; Out = "$BuildDir\bin\win_midi_test.exe"; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_midi_test.cpp',"/Fo:$BuildDir\obj\win_midi_test\","/Fe:$BuildDir\bin\win_midi_test.exe",'/link','winmm.lib','user32.lib') },
    @{ Name = 'win_embed_sched_test'; Out = "$BuildDir\bin\win_embed_sched_test.exe"; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_embed_sched_test.cpp',"/Fo:$BuildDir\obj\win_embed_sched_test\","/Fe:$BuildDir\bin\win_embed_sched_test.exe") },
    @{ Name = 'win_capture_support_test'; Out = "$BuildDir\bin\win_capture_support_test.exe"; Args = @('/nologo','/O2','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_capture_support_test.cpp',"/Fo:$BuildDir\obj\win_capture_support_test\","/Fe:$BuildDir\bin\win_capture_support_test.exe",'/link','runtimeobject.lib','ole32.lib') },
    @{ Name = 'win_role_size_test'; Out = "$BuildDir\bin\win_role_size_test.exe"; Args = @('/nologo','/O2','/W4','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_role_size_test.c',"/Fo:$BuildDir\obj\win_role_size_test\","/Fe:$BuildDir\bin\win_role_size_test.exe",'/link','user32.lib') },
    @{ Name = 'win_place_test'; Out = "$BuildDir\bin\win_place_test.exe"; Args = @('/nologo','/O2','/W4','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_place_test.c',"/Fo:$BuildDir\obj\win_place_test\","/Fe:$BuildDir\bin\win_place_test.exe",'/link','user32.lib') },
    # The remote host's platform-neutral core as plain C11 (C99 initializers and compound literals: /std:c11).
    @{ Name = 'remote_common_test'; Out = "$BuildDir\bin\remote_common_test.exe"; Args = @('/nologo','/O2','/std:c11','/W4','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','packages\host_remote\tests\remote_common_test.c','packages\host_remote\native\remote_common.c',"/Fo:$BuildDir\obj\remote_common_test\","/Fe:$BuildDir\bin\remote_common_test.exe") },
    @{ Name = 'remote_ops_test'; Out = "$BuildDir\bin\remote_ops_test.exe"; Args = @('/nologo','/O2','/std:c11','/W4','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/DIVO_TEST_FAULT_INJECT','/Ipackages\host\native','/Ipackages\host\remote','/Ipackages\host\wire','/Ipackages\host_remote\native','packages\host_remote\tests\remote_ops_test.c','packages\host_remote\native\remote_ops.c','packages\host\wire\iv_wire.c',"/Fo:$BuildDir\obj\remote_ops_test\","/Fe:$BuildDir\bin\remote_ops_test.exe") },
    @{ Name = 'iv_ax_test'; Out = "$BuildDir\bin\iv_ax_test.exe"; Args = @('/nologo','/O2','/std:c11','/W4','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host_remote\native','packages\host_remote\tests\iv_ax_test.c',"/Fo:$BuildDir\obj\iv_ax_test\","/Fe:$BuildDir\bin\iv_ax_test.exe") },
    @{ Name = 'win_quit_test'; Out = "$BuildDir\bin\win_quit_test.exe"; Args = @('/nologo','/O2','/W4','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/Ipackages\host\native','packages\host\tests\win_quit_test.c',"/Fo:$BuildDir\obj\win_quit_test\","/Fe:$BuildDir\bin\win_quit_test.exe") },
    @{ Name = 'win_round_panel_test'; Out = "$BuildDir\bin\win_round_panel_test.exe"; Args = @('/nologo','/Od','/EHsc','/W3','/WX','/utf-8','/D_CRT_SECURE_NO_WARNINGS','/DMB_WIN_PANEL_TEST','/Ipackages\host\compat','/Ipackages\host\native','packages\host\native\win_panel_backdrop.cpp','packages\host\tests\win_round_panel_test.cpp',"/Fo:$BuildDir\obj\win_round_panel_test\","/Fe:$BuildDir\bin\win_round_panel_test.exe",'/link','runtimeobject.lib','ole32.lib','advapi32.lib','d3d11.lib','dxgi.lib','dcomp.lib','dwmapi.lib','gdi32.lib','user32.lib') }
  )
  $targets = @($targets) + $smallTargets
}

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
$fpSw = [System.Diagnostics.Stopwatch]::StartNew()
$webviewRoot = [System.IO.Path]::GetFullPath((Join-Path $root 'packages\host\native\webview2'))
$clangVer = ((& clang --version 2>$null | Select-Object -First 1) -as [string])
if (-not $clangVer) { $clangVer = 'unknown' }
$compilerId = "$EnvFp|$($env:VCToolsVersion)|$($env:WindowsSDKVersion)|$($env:VSCMD_ARG_TGT_ARCH)|$clangVer"
foreach ($t in $targets) {
  $fp = if ($t.ContainsKey('CustomFingerprint')) { & $t.CustomFingerprint } else { Get-TargetFingerprint $t }
  $stampName = if ($t.ContainsKey('StampName')) { $t.StampName } else { "$($t.Name).sha256" }
  $stampPath = "$BuildDir\stamps\$stampName"
  $outReady = ($null -eq $t.Out) -or (Test-Path -LiteralPath $t.Out -PathType Leaf)
  if ($null -ne $fp -and $outReady -and (Test-Path -LiteralPath $stampPath -PathType Leaf)) {
    $prev = (Get-Content -Raw -LiteralPath $stampPath).Trim()
    if ($prev -eq $fp) {
      $skipped++
      continue
    }
  }
  $dirty.Add([PSCustomObject]@{ Target = $t; Fingerprint = $fp; StampPath = $stampPath })
}
Write-Host "$jobName incremental build: $($dirty.Count) to build, $skipped cached (total $($targets.Count))"
Write-Host "$jobName fingerprints: $([Math]::Round($fpSw.Elapsed.TotalSeconds, 1))s"

function Start-BuildItem($entry) {
  $t = $entry.Target
  New-Item -ItemType Directory -Force -Path "$BuildDir\obj\$($t.Name)" | Out-Null
  $outLog = "$BuildDir\logs\$($t.Name).out.log"
  $errLog = "$BuildDir\logs\$($t.Name).err.log"
  $exe = if ($t.ContainsKey('Exe')) { $t.Exe } else { 'cl.exe' }
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  $started = $stepSw.Elapsed.TotalSeconds
  $p = Start-Process -FilePath $exe -ArgumentList $t.Args -NoNewWindow -PassThru -RedirectStandardOutput $outLog -RedirectStandardError $errLog
  $null = $p.Handle # keep the handle so ExitCode and TotalProcessorTime stay readable after exit
  # Tests with time limits run beside the compilers: they get the processor first.
  if ($OverlapTests -and $Suite -eq 'host') { try { $p.PriorityClass = 'BelowNormal' } catch {} }
  return [PSCustomObject]@{ Kind = 'build'; Entry = $entry; Name = $t.Name; Proc = $p; Out = $outLog; Err = $errLog; Sw = $sw; Started = $started; Ended = 0.0 }
}
$running = [System.Collections.Generic.List[object]]::new()
$completed = [System.Collections.Generic.List[object]]::new()
$nextIdx = 0
# Build shaders-bake sequentially so two single-TU cl.exe processes do not thrash cold header reads on C:.
$maxProcs = if ($Suite -eq 'shaders-bake') { 1 } else { [Math]::Max(2, [Environment]::ProcessorCount) }
$estBuildSec = @{
  # shaders
  'win_vbuf_test' = 33.1
  'win_render_test' = 28.5
  'win_d3d_passes_test' = 19.1
  'win_gpu3d_test' = 19.1
  'iv_d3d11_e2e_test' = 17.5
  'iv_d3d11_test' = 14.2
  'win_d3d_core_test' = 4.0
  # host
  'remote_win_test' = 27.2
  'win_views_cookie_test' = 23.9
  'win_webview_test' = 14.0
  'iv_win_text_remote_test' = 21.0
  'win_image_test' = 17.7
  'win_app_compile' = 15.5
  'small_tests_b' = 13.2
  'small_tests_a' = 12.0
  'win_player_test' = 10.0
  'win_text_test' = 5.3
  'win_round_panel_test' = 7.5
  'win_a11y_test' = 7.2
  'win_views_exit_dll' = 26.0
  'win_a11y_compile' = 3.9
  'invar_live_launch' = 3.0
  'win_stream_test' = 2.9
  'win_updater_test' = 2.7
  'win_files_test' = 1.4
}
$suiteRun = $null
$pendingBuilds = [System.Collections.Generic.List[object]]::new()
$pendingTests = [System.Collections.Generic.List[object]]::new()
$readyTargets = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
$failedTargets = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
$skippedTests = [System.Collections.Generic.List[object]]::new()
$failedTests = [System.Collections.Generic.List[object]]::new()
$buildWeights = @{}
$testFailed = $false
$testsRan = $false
if ($OverlapTests) {
  . "$root\scripts\ci-win-run.ps1" -Suite $Suite -BuildDir $BuildDir -LoadOnly
  $suiteRun = Initialize-InvarWinSuiteRun $Suite $root $BuildDir
  $targetNames = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
  foreach ($t in $targets) { [void]$targetNames.Add($t.Name) }
  $dirtyNames = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
  foreach ($d in $dirty) { [void]$dirtyNames.Add($d.Target.Name) }
  $maxChildEst = @{}
  foreach ($spec in $suiteRun.Specs) {
    if (-not $spec.ContainsKey('Deps') -or $spec.Deps.Count -eq 0) {
      throw "${jobName}: test spec '$($spec.Name)' has no Deps metadata"
    }
    $est = if ($spec.ContainsKey('EstSec')) { [double]$spec.EstSec } else { 0.5 }
    foreach ($dep in $spec.Deps) {
      if (-not $targetNames.Contains($dep)) {
        throw "${jobName}: test spec '$($spec.Name)' depends on unknown build target '$dep'"
      }
      if (-not $maxChildEst.ContainsKey($dep) -or $est -gt $maxChildEst[$dep]) {
        $maxChildEst[$dep] = $est
      }
    }
  }
  foreach ($t in $targets) {
    if (-not $dirtyNames.Contains($t.Name)) { [void]$readyTargets.Add($t.Name) }
  }
  foreach ($d in $dirty) {
    $name = $d.Target.Name
    $base = if ($estBuildSec.ContainsKey($name)) { [double]$estBuildSec[$name] } else { 2.0 }
    $child = if ($maxChildEst.ContainsKey($name)) { [double]$maxChildEst[$name] } else { 0.0 }
    $buildWeights[$name] = $base + $child
    $pendingBuilds.Add($d)
  }
  foreach ($spec in $suiteRun.Specs) { $pendingTests.Add($spec) }
  Write-Host "${jobName}: overlapping $($pendingBuilds.Count) build(s) and $($pendingTests.Count) test(s) ($($readyTargets.Count) target(s) cached, maxProcs=$maxProcs)"
}
# --- Runner load while the builds run, and the tests started here ---------------------------------------------
# Every 3 s: the processor queue length, and the processes whose CPU time grew most since the previous sample.
# Started before the builds, stopped after the last of them (what each process writes asked for no more once the
# builds are over: asking takes a second of processor time); printed at the end of this step.
$loadSampler = $null
$loadFlag = Join-Path $env:RUNNER_TEMP "$jobName-sampling"
if ($dirty.Count -gt 0 -or $OverlapTests) {
  Set-Content -Path $loadFlag -Value 'builds'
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
    $volCounters = @()
    if (Test-Path 'C:\') {
      $volCounters += @(
        '\LogicalDisk(C:)\Disk Read Bytes/sec',
        '\LogicalDisk(C:)\Disk Write Bytes/sec',
        '\LogicalDisk(C:)\Disk Transfers/sec'
      )
    }
    if (Test-Path 'D:\') {
      $volCounters += @(
        '\LogicalDisk(D:)\Disk Read Bytes/sec',
        '\LogicalDisk(D:)\Disk Write Bytes/sec',
        '\LogicalDisk(D:)\Disk Transfers/sec',
        '\LogicalDisk(D:)\Avg. Disk Bytes/Transfer',
        '\LogicalDisk(D:)\Disk Writes/sec'
      )
    }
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
          '\PhysicalDisk(_Total)\Avg. Disk Queue Length')).CounterSamples
        foreach ($x in $c) {
          if ($x.Path -like '*\processor queue length') { $q = [int]$x.CookedValue }
          elseif ($x.Path -like '*\% processor time') { $cpuPct = '{0:N0}%' -f $x.CookedValue }
          elseif ($x.Path -like '*\% idle time') { $diskBusy = '{0:N0}%' -f (100 - [Math]::Min(100, $x.CookedValue)) }
          elseif ($x.Path -like '*\avg. disk queue length') { $diskQ = '{0:N1}' -f $x.CookedValue }
        }
      } catch {}
      if ($volCounters.Count -gt 0) {
        try {
          $vc = (Get-Counter -ErrorAction SilentlyContinue -Counter $volCounters).CounterSamples
          foreach ($x in $vc) {
            if ($x.Path -like '*logicaldisk(*)\disk read bytes/sec') { $vol += ' {0}r={1:N1}MB/s' -f ($x.InstanceName.ToUpper()), ($x.CookedValue / 1MB) }
            elseif ($x.Path -like '*logicaldisk(*)\disk write bytes/sec') { $vol += ' {0}w={1:N1}MB/s' -f ($x.InstanceName.ToUpper()), ($x.CookedValue / 1MB) }
            elseif ($x.Path -like '*logicaldisk(*)\disk transfers/sec') { $vol += ' {0}xfer/s={1:N0}' -f ($x.InstanceName.ToUpper()), $x.CookedValue }
            elseif ($x.Path -like '*logicaldisk(*)\avg. disk bytes/transfer') { $vol += ' {0}B/xfer={1:N0}' -f ($x.InstanceName.ToUpper()), $x.CookedValue }
            elseif ($x.Path -like '*logicaldisk(*)\disk writes/sec') { $vol += ' {0}writes/s={1:N0}' -f ($x.InstanceName.ToUpper()), $x.CookedValue }
          }
        } catch {}
      }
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
      $phase = try { [System.IO.File]::ReadAllText($flag).Trim() } catch { '' }
      if ($phase -eq 'builds') { try {
        $io = (Get-CimInstance Win32_PerfFormattedData_PerfProc_Process -OperationTimeoutSec 2 -Property Name,IOWriteOperationsPersec,IODataBytesPersec -ErrorAction Stop |
          Where-Object { $_.Name -ne '_Total' -and $_.Name -ne 'Idle' -and ($_.IOWriteOperationsPersec -gt 0 -or $_.IODataBytesPersec -gt 0) } |
          Sort-Object IOWriteOperationsPersec -Descending | Select-Object -First 5 |
          ForEach-Object { '{0} w{1:N0}/s {2:N1}MB/s' -f $_.Name, $_.IOWriteOperationsPersec, ($_.IODataBytesPersec / 1MB) }) -join ', '
      } catch {} }
      '  +{0,5:N1}s  queue={1} cpu={2} disk busy={3} disk queue={4}{6}  cpu grew: {5}{7}' -f $sw.Elapsed.TotalSeconds,
        $q, $cpuPct, $diskBusy, $diskQ, $top, $vol, $(if ($io) { "  io: $io" } else { '' })
    }
  }
  } catch {
    Write-Host "runner load sampling not started: $($_.Exception.Message)"
    $loadSampler = $null
  }
}
$buildsOver = $false
$buildFailed = $false
if ($OverlapTests) {
  $testsRan = $true
  while ($pendingBuilds.Count -gt 0 -or $pendingTests.Count -gt 0 -or $running.Count -gt 0) {
    # Fail closed: drop any pending test whose dependency build has already failed.
    for ($ti = $pendingTests.Count - 1; $ti -ge 0; $ti--) {
      $spec = $pendingTests[$ti]
      $badDeps = @($spec.Deps | Where-Object { $failedTargets.Contains($_) })
      if ($badDeps.Count -gt 0) {
        Write-Host "${jobName}: SKIP $($spec.Name) (dependency build failed: $($badDeps -join ', '))"
        $skippedTests.Add([PSCustomObject]@{ Name = $spec.Name; Deps = $badDeps })
        $pendingTests.RemoveAt($ti)
      }
    }
    $desktopBusy = @($running | Where-Object { $_.Kind -eq 'test' -and $_.Desktop }).Count -gt 0
    $webViewRunning = @($running | Where-Object { $_.Kind -eq 'test' -and $_.WebView }).Count
    # The Desktop tests run one at a time, so each of them weighs what is left of them all.
    $desktopEst = 0.0
    foreach ($spec in $pendingTests) {
      if ($spec.ContainsKey('Desktop') -and $spec.Desktop) { $desktopEst += [double]$spec.EstSec }
    }
    while ($true) {
      # While builds are running or queued, cap WebView2 concurrency at 2 (without
      # counting WebView2 against $maxProcs) so compilers keep full slots on both
      # 2-core and 4-core runners while avoiding the 7-browser spike. Once all builds
      # complete (including 0-build runs), open the cap to 3..4 (4 on 4-core, 3 on 2-core).
      $buildsRunning = @($running | Where-Object { $_.Kind -eq 'build' }).Count
      $buildsActive = $pendingBuilds.Count + $buildsRunning
      $webViewCap = if ($buildsActive -gt 0) { 2 } else { [Math]::Max(3, [Math]::Min(4, $maxProcs)) }
      $full = (Get-PlacesTaken $running) -ge $maxProcs
      $bestKind = $null
      $bestIdx = -1
      $bestWeight = -1.0
      for ($bi = 0; -not $full -and $bi -lt $pendingBuilds.Count; $bi++) {
        $w = [double]$buildWeights[$pendingBuilds[$bi].Target.Name]
        if ($w -gt $bestWeight) {
          $bestKind = 'build'
          $bestIdx = $bi
          $bestWeight = $w
        }
      }
      for ($ti = 0; $ti -lt $pendingTests.Count; $ti++) {
        $spec = $pendingTests[$ti]
        if ($full -and (Test-TakesPlace $spec)) { continue }
        $desk = $spec.ContainsKey('Desktop') -and $spec.Desktop
        if ($desk -and $desktopBusy) { continue }
        $wv = $spec.ContainsKey('WebView') -and $spec.WebView
        if ($wv -and $webViewRunning -ge $webViewCap) { continue }
        if (-not (Test-AfterOpen $spec $pendingTests $running $jobName)) { continue }
        $depsReady = $true
        foreach ($dep in $spec.Deps) {
          if (-not $readyTargets.Contains($dep)) { $depsReady = $false; break }
        }
        if (-not $depsReady) { continue }
        $w = if ($desk) { $desktopEst } elseif ($spec.ContainsKey('EstSec')) { [double]$spec.EstSec } else { 0.5 }
        if ($w -gt $bestWeight) {
          $bestKind = 'test'
          $bestIdx = $ti
          $bestWeight = $w
        }
      }
      if ($null -eq $bestKind) { break }
      if ($bestKind -eq 'build') {
        $entry = $pendingBuilds[$bestIdx]
        $pendingBuilds.RemoveAt($bestIdx)
        $running.Add((Start-BuildItem $entry))
      } else {
        $spec = $pendingTests[$bestIdx]
        $pendingTests.RemoveAt($bestIdx)
        $r = Start-TestProc $spec $jobName $root $BuildDir $stepSw
        $running.Add($r)
        if ($r.Desktop) { $desktopBusy = $true }
        if ($r.WebView) { $webViewRunning++ }
      }
    }
    if ($running.Count -eq 0 -and ($pendingBuilds.Count -gt 0 -or $pendingTests.Count -gt 0)) {
      $stuck = @($pendingTests | ForEach-Object { "$($_.Name)[$(($_.Deps -join ','))]" })
      throw "${jobName}: scheduler stalled with $($pendingBuilds.Count) build(s) and $($pendingTests.Count) test(s) pending: $($stuck -join ' ')"
    }
    foreach ($r in $running) {
      if ($r.Kind -eq 'test' -and $r.Live -and $r.Tail) { Read-LiveLines $r $stepSw }
    }
    $exited = $false
    for ($i = $running.Count - 1; $i -ge 0; $i--) {
      $r = $running[$i]
      if ($r.Proc.HasExited) {
        $r.Sw.Stop()
        $r.Ended = $stepSw.Elapsed.TotalSeconds
        if ($r.Kind -eq 'build') {
          $completed.Add($r)
          if ($r.Proc.ExitCode -eq 0) {
            [void]$readyTargets.Add($r.Name)
          } else {
            [void]$failedTargets.Add($r.Name)
            $buildFailed = $true
          }
        } else {
          $res = Write-TestResult $r
          $failedHere = $false
          if ($r.Proc.ExitCode -ne 0) { $failedHere = $true }
          if (-not (Test-InvarWinSpecPostCheck $r $Suite $jobName $suiteRun.Pass2CacheDir)) {
            $res.Note = 'post-check failed'
            $failedHere = $true
          }
          if ($failedHere) {
            $failedTests.Add($res)
            $testFailed = $true
          }
        }
        $running.RemoveAt($i)
        $exited = $true
      }
    }
    if ($null -ne $loadSampler -and -not $buildsOver) {
      $buildsRunning = @($running | Where-Object { $_.Kind -eq 'build' }).Count
      if ($pendingBuilds.Count -eq 0 -and $buildsRunning -eq 0) {
        try { [System.IO.File]::WriteAllText($loadFlag, 'tests') } catch {}
        $buildsOver = $true
      }
    }
    if (-not $exited -and $running.Count -gt 0) {
      Start-Sleep -Milliseconds 25
    }
  }
} else {
  while ($nextIdx -lt $dirty.Count -or $running.Count -gt 0) {
    while ($nextIdx -lt $dirty.Count -and $running.Count -lt $maxProcs) {
      $running.Add((Start-BuildItem $dirty[$nextIdx]))
      $nextIdx++
    }
    $exited = $false
    for ($i = $running.Count - 1; $i -ge 0; $i--) {
      $r = $running[$i]
      if ($r.Proc.HasExited) {
        $r.Sw.Stop()
        $r.Ended = $stepSw.Elapsed.TotalSeconds
        $completed.Add($r)
        $running.RemoveAt($i)
        $exited = $true
      }
    }
    if (-not $exited -and $running.Count -gt 0) {
      Start-Sleep -Milliseconds 25
    }
  }
}

if ($null -ne $loadSampler) {
  Remove-Item -Path $loadFlag -ErrorAction SilentlyContinue
  $cores = 'n/a'
  try {
    $cpus = @(Get-CimInstance Win32_Processor -ErrorAction Stop)
    $cores = '{0} physical, {1} logical' -f ($cpus | Measure-Object NumberOfCores -Sum).Sum, ($cpus | Measure-Object NumberOfLogicalProcessors -Sum).Sum
  } catch {}
  Write-Host "=== runner load (every 3 s; the clock starts with the builds; cores: $cores) ==="
  try {
    $samplerDone = Wait-Job -Job $loadSampler -Timeout 5
    Receive-Job -Job $loadSampler | ForEach-Object { Write-Host $_ }
    if ($null -eq $samplerDone) {
      Write-Host 'runner load sampling timed out after 5 s; stopping sampler job'
      Stop-Job -Job $loadSampler -ErrorAction SilentlyContinue
    }
    Remove-Job -Job $loadSampler -Force -ErrorAction SilentlyContinue
  } catch {
    Write-Host "runner load sampling failed: $($_.Exception.Message)"
    Remove-Job -Job $loadSampler -Force -ErrorAction SilentlyContinue
  }
}

foreach ($item in $completed) {
  $rc = $item.Proc.ExitCode
  $cpu = $(try { "$([int]$item.Proc.TotalProcessorTime.TotalMilliseconds)ms" } catch { 'n/a' })
  # cpu is the compiler process's own (cl.exe compiles in-process; clang's -cc1 child is not counted).
  Write-Host ("=== build {0} (exit {1}, {2}ms, cpu {3}, +{4:N1}s..+{5:N1}s) ===" -f $item.Name, $rc, $item.Sw.ElapsedMilliseconds, $cpu, $item.Started, $item.Ended)
  if (Test-Path $item.Out) { Get-Content $item.Out }
  if (Test-Path $item.Err) { Get-Content $item.Err }
  if ($rc -ne 0) {
    $buildFailed = $true
  } elseif ($null -ne $item.Entry.Fingerprint) {
    Set-Content -NoNewline -Encoding ascii -Path $item.Entry.StampPath -Value $item.Entry.Fingerprint
  }
}
$built = if ($buildFailed) { 'false' } else { 'true' }
$testsRanOut = if ($testsRan) { 'true' } else { 'false' }
"built=$built" | Out-File -FilePath $env:GITHUB_OUTPUT -Encoding utf8 -Append
"tests_ran=$testsRanOut" | Out-File -FilePath $env:GITHUB_OUTPUT -Encoding utf8 -Append
if ($testsRan) {
  if ($skippedTests.Count -gt 0) {
    $skipSummary = ($skippedTests | ForEach-Object { "$($_.Name)[$(($_.Deps -join ','))]" }) -join ', '
    Write-Host "${jobName}: skipped $($skippedTests.Count) test(s) due to failed dependency builds: $skipSummary"
  }
  Write-Host "${jobName}: $($completed.Count) built ($skipped cached), $($suiteRun.Specs.Count) tests ($($skippedTests.Count) skipped), step ends at +$([Math]::Round($stepSw.Elapsed.TotalSeconds, 1))s"
  Write-FailedTestsSummary $jobName $failedTests
} else {
  Write-Host "${jobName}: $($completed.Count) built ($skipped cached), step ends at +$([Math]::Round($stepSw.Elapsed.TotalSeconds, 1))s"
}
if ($buildFailed -or $testFailed -or $skippedTests.Count -gt 0) {
  exit 1
}
