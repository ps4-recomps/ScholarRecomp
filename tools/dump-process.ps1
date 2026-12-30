<#
.SYNOPSIS
  Writes a full memory dump of a running process of the same user (dbghelp MiniDumpWriteDump).
.DESCRIPTION
  For hung runs: tools\drive.ps1 calls it before killing a loader that outlived its --timeout. Read the
  dump with MSYS2's lldb: lldb -c <file> -o "thread backtrace all". (rundll32 comsvcs.dll MiniDump
  writes files only administrators can read.) Dumps hold game memory: they stay in build\, never in git.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][int]$ProcessId,
    [Parameter(Mandatory)][string]$Out
)

Add-Type @"
using System;
using System.IO;
using System.Runtime.InteropServices;
public static class DcpDumpProcess {
  [DllImport("dbghelp.dll", SetLastError = true)]
  static extern bool MiniDumpWriteDump(IntPtr process, uint processId, IntPtr file, uint type,
                                       IntPtr exception, IntPtr userStream, IntPtr callback);
  [DllImport("kernel32.dll", SetLastError = true)]
  static extern IntPtr OpenProcess(uint access, bool inherit, uint id);
  [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
  public static string Write(uint id, string path) {
    IntPtr process = OpenProcess(0x0410 | 0x0040, false, id); // query + read memory + duplicate handles
    if (process == IntPtr.Zero) return "OpenProcess failed: " + Marshal.GetLastWin32Error();
    try {
      using (var f = new FileStream(path, FileMode.Create, FileAccess.ReadWrite, FileShare.None)) {
        // MiniDumpWithFullMemory | MiniDumpWithHandleData | MiniDumpWithThreadInfo
        bool ok = MiniDumpWriteDump(process, id, f.SafeFileHandle.DangerousGetHandle(), 0x2 | 0x4 | 0x1000,
                                    IntPtr.Zero, IntPtr.Zero, IntPtr.Zero);
        return ok ? "ok" : "MiniDumpWriteDump failed: " + Marshal.GetLastWin32Error();
      }
    } finally { CloseHandle(process); }
  }
}
"@
[DcpDumpProcess]::Write([uint32]$ProcessId, [IO.Path]::GetFullPath($Out))
