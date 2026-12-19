# Writes down the processor as Windows sees it: cores, core types, caches and which CPUs
# share them. Run it in PowerShell on the Windows side of a WSL2 machine and save the output:
#
#   powershell -File tools\windows_topology.ps1 > my-machine.txt
#
# tools/sysroot_from_windows.py turns that into something `corepilot info` can read.
# It only reads; it changes nothing.

$code = @'
using System; using System.Runtime.InteropServices; using System.Text;
public static class CoreTopo {
  [DllImport("kernel32.dll", SetLastError=true)]
  static extern bool GetLogicalProcessorInformationEx(int relationship, IntPtr buffer, ref uint length);
  public static string Dump() {
    uint len = 0;
    GetLogicalProcessorInformationEx(0xffff, IntPtr.Zero, ref len);
    IntPtr buf = Marshal.AllocHGlobal((int)len);
    var sb = new StringBuilder();
    try {
      if (!GetLogicalProcessorInformationEx(0xffff, buf, ref len)) return "error " + Marshal.GetLastWin32Error();
      long off = 0;
      while (off < len) {
        // Each record: what it describes, its size, then fields at fixed places (winnt.h,
        // SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX). Masks cover the first 64 CPUs.
        IntPtr p = new IntPtr(buf.ToInt64() + off);
        int rel = Marshal.ReadInt32(p, 0);
        int size = Marshal.ReadInt32(p, 4);
        if (rel == 0 || rel == 3) {
          byte flags = Marshal.ReadByte(p, 8); byte eff = Marshal.ReadByte(p, 9);
          long mask = Marshal.ReadInt64(p, 32);
          sb.AppendLine((rel == 0 ? "core" : "package") + " smt=" + (flags & 1) + " efficiency=" + eff + " mask=0x" + mask.ToString("x"));
        } else if (rel == 2) {
          byte level = Marshal.ReadByte(p, 8); byte ways = Marshal.ReadByte(p, 9);
          short line = Marshal.ReadInt16(p, 10); int csize = Marshal.ReadInt32(p, 12); int type = Marshal.ReadInt32(p, 16);
          long mask = Marshal.ReadInt64(p, 40);
          sb.AppendLine("cache level=" + level + " type=" + type + " size=" + csize + " line=" + line + " ways=" + ways + " mask=0x" + mask.ToString("x"));
        } else if (rel == 1) {
          int node = Marshal.ReadInt32(p, 8); long mask = Marshal.ReadInt64(p, 32);
          sb.AppendLine("numa node=" + node + " mask=0x" + mask.ToString("x"));
        }
        off += size;
      }
    } finally { Marshal.FreeHGlobal(buf); }
    return sb.ToString();
  }
}
'@
Add-Type -TypeDefinition $code
$cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
$mem = (Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory
"model " + $cpu.Name.Trim()
"cores " + $cpu.NumberOfCores + " logical " + $cpu.NumberOfLogicalProcessors
"memory " + $mem
[CoreTopo]::Dump()
