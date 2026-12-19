#!/usr/bin/env python3
"""Check CorePilot's hardware discovery against hwloc's saved machines.

    scripts/check_machines.py HWLOC_LINUX_DIR [--corepilot build/corepilot] [-v] [--only NAME]

The hwloc project keeps copies of /sys and /proc from real machines in its repository
(tests/hwloc/linux: a NAME.tar.bz2 per machine) together with what its own tool, lstopo,
finds on each (NAME.console or NAME.xml), one NAME.test per check. This script unpacks
the machine of every test, has `corepilot info --json` read it through COREPILOT_SYSROOT,
and compares the counts of hardware threads, cores, packages, NUMA nodes and caches, and
the split into performance and efficiency cores where lstopo reports two kinds of core.

Some tests give lstopo options or environment variables. What they mean here:

  --disallowed          show the machine as if the saved process were not confined by its
                        cpuset: the record of the cpuset is removed before CorePilot looks
  --merge, --filter all:structure
                        lstopo drops every object that adds no structure, so only the
                        counts of hardware threads and NUMA nodes still mean anything
  --no-caches, --no-icaches, --whole-io, HWLOC_PCI_LOCALITY, HWLOC_SHOW_ERRORS
                        change what is printed about caches or I/O devices, not the CPUs

The download is treated as data: archives are unpacked into a scratch folder, nothing in
them is run. Get them with scripts/fetch_hwloc_machines.sh.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tarfile
import tempfile

# Places where CorePilot is meant to differ from lstopo, by test and by what differs.
BULLDOZER = ("AMD Bulldozer: the kernel calls the two halves of a module thread siblings (they share the "
             "floating-point unit and the L2); CorePilot keeps that, lstopo counts each half as a core")
INTENDED = {
    "64amd64-4s2n4ca2co": {"cores": BULLDOZER},
    "nvidiagpunumanodes": {
        "numa": "six of the nodes are the memory of GPUs, which lstopo leaves out unless asked (it is asked in "
                "nvidiagpunumanodes-kept); CorePilot reports them as nodes with memory and no CPUs",
    },
    "16amd64-8n2c-cpusets": {
        "packages": "one socket holds memory the process may use and no CPU it may use; lstopo lists it, "
                    "CorePilot counts only sockets a job can run on",
    },
    "40intel64-4n10c+pci-conflicts": {
        "packages": "the saved files were edited so that the fourth socket and the third L3 contradict the "
                    "rest, to check that lstopo drops what it cannot place; CorePilot does not look for such "
                    "contradictions and reports the four of each that the files name",
        "L3": "see packages",
    },
    "fakeheterocpunuma": {
        "numa": "a made-up machine whose NUMA nodes overlap, which lstopo accepts only under a debugging "
                "variable; CorePilot treats nodes that overlap as one",
    },
}

IGNORED_OPTIONS = {"-", "-v", "--no-caches", "--no-icaches", "--whole-io"}
IGNORED_VARIABLES = {"HWLOC_PCI_LOCALITY", "HWLOC_SHOW_ERRORS", "HWLOC_KEEP_NVIDIA_GPU_NUMA_NODES",
                     "HWLOC_DEBUG_ALLOW_OVERLAPPING_NODE_CPUSETS", "HWLOC_CPUKINDS"}


def read_test(path):
    """A .test file: 'key: value' lines."""
    fields = {"options": "", "env": []}
    for line in open(path, encoding="utf-8", errors="replace"):
        line = line.strip()
        if not line or line.startswith("#") or ":" not in line:
            continue
        key, value = (part.strip() for part in line.split(":", 1))
        if key == "env":
            fields["env"].append(value)
        else:
            fields[key] = value
    return fields


def bits(cpuset):
    """hwloc's cpuset syntax, '0x000000aa,0xaaaaaaaa', as a set of CPU numbers."""
    value = 0
    for group in cpuset.split(","):
        value = (value << 32) | int(group, 16)
    return {i for i in range(value.bit_length()) if value >> i & 1}


def from_console(path):
    """Counts from `lstopo -v`: the summary lines (' depth 3: 16 Core (type #2)') and the
    kind noted on each core ('Core L#0 (P#0 cpukind=1)')."""
    counts, kinds = {}, {}
    for line in open(path, encoding="utf-8", errors="replace"):
        m = re.match(r"\s*(?:Special )?depth -?\d+:\s+(\d+)\s+(\S+)", line)
        if m:
            counts[m.group(2)] = counts.get(m.group(2), 0) + int(m.group(1))
        m = re.match(r"\s*Core L#\d+ \(.*cpukind=(\d+)", line)
        if m:
            kinds[int(m.group(1))] = kinds.get(int(m.group(1)), 0) + 1
    # Kinds are numbered from the least to the most powerful.
    return counts, [kinds[k] for k in sorted(kinds)] or None


def from_xml(path):
    """Counts from lstopo's XML: objects by type, and the cores in each <cpukind>."""
    text = open(path, encoding="utf-8", errors="replace").read()
    counts = {}
    for kind, attributes in re.findall(r'<object type="([A-Za-z0-9]+)"([^>]*)>', text):
        # Under a cpuset lstopo keeps sockets and caches that hold allowed memory and no
        # allowed CPU, with an empty CPU set. CorePilot counts what a job can run on.
        cpus = re.search(r' cpuset="([^"]*)"', attributes)
        if kind != "NUMANode" and cpus and cpus.group(1) == "0x0":
            continue
        counts[kind] = counts.get(kind, 0) + 1
    cores = [bits(c) for c in re.findall(r'<object type="Core"[^>]*? cpuset="([0-9a-fx,]+)"', text)]
    kinds = []
    for attributes in re.findall(r"<cpukind ([^>]*)>", text):
        cpuset = re.search(r'cpuset="([0-9a-fx,]+)"', attributes)
        rank = re.search(r'efficiency="(-?\d+)"', attributes)
        kinds.append((int(rank.group(1)) if rank else len(kinds), bits(cpuset.group(1))))
    kinds.sort(key=lambda k: k[0])
    return counts, [sum(1 for core in cores if core & cpus) for _, cpus in kinds]


def unpack(archive, into):
    """Extracts regular files, directories and links that stay inside `into`."""
    with tarfile.open(archive, "r:bz2") as tar:
        tar.extractall(into, filter="data")
    tops = [d for d in os.listdir(into) if os.path.isdir(os.path.join(into, d, "sys"))]
    return os.path.join(into, tops[0]) if tops else None


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("directory")
    parser.add_argument("--corepilot", default="build/corepilot")
    parser.add_argument("-v", "--verbose", action="store_true", help="also print `corepilot info` for each machine")
    parser.add_argument("--only", help="check just this test")
    args = parser.parse_args()

    def expected(counts):
        caches = {}
        for name, level in (("L1dCache", 1), ("L1Cache", 1), ("L2Cache", 2), ("L3Cache", 3)):
            if name in counts:
                caches[level] = caches.get(level, 0) + counts[name]
        return {
            "threads": counts.get("PU"), "cores": counts.get("Core"), "packages": counts.get("Package"),
            "numa": counts.get("NUMANode"), "L1d": caches.get(1), "L2": caches.get(2), "L3": caches.get(3),
        }

    def found(info):
        caches = {}
        for c in info["caches"]:
            if c["type"] != "Instruction":
                caches[c["level"]] = caches.get(c["level"], 0) + c["count"]
        # Under a cpuset lstopo shows the nodes memory may come from.
        numa = info.get("allowed_memory_nodes", info["numa_nodes"] + info["memory_only_nodes"])
        return {
            "threads": info["logical"], "cores": info["physical"], "packages": info["packages"],
            "numa": numa, "L1d": caches.get(1), "L2": caches.get(2), "L3": caches.get(3),
        }

    tests = sorted(f[:-5] for f in os.listdir(args.directory) if f.endswith(".test"))
    agree = differ = 0
    machines = set()
    for name in tests:
        if args.only and name != args.only:
            continue
        test = read_test(os.path.join(args.directory, name + ".test"))
        options = test["options"].split()
        notes = []
        structure_only = "--merge" in options or "all:structure" in options
        if structure_only:
            notes.append("merged output: threads and NUMA nodes only")
        unknown = [o for o in options if o not in IGNORED_OPTIONS | {"--merge", "--filter", "all:structure", "--disallowed"}]
        unknown += [v.split("=")[0] for v in test["env"]
                    if not v.startswith("export ") and v.split("=")[0] not in IGNORED_VARIABLES]
        if unknown:
            notes.append("not understood, ignored: " + " ".join(unknown))

        target = os.path.join(args.directory, test["target"])
        counts, kinds = from_xml(target) if target.endswith(".xml") else from_console(target)
        want = expected(counts)
        if structure_only:
            want = {k: v for k, v in want.items() if k in ("threads", "numa")}

        with tempfile.TemporaryDirectory() as scratch:
            root = unpack(os.path.join(args.directory, test["source"]), scratch)
            if not root:
                print(f"FAIL   {name}: no sys/ in {test['source']}")
                differ += 1
                continue
            if "--disallowed" in options:
                record = os.path.join(root, "proc", "self", "cpuset")
                if os.path.exists(record):
                    os.remove(record)
                notes.append("cpuset lifted, as lstopo was asked to")
            env = {**os.environ, "COREPILOT_SYSROOT": root}
            run = subprocess.run([args.corepilot, "info", "--json"], capture_output=True, text=True, env=env)
            text = subprocess.run([args.corepilot, "info"], capture_output=True, text=True, env=env).stdout if args.verbose else ""
        if run.returncode != 0:
            print(f"FAIL   {name}: {run.stderr.strip()}")
            differ += 1
            continue
        machines.add(test["source"])
        info = json.loads(run.stdout)
        got = found(info)
        # A level lstopo does not list (merged away or absent) cannot be compared.
        wrong = {k: (got[k], want[k]) for k in want if want[k] is not None and got[k] != want[k]}

        # Kinds of core, where lstopo knows them: two kinds means a hybrid CPU.
        if kinds is not None and not structure_only and "HWLOC_CPUKINDS" not in " ".join(test["env"]):
            mine = [info["efficiency_cores"], info["performance_cores"]] if info["hybrid"] else []
            theirs = kinds if len(kinds) == 2 else []
            if len(kinds) <= 2 and mine != theirs:
                wrong["kinds"] = (mine or "one kind", theirs or "one kind")

        intended = {k: wrong.pop(k) for k in list(wrong) if k in INTENDED.get(name, {})}
        hybrid = f"{info['performance_cores']}P+{info['efficiency_cores']}E, " if info["hybrid"] else ""
        confined = f", within cpuset {info['cpuset']}" if "cpuset" in info else ""
        shape = (f"{got['threads']} threads, {got['cores']} cores, {got['packages']} packages, "
                 f"{got['numa']} NUMA nodes, {hybrid}{info['cache_domains']} cache domains{confined}")
        if wrong:
            differ += 1
            detail = ", ".join(f"{k}: corepilot {g}, lstopo {w}" for k, (g, w) in wrong.items())
            print(f"DIFF   {name}: {detail}")
        else:
            agree += 1
            print(f"ok     {name}: {shape}")
        for note in notes:
            print(f"         ({note})")
        for k, (g, w) in intended.items():
            print(f"         {k}: corepilot {g}, lstopo {w}, as intended. {INTENDED[name][k]}")
        if args.verbose:
            print("".join("         " + line + "\n" for line in text.splitlines()), end="")
    print(f"\n{agree} tests agree with lstopo, {differ} differ ({len(machines)} machines)")
    return 0 if differ == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
