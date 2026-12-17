# The Windows GUI EXE and cdylib DLL entry-point contracts (no mainCRTStartup forced onto a DLL), run by
# win-shaders.yml beside the unit tests (it needs only the MSVC developer environment and LLVM on PATH).
param([string]$BuildDir = 'build_win_host')

$ErrorActionPreference = 'Stop'
$toml = (Get-Content packages/host/pion.toml | Where-Object { $_ -notmatch '^\s*#' }) -join "`n"
if ($toml -match '-mwindows' -or $toml -match 'mainCRTStartup') {
  throw "packages/host/pion.toml must not force -mwindows / mainCRTStartup onto Windows cdylibs"
}
$tmp = Join-Path (Get-Location).Path "$BuildDir\pe_entry_check"
New-Item -ItemType Directory -Force -Path $tmp | Out-Null
@"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
extern int main(int argc, char **argv);
int mb_win_no_main_stub(int argc, char **argv) { (void)argc; (void)argv; return 0; }
#pragma comment(linker, "/ALTERNATENAME:main=mb_win_no_main_stub")
int WINAPI WinMain(HINSTANCE i, HINSTANCE p, LPSTR c, int s) { (void)i;(void)p;(void)c;(void)s; return main(__argc, __argv); }
__declspec(dllexport) int probe_ping(void) { return 42; }
"@ | Set-Content -Encoding utf8 "$tmp\entry_host.c"
@"
int main(int argc, char **argv) { (void)argc; (void)argv; return 0; }
"@ | Set-Content -Encoding utf8 "$tmp\app_main.c"
@"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
typedef int (*ping_fn)(void);
int main(int argc, char **argv) {
  HMODULE m = LoadLibraryA(argv[1]);
  if (!m) { fprintf(stderr, "LoadLibrary failed: %lu\n", (unsigned long)GetLastError()); return 1; }
  ping_fn fn = (ping_fn)GetProcAddress(m, "probe_ping");
  if (!fn || fn() != 42) return 2;
  FreeLibrary(m);
  return 0;
}
"@ | Set-Content -Encoding utf8 "$tmp\dll_loader.c"
clang --target=x86_64-pc-windows-msvc -O0 -c "$tmp\entry_host.c" -o "$tmp\entry_host.obj"
if ($LASTEXITCODE -ne 0) { throw "entry_host.c compile failed" }
clang --target=x86_64-pc-windows-msvc -fuse-ld=lld -O0 '-Wl,/SUBSYSTEM:WINDOWS' "$tmp\entry_host.obj" "$tmp\app_main.c" -o "$tmp\standalone_gui.exe"
if ($LASTEXITCODE -ne 0) { throw "standalone_gui.exe link failed" }
clang --target=x86_64-pc-windows-msvc -fuse-ld=lld -O0 -shared '-Wl,/SUBSYSTEM:WINDOWS' "$tmp\entry_host.obj" -o "$tmp\embedded_guest.dll"
if ($LASTEXITCODE -ne 0) { throw "embedded_guest.dll link failed" }
clang --target=x86_64-pc-windows-msvc -fuse-ld=lld -O0 "$tmp\dll_loader.c" -o "$tmp\dll_loader.exe"
if ($LASTEXITCODE -ne 0) { throw "dll_loader.exe link failed" }
$exeHdr = (llvm-readobj --file-headers "$tmp\standalone_gui.exe") -join "`n"
$dllHdr = (llvm-readobj --file-headers "$tmp\embedded_guest.dll") -join "`n"
if ($exeHdr -notmatch 'IMAGE_SUBSYSTEM_WINDOWS_GUI') { throw "standalone_gui.exe is not WINDOWS_GUI" }
if ($dllHdr -notmatch 'IMAGE_FILE_DLL') { throw "embedded_guest.dll is not IMAGE_FILE_DLL" }
& "$tmp\standalone_gui.exe"
if ($LASTEXITCODE -ne 0) { throw "standalone_gui.exe exited $LASTEXITCODE" }
& "$tmp\dll_loader.exe" "$tmp\embedded_guest.dll"
if ($LASTEXITCODE -ne 0) { throw "dll_loader failed with $LASTEXITCODE" }
Write-Host "WIN_PE_ENTRY_CHECK_OK (standalone GUI EXE + LoadLibrary DLL verified)"
