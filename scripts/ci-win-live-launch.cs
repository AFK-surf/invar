// Precompiled by scripts/ci-win-build.ps1 into invar_live_launch.dll and loaded by scripts/ci-win-run.ps1.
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
