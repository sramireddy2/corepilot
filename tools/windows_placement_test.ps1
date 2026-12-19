# Runs a queue of identical jobs on this machine's real cores, natively on Windows, with a
# given placement, and reports how long the queue took.
#
# Inside WSL2 CorePilot cannot do this itself: the virtual CPUs there are not tied to
# physical cores. Windows can confine threads to real cores, so this takes the placement
# CorePilot plans for the real processor (see tools/windows_topology.ps1 and
# COREPILOT_SYSROOT) and carries it out, to measure whether it is any faster than leaving
# the jobs to the scheduler.
#
#   -Plan FILE      output of `corepilot detect --shape WxT -- job`: one slot per
#                   "job slot N: CPUs LIST" line
#   -Slots LIST     or the slots directly: CPU lists separated by ';', e.g. "0-3;4-7".
#                   A slot written "any" is not confined.
#   -Threads T      threads per job
#   -Jobs N         jobs in the queue (default 8); each slot takes the next job when free
#   -Units U        work per thread (default 60, about a second on a fast core)
#   -Kind cpu|mem   cpu: arithmetic that fits in the L1 cache. mem: random reads over 48 MB
#                   per thread, far larger than any cache
#
# A job's threads each do the same fixed amount of work, like a statically scheduled
# parallel loop, so a job is as slow as its slowest thread.
param(
  [string]$Plan = "",
  [string]$Slots = "",
  [int]$Threads = 1,
  [int]$Jobs = 8,
  [int]$Units = 60,
  [ValidateSet("cpu", "mem")][string]$Kind = "cpu",
  [string]$Label = ""
)
$ErrorActionPreference = "Stop"

if (-not ("CorePilotPlacementTest" -as [type])) {
  Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Threading;

public static class CorePilotPlacementTest {
  [DllImport("kernel32.dll")] static extern IntPtr GetCurrentThread();
  [DllImport("kernel32.dll")] static extern UIntPtr SetThreadAffinityMask(IntPtr thread, UIntPtr mask);

  static double Cpu(int units) {
    double acc = 0;
    ulong x = 88172645463325252UL;
    for (int u = 0; u < units; u++) {
      for (int i = 0; i < 1500000; i++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        acc += Math.Sqrt((double)(x & 0xFFFFF) + 1.0);
      }
    }
    return acc;
  }

  static double Mem(int units) {
    long[] data = new long[6 * 1024 * 1024];  // 48 MB
    for (int i = 0; i < data.Length; i++) data[i] = i;
    ulong x = 88172645463325252UL;
    long acc = 0;
    for (int u = 0; u < units; u++) {
      for (int i = 0; i < 400000; i++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        acc += data[(int)(x % (ulong)data.Length)];
      }
    }
    return acc;
  }

  // masks[s] is the CPU set of slot s; 0 means not confined.
  public static string Run(ulong[] masks, int threads, int jobs, int units, bool mem) {
    int next = 0;
    int slots = masks.Length;
    double[] busy = new double[slots];
    int[] done = new int[slots];
    Stopwatch clock = Stopwatch.StartNew();
    Thread[] runners = new Thread[slots];
    for (int s = 0; s < slots; s++) {
      int slot = s;
      runners[s] = new Thread(() => {
        while (true) {
          int job = Interlocked.Increment(ref next) - 1;
          if (job >= jobs) break;
          double start = clock.Elapsed.TotalSeconds;
          Thread[] workers = new Thread[threads];
          for (int t = 0; t < threads; t++) {
            workers[t] = new Thread(() => {
              Thread.BeginThreadAffinity();
              if (masks[slot] != 0) SetThreadAffinityMask(GetCurrentThread(), (UIntPtr)masks[slot]);
              if (mem) Mem(units); else Cpu(units);
            }, 1 << 20);
            workers[t].Start();
          }
          foreach (Thread w in workers) w.Join();
          busy[slot] += clock.Elapsed.TotalSeconds - start;
          done[slot]++;
        }
      });
      runners[s].Start();
    }
    foreach (Thread r in runners) r.Join();
    double total = clock.Elapsed.TotalSeconds;
    List<string> per = new List<string>();
    for (int s = 0; s < slots; s++) {
      per.Add(done[s] == 0 ? "-" : String.Format("{0} at {1:0.00}s", done[s], busy[s] / done[s]));
    }
    return String.Format("{0:0.00}|{1:0.000}|{2}", total, jobs / total, String.Join(", ", per.ToArray()));
  }
}
'@
}

function ConvertTo-Mask([string]$list) {
  if ($list.Trim() -eq "any") { return [uint64]0 }
  [uint64]$mask = 0
  foreach ($part in $list.Split(",")) {
    $ends = $part.Trim().Split("-")
    $lo = [int]$ends[0]; $hi = [int]$ends[$ends.Length - 1]
    for ($c = $lo; $c -le $hi; $c++) { $mask = $mask -bor ([uint64]1 -shl $c) }
  }
  return $mask
}

$lists = @()
if ($Plan) {
  foreach ($line in Get-Content $Plan) {
    if ($line -match "job slot \d+: CPUs (\S+)") { $lists += $Matches[1] }
  }
  if ($lists.Count -eq 0) { throw "no 'job slot N: CPUs ...' lines in $Plan" }
} elseif ($Slots) {
  $lists = $Slots.Split(";")
} else {
  throw "give -Plan FILE or -Slots LIST"
}

[uint64[]]$masks = $lists | ForEach-Object { ConvertTo-Mask $_ }
$result = [CorePilotPlacementTest]::Run($masks, $Threads, $Jobs, $Units, $Kind -eq "mem").Split("|")
$name = if ($Label) { $Label } else { $lists -join ";" }
"{0,-34} {1,2} jobs x {2} threads ({3}): {4,6}s  {5} jobs/s   per slot: {6}" -f $name, $Jobs, $Threads, $Kind, $result[0], $result[1], $result[2]
