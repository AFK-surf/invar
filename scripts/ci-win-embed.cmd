@echo off
set "PATH=C:\Program Files\LLVM\bin;%PATH%"
llvm-readobj --coff-exports build_win_embed\embed_guest.dll | findstr /C:"guest_embed_init"
if errorlevel 1 exit /b 1
llvm-readobj --coff-exports build_win_embed\embed_guest.dll | findstr /C:"guest_embed_has_label"
if errorlevel 1 exit /b 1
dumpbin /headers build_win_embed\embed_guest.dll | findstr /I "entry point subsystem characteristics"
set "INVAR_ALLOW_OPAQUE_CLEAR=1"
rem the glass drawn as it is on this WARP runner (a software adapter would draw it solid: host/DESKTOP.md)
set "INVAR_GLASS=liquid"
build_win_embed\host_win.exe build_win_embed\embed_guest.dll %~1 > build_win_embed\smoke.out 2> build_win_embed\smoke.err
set "RC=%ERRORLEVEL%"
type build_win_embed\smoke.out
type build_win_embed\smoke.err
if not "%RC%"=="0" (
  echo host_win.exe failed with RC=%RC%
  rem 1 is a check of its own that failed, and it has said which: all of it run again under cdb says no more, and
  rem takes past the time allowed. Any other code is a crash: run again for its stack. Not `exit /b`: in this nested
  rem block, under `cmd /c`, that answers 0.
  if "%RC%"=="1" exit 1
  for %%D in ("C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\cdb.exe") do if exist %%D (
    %%D -g -c "r; .exr -1; kp; q" build_win_embed\host_win.exe build_win_embed\embed_guest.dll %~1
  )
  exit /b %RC%
)
findstr /C:"\"ok\":true" build_win_embed\smoke.out >nul || exit /b 1
findstr /C:"\"cycles50\":true" build_win_embed\smoke.out >nul || exit /b 1
findstr /C:"\"noWmQuit\":true" build_win_embed\smoke.out >nul || exit /b 1
findstr /C:"thermal_throttled=1" build_win_embed\smoke.err >nul && (echo glass drawn solid though INVAR_GLASS=liquid & exit /b 1)
exit /b 0
