#!/usr/bin/env python3
"""Turn a Windows description of a CPU into the /sys and /proc files Linux would show.

    tools/sysroot_from_windows.py DESCRIPTION OUTPUT_DIR
    COREPILOT_SYSROOT=OUTPUT_DIR corepilot info

WSL2 hides the real processor: Linux there sees identical virtual CPUs, whatever the
laptop has. Windows does see it. tools/windows_topology.ps1 writes down what Windows
reports (cores, core types, caches and which CPUs share them); this script lays that out
the way the Linux kernel does, so CorePilot can show what it would plan on the hardware
itself. The file layout is this script's; the numbers are the machine's.
"""
import os
import sys


def cpus_of(mask):
    return [bit for bit in range(mask.bit_length()) if mask >> bit & 1]


def cpu_list(cpus):
    """Kernel list format: 0-3,8."""
    parts, cpus = [], sorted(cpus)
    start = prev = cpus[0]
    for c in cpus[1:] + [None]:
        if c is not None and c == prev + 1:
            prev = c
            continue
        parts.append(str(start) if start == prev else f"{start}-{prev}")
        start = prev = c
    return ",".join(parts)


def main():
    description, out = sys.argv[1], sys.argv[2]
    model, memory = "unknown", 0
    cores, packages, caches, nodes = [], [], [], []
    for line in open(description, encoding="ascii"):
        words = line.split()
        if not words:
            continue
        fields = dict(w.split("=", 1) for w in words[1:] if "=" in w)
        if words[0] == "model":
            model = line.split(None, 1)[1].strip()
        elif words[0] == "memory":
            memory = int(words[1])
        elif words[0] == "core":
            cores.append((cpus_of(int(fields["mask"], 16)), int(fields["efficiency"])))
        elif words[0] == "package":
            packages.append(cpus_of(int(fields["mask"], 16)))
        elif words[0] == "cache":
            caches.append((int(fields["level"]), int(fields["type"]), int(fields["size"]),
                           cpus_of(int(fields["mask"], 16))))
        elif words[0] == "numa":
            nodes.append((int(fields["node"]), cpus_of(int(fields["mask"], 16))))

    def write(rel, text):
        path = os.path.join(out, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="ascii") as f:
            f.write(text + "\n")

    all_cpus = sorted(c for cpus, _ in cores for c in cpus)
    write("sys/devices/system/cpu/online", cpu_list(all_cpus))
    for core_id, (cpus, _) in enumerate(cores):
        for cpu in cpus:
            base = f"sys/devices/system/cpu/cpu{cpu}"
            package = next((i for i, p in enumerate(packages) if cpu in p), 0)
            write(f"{base}/topology/physical_package_id", str(package))
            write(f"{base}/topology/core_id", str(core_id))
            write(f"{base}/topology/core_cpus_list", cpu_list(cpus))
            write(f"{base}/topology/thread_siblings_list", cpu_list(cpus))
            mine = sorted((c for c in caches if cpu in c[3]), key=lambda c: (c[0], c[1] != 2))
            for index, (level, kind, size, shared) in enumerate(mine):
                cache = f"{base}/cache/index{index}"
                write(f"{cache}/level", str(level))
                write(f"{cache}/type", {0: "Unified", 1: "Instruction", 2: "Data"}.get(kind, "Unified"))
                write(f"{cache}/size", f"{size // 1024}K")
                write(f"{cache}/shared_cpu_list", cpu_list(shared))

    # Windows ranks core types by "efficiency class"; the highest class is the fastest.
    # Linux shows the two types of an Intel hybrid CPU as two counter units listing their CPUs.
    classes = sorted({cls for _, cls in cores})
    if len(classes) > 1:
        fast = [c for cpus, cls in cores if cls == classes[-1] for c in cpus]
        slow = [c for cpus, cls in cores if cls != classes[-1] for c in cpus]
        write("sys/bus/event_source/devices/cpu_core/cpus", cpu_list(fast))
        write("sys/bus/event_source/devices/cpu_atom/cpus", cpu_list(slow))

    kb = memory // 1024
    for node, cpus in nodes:
        write(f"sys/devices/system/node/node{node}/cpulist", cpu_list(cpus))
        write(f"sys/devices/system/node/node{node}/meminfo",
              f"Node {node} MemTotal:       {kb // max(len(nodes), 1)} kB")
    write("proc/cpuinfo", f"processor\t: 0\nmodel name\t: {model}\nflags\t\t: fpu sse2 avx2")
    write("proc/meminfo", f"MemTotal:       {kb} kB\nMemAvailable:   {kb} kB")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main()
