#pragma once
// Hardware discovery: reads CPU topology, caches and memory from sysfs and procfs.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace corepilot {

enum class CoreKind { Unknown, Performance, Efficiency };
const char* to_string(CoreKind kind);

struct CacheInstance {
  int level = 0;
  std::string type;  // Data, Instruction or Unified
  uint64_t size_bytes = 0;
  std::vector<int> shared_cpus;
};

struct LogicalCpu {
  int id = 0;
  int package_id = -1;
  int core_id = -1;
  std::vector<int> siblings;  // hardware threads on the same physical core, this one included
  CoreKind kind = CoreKind::Unknown;
  uint64_t max_freq_khz = 0;
  long capacity = 0;
  bool allowed = true;  // inside this process's affinity mask
};

struct PhysicalCore {
  int package_id = -1;
  CoreKind kind = CoreKind::Unknown;
  std::vector<int> cpus;  // usable hardware threads of this core
  int node = 0;           // NUMA node
  int llc = 0;            // its cache domain: the cores it shares its largest shared cache with
                          // (or its NUMA node or package, when it shares no cache at all)
  int l2 = 0;             // which L2 cache it uses; efficiency cores often share one per module

  bool fast() const { return kind != CoreKind::Efficiency; }
};

struct NumaNode {
  int id = 0;
  std::vector<int> cpus;
  uint64_t mem_total_bytes = 0;
};

// Where to read from. Tests point these at a fake tree.
struct TopologyRoots {
  std::string sys = "/sys";
  std::string proc = "/proc";
  bool use_process_affinity = true;
  // Set for a saved machine: the directory its sys/ and proc/ came from, which stands for
  // "/" when a path named inside it (a cgroup mount point) has to be followed.
  std::string root;
};

struct Topology {
  std::string model_name = "unknown";
  bool virtualized = false;  // a hypervisor is present, so topology may be synthetic
  bool smt_active = false;
  bool hybrid = false;       // performance and efficiency cores were told apart
  std::string kind_source;   // how core kinds were detected
  std::vector<LogicalCpu> cpus;     // every online logical CPU
  std::vector<PhysicalCore> cores;  // physical cores with at least one usable CPU
  std::vector<CacheInstance> caches;
  std::vector<NumaNode> nodes;      // nodes that have CPUs; one covering everything when the kernel names none
  int memory_only_nodes = 0;        // nodes with memory and no CPUs, which cannot hold a job
  std::string numa_note;            // set when the kernel's node description had to be ignored
  // Saved machines only: the cpuset their process was confined to, and the NUMA nodes it
  // could take memory from. The usable CPUs above already leave out what it did not allow.
  std::string cpuset;
  std::vector<int> cpuset_mems;
  std::string domain_basis;         // "NUMA node" or "package" when no cache is shared between cores and
                                    // they are grouped by that instead; empty when grouped by cache
  uint64_t mem_total_bytes = 0;
  uint64_t mem_available_bytes = 0;

  // Limits set on this process's control group (cgroup v2), e.g. by a container runtime.
  double cpu_quota = 0;             // CPUs' worth of time allowed by cpu.max; 0 means no limit
  uint64_t mem_limit_bytes = 0;     // the lowest memory.max or memory.high; 0 means no limit
  // What the tightest such limit leaves once the group's own anonymous memory (which could
  // only go to swap) is taken off; nothing if there is no limit.
  std::optional<uint64_t> cgroup_mem_free_bytes;
  std::string cgroup_path;          // this process's cgroup, empty if unknown

  int logical_count() const;   // usable logical CPUs
  int physical_count() const;  // usable physical cores
  int count(CoreKind kind) const;
  std::vector<int> usable_cpus() const;
  uint64_t llc_bytes() const;  // size of the largest last-level cache
  int llc_domains() const;     // groups of cores that share a last-level cache (see PhysicalCore::llc)

  // How many threads can really run at once: the usable CPUs, capped by the cgroup quota.
  int cpu_budget() const;
  // Memory the jobs can have without anything going to swap: what the kernel calls
  // available (free, plus what it can drop), or less if a cgroup limit leaves less.
  uint64_t memory_headroom_bytes() const;

  // Stable id for this machine shape, used to key stored profiles.
  std::string signature() const;
};

// The real /sys and /proc, or a saved copy of another machine's when COREPILOT_SYSROOT names
// a directory holding sys/ and proc/ (for seeing what would be planned there).
TopologyRoots roots_from_environment();

Topology discover_topology(const TopologyRoots& roots = {});
std::string describe(const Topology& topo);

}  // namespace corepilot
