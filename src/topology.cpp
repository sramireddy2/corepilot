#include "topology.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <tuple>

#include <sched.h>

#include "util.hpp"

namespace fs = std::filesystem;

namespace corepilot {

namespace {

std::optional<long> read_long(const std::string& path) {
  const auto text = read_text(path);
  if (!text) return std::nullopt;
  const auto v = parse_int(*text);
  if (!v) return std::nullopt;
  return static_cast<long>(*v);
}

std::set<int> read_cpu_set(const std::string& path) {
  std::set<int> out;
  const auto text = read_text(path);
  if (!text || text->empty()) return out;
  try {
    for (int c : parse_cpu_list(*text)) out.insert(c);
  } catch (const Error&) {
  }
  return out;
}

// A set of CPUs that sysfs publishes twice: as a bit mask ("thread_siblings") and, on
// newer kernels, as a list too ("thread_siblings_list"). The mask is read
// first, as hwloc does: every kernel has it, and where an old kernel's two files disagree
// it is the mask that matches the hardware. Only CPUs in `online` are returned.
std::vector<int> read_cpus(const std::string& mask_path, const std::string& list_path, const std::set<int>& online) {
  std::vector<int> cpus;
  try {
    if (const auto mask = read_text(mask_path); mask && !mask->empty()) cpus = parse_cpu_mask(*mask);
  } catch (const Error&) {
  }
  if (cpus.empty()) {
    try {
      if (const auto list = read_text(list_path); list && !list->empty()) cpus = parse_cpu_list(*list);
    } catch (const Error&) {
    }
  }
  std::erase_if(cpus, [&](int c) { return !online.count(c); });
  return cpus;
}

std::vector<int> online_cpus(const std::string& cpu_root) {
  std::vector<int> online;
  if (const auto text = read_text(cpu_root + "/online"); text && !text->empty()) {
    online = parse_cpu_list(*text);
  }
  if (!online.empty()) return online;
  // No "online" file (old kernels): list the cpuN directories. A CPU that has
  // been taken offline keeps its directory, with an "online" file reading 0.
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(cpu_root, ec)) {
    const std::string name = entry.path().filename().string();
    if (name.size() <= 3 || !name.starts_with("cpu")) continue;
    const auto id = parse_int(name.substr(3));
    if (!id || *id < 0) continue;
    if (read_long(entry.path().string() + "/online").value_or(1) == 0) continue;
    online.push_back(static_cast<int>(*id));
  }
  std::sort(online.begin(), online.end());
  return online;
}

// The cpuset recorded in a saved machine: the CPUs and memory nodes its process was
// allowed. (On the live machine the kernel answers this through sched_getaffinity.)
struct SavedCpuset {
  std::string name;
  std::optional<std::vector<int>> cpus, mems;
};

SavedCpuset read_saved_cpuset(const TopologyRoots& roots) {
  SavedCpuset out;
  const auto name = read_text(roots.proc + "/self/cpuset");
  if (!name || name->empty() || name->front() != '/') return out;
  out.name = *name;
  const std::string group = *name == "/" ? "" : *name;
  // The cpuset's files sit under whichever mount carries cpusets: the old cpuset
  // filesystem, a cgroup v1 hierarchy with the cpuset controller, or cgroup v2.
  std::ifstream mounts(roots.proc + "/mounts");
  for (std::string line; std::getline(mounts, line);) {
    std::istringstream fields(line);
    std::string device, where, type, options;
    fields >> device >> where >> type >> options;
    const std::string opts = "," + options + ",";
    const bool v1 = type == "cgroup" && opts.find(",cpuset,") != std::string::npos;
    std::string prefix;
    const char* suffix = "";
    if (type == "cgroup2") {
      prefix = "cpuset.";
      suffix = ".effective";
    } else if (v1 && opts.find(",noprefix,") == std::string::npos) {
      prefix = "cpuset.";
    } else if (type != "cpuset" && !v1) {
      continue;
    }
    const auto read = [&](const char* what) -> std::optional<std::vector<int>> {
      const auto text = read_text(roots.root + where + group + "/" + prefix + what + suffix);
      if (!text || text->empty()) return std::nullopt;
      try {
        return parse_cpu_list(*text);
      } catch (const Error&) {
        return std::nullopt;
      }
    };
    if (!out.cpus) out.cpus = read("cpus");
    if (!out.mems) out.mems = read("mems");
  }
  return out;
}

void read_proc(const TopologyRoots& roots, Topology& t) {
  std::ifstream cpuinfo(roots.proc + "/cpuinfo");
  bool have_model = false;
  for (std::string line; std::getline(cpuinfo, line);) {
    const auto colon = line.find(':');
    if (colon == std::string::npos) continue;
    const std::string key = trim(line.substr(0, colon));
    if (key == "model name" && !have_model) {
      t.model_name = trim(line.substr(colon + 1));
      have_model = true;
    } else if (key == "flags" && !t.virtualized) {
      const std::string flags = " " + line.substr(colon + 1) + " ";
      t.virtualized = flags.find(" hypervisor ") != std::string::npos;
    }
  }

  std::ifstream meminfo(roots.proc + "/meminfo");
  for (std::string line; std::getline(meminfo, line);) {
    const auto colon = line.find(':');
    if (colon == std::string::npos) continue;
    const std::string key = line.substr(0, colon);
    if (key != "MemTotal" && key != "MemAvailable") continue;
    std::string value = trim(line.substr(colon + 1));
    if (value.ends_with(" kB")) value.resize(value.size() - 3);
    const auto kb = parse_int(value);
    if (!kb) continue;
    const uint64_t bytes = static_cast<uint64_t>(*kb) * 1024;
    (key == "MemTotal" ? t.mem_total_bytes : t.mem_available_bytes) = bytes;
  }
}

// Decides which CPUs are performance or efficiency cores, from the best source available.
void classify_cores(const TopologyRoots& roots, Topology& t) {
  // 1. Intel hybrid exposes one PMU per core type, each listing its CPUs.
  //    The documented location is under /sys/bus/event_source/devices; the entries there
  //    are links to /sys/devices/<pmu>, which is tried as well.
  auto p_set = read_cpu_set(roots.sys + "/bus/event_source/devices/cpu_core/cpus");
  auto e_set = read_cpu_set(roots.sys + "/bus/event_source/devices/cpu_atom/cpus");
  if (p_set.empty() || e_set.empty()) {
    p_set = read_cpu_set(roots.sys + "/devices/cpu_core/cpus");
    e_set = read_cpu_set(roots.sys + "/devices/cpu_atom/cpus");
  }
  if (!p_set.empty() && !e_set.empty()) {
    for (auto& c : t.cpus) {
      if (p_set.count(c.id)) c.kind = CoreKind::Performance;
      else if (e_set.count(c.id)) c.kind = CoreKind::Efficiency;
    }
    t.hybrid = true;
    t.kind_source = "per-type PMUs (cpu_core / cpu_atom)";
    return;
  }

  // 2. cpu_capacity (mostly arm64 big.LITTLE): cores well below the largest value are the
  //    little ones. Cores of one type do not all report the same number (the ten big
  //    cores of an NVIDIA GB10 read 997 to 1024, the ten little ones 718 to 731), so a
  //    gap of a few percent is not a different kind of core.
  long cap_max = 0;
  bool have_cap = !t.cpus.empty();
  for (const auto& c : t.cpus) {
    if (c.capacity <= 0) have_cap = false;
    cap_max = std::max(cap_max, c.capacity);
  }
  const auto is_little = [&](const LogicalCpu& c) {
    return static_cast<double>(c.capacity) < 0.9 * static_cast<double>(cap_max);
  };
  if (have_cap && std::any_of(t.cpus.begin(), t.cpus.end(), is_little)) {
    for (auto& c : t.cpus) c.kind = is_little(c) ? CoreKind::Efficiency : CoreKind::Performance;
    t.hybrid = true;
    t.kind_source = "cpu_capacity";
    return;
  }

  // 3. Maximum frequency. Efficiency cores top out well below performance cores; a gap of
  //    a few percent is only turbo "favoured core" variation and is ignored.
  uint64_t freq_max = 0;
  bool have_freq = !t.cpus.empty();
  for (const auto& c : t.cpus) {
    if (c.max_freq_khz == 0) have_freq = false;
    freq_max = std::max(freq_max, c.max_freq_khz);
  }
  if (!have_freq) return;
  const auto is_slow = [&](const LogicalCpu& c) {
    return static_cast<double>(c.max_freq_khz) < 0.9 * static_cast<double>(freq_max);
  };
  if (std::none_of(t.cpus.begin(), t.cpus.end(), is_slow)) return;
  for (auto& c : t.cpus) c.kind = is_slow(c) ? CoreKind::Efficiency : CoreKind::Performance;
  t.hybrid = true;
  t.kind_source = "cpufreq maximum frequency";
}

void read_numa(const TopologyRoots& roots, Topology& t) {
  const std::string root = roots.sys + "/devices/system/node";
  std::set<int> online;
  for (const auto& c : t.cpus) online.insert(c.id);
  std::set<int> real_nodes;  // nodes that have CPUs or memory
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(root, ec)) {
    const std::string name = entry.path().filename().string();
    if (name.size() <= 4 || !name.starts_with("node")) continue;
    const auto id = parse_int(name.substr(4));
    if (!id || *id < 0) continue;
    NumaNode node;
    node.id = static_cast<int>(*id);
    node.cpus = read_cpus(entry.path().string() + "/cpumap", entry.path().string() + "/cpulist", online);
    // Lines look like "Node 0 MemTotal:       32658180 kB".
    std::ifstream meminfo(entry.path().string() + "/meminfo");
    for (std::string line; std::getline(meminfo, line);) {
      const auto key = line.find("MemTotal:");
      if (key == std::string::npos) continue;
      std::string value = trim(line.substr(key + 9));
      if (value.ends_with(" kB")) value.resize(value.size() - 3);
      if (const auto kb = parse_int(value)) node.mem_total_bytes = static_cast<uint64_t>(*kb) * 1024;
    }
    // A node with memory and no CPUs (persistent memory, CXL, a GPU's memory) cannot hold
    // a job; it is only counted.
    if (!node.cpus.empty() || node.mem_total_bytes > 0) real_nodes.insert(node.id);
    if (!node.cpus.empty()) t.nodes.push_back(std::move(node));
    else if (node.mem_total_bytes > 0) ++t.memory_only_nodes;
  }
  // The memory nodes a saved cpuset allows: kept only if that leaves some node out.
  std::erase_if(t.cpuset_mems, [&](int id) { return !real_nodes.count(id); });
  if (t.cpuset_mems.size() == real_nodes.size()) t.cpuset_mems.clear();
  std::sort(t.nodes.begin(), t.nodes.end(), [](const NumaNode& a, const NumaNode& b) { return a.id < b.id; });

  // Some firmware describes nodes that overlap. A CPU is in exactly one node, so such a
  // description says nothing usable and the machine is treated as a single node.
  std::set<int> seen;
  bool overlap = false;
  for (const auto& node : t.nodes) {
    for (int c : node.cpus) overlap |= !seen.insert(c).second;
  }
  if (overlap) {
    t.numa_note = std::format("the kernel's {} NUMA nodes overlap, so they are ignored", t.nodes.size());
    t.nodes.clear();
  }
  // No node directory at all (kernel built without NUMA), or none usable: one node.
  if (t.nodes.empty()) {
    NumaNode all;
    all.cpus.assign(online.begin(), online.end());
    all.mem_total_bytes = t.mem_total_bytes;
    t.nodes.push_back(std::move(all));
  }
}

// cgroup v2 limits. A limit on any ancestor group applies as well, so every level from
// this process's group up to the mount point is read and the tightest value kept. Inside
// a container the group appears as "/", and the limit files sit at the mount point itself.
void read_cgroup(const TopologyRoots& roots, Topology& t) {
  std::ifstream in(roots.proc + "/self/cgroup");
  std::string path;
  for (std::string line; std::getline(in, line);) {
    if (line.starts_with("0::")) {
      path = trim(line.substr(3));
      break;
    }
  }
  if (path.empty() || path.front() != '/') return;  // cgroup v1 only, or unknown
  if (path.ends_with(" (deleted)")) path.resize(path.size() - 10);
  t.cgroup_path = path;

  const std::string mount = roots.sys + "/fs/cgroup";
  for (std::string rel = path;;) {
    const std::string dir = mount + (rel == "/" ? "" : rel);
    if (const auto text = read_text(dir + "/cpu.max")) {
      // "max 100000" (no limit) or "200000 100000" (quota and period, in microseconds).
      const auto parts = split(trim(*text), ' ');
      if (parts.size() >= 2 && parts[0] != "max") {
        const auto quota = parse_double(parts[0]);
        const auto period = parse_double(parts[1]);
        if (quota && period && *quota > 0 && *period > 0) {
          const double cpus = *quota / *period;
          if (t.cpu_quota == 0 || cpus < t.cpu_quota) t.cpu_quota = cpus;
        }
      }
    }
    // memory.max is the hard limit; memory.high is where the kernel starts taking memory
    // back from the group, which for jobs means swapping. Either is "max" when unset.
    uint64_t limit = 0;
    for (const char* file : {"/memory.max", "/memory.high"}) {
      if (const auto text = read_text(dir + file)) {
        if (const auto bytes = parse_int(trim(*text)); bytes && *bytes > 0) {
          const auto value = static_cast<uint64_t>(*bytes);
          if (limit == 0 || value < limit) limit = value;
        }
      }
    }
    if (limit > 0) {
      if (t.mem_limit_bytes == 0 || limit < t.mem_limit_bytes) t.mem_limit_bytes = limit;
      // Of what the group holds, files can be dropped; anonymous memory cannot.
      uint64_t anon = 0;
      if (const auto stat = read_text(dir + "/memory.stat")) {
        for (const auto& line : split(*stat, '\n')) {
          const auto parts = split(trim(line), ' ');
          if (parts.size() == 2 && parts[0] == "anon") {
            if (const auto bytes = parse_int(parts[1]); bytes && *bytes > 0) anon = static_cast<uint64_t>(*bytes);
            break;
          }
        }
      }
      const uint64_t free_bytes = limit > anon ? limit - anon : 0;
      if (!t.cgroup_mem_free_bytes || free_bytes < *t.cgroup_mem_free_bytes) t.cgroup_mem_free_bytes = free_bytes;
    }
    if (rel == "/" || rel.empty()) break;
    const auto slash = rel.rfind('/');
    rel = slash == 0 || slash == std::string::npos ? "/" : rel.substr(0, slash);
  }
}

// Labels every core with its NUMA node, last-level cache domain and L2 cache.
void locate_cores(Topology& t) {
  int top_level = 0;
  for (const auto& c : t.caches) {
    if (c.type != "Instruction") top_level = std::max(top_level, c.level);
  }
  // The data or unified cache of this level that serves the CPU, as a position in t.caches.
  const auto cache_at = [&](int level, int cpu) -> int {
    for (size_t i = 0; i < t.caches.size(); ++i) {
      const auto& c = t.caches[i];
      if (c.level != level || c.type == "Instruction") continue;
      if (std::find(c.shared_cpus.begin(), c.shared_cpus.end(), cpu) != c.shared_cpus.end()) return static_cast<int>(i);
    }
    return -1;
  };
  // Domains are numbered in core order. A core's last-level cache is the highest level
  // that core has, which is not the same for every core: the efficiency cores of some
  // hybrid CPUs share an L2 and have no L3 at all. Cores with no cache information fall
  // back to one domain per package (and one L2 each).
  std::map<std::pair<int, int>, int> llc_ids, l2_ids;
  const auto number = [](std::map<std::pair<int, int>, int>& ids, std::pair<int, int> key) {
    return ids.try_emplace(key, static_cast<int>(ids.size())).first->second;
  };

  // A cache that serves one core alone groups nothing. Where even the largest cache is
  // private (POWER8, older Opterons, many small ARM chips) the cores are grouped by NUMA
  // node instead, or by package on a machine with a single node: what they then share is
  // the memory controller.
  const auto reaches_other_cores = [&](int cache, int cpu) {
    const auto self = std::find_if(t.cpus.begin(), t.cpus.end(), [&](const LogicalCpu& c) { return c.id == cpu; });
    for (int other : t.caches[static_cast<size_t>(cache)].shared_cpus) {
      if (self == t.cpus.end() || std::find(self->siblings.begin(), self->siblings.end(), other) == self->siblings.end()) {
        return true;
      }
    }
    return false;
  };
  bool any_shared = false, any_private = false;
  for (size_t i = 0; i < t.cores.size(); ++i) {
    auto& core = t.cores[i];
    const int cpu = core.cpus.front();
    core.node = 0;
    for (const auto& node : t.nodes) {
      if (std::find(node.cpus.begin(), node.cpus.end(), cpu) != node.cpus.end()) core.node = node.id;
    }
    int llc = -1;
    for (int level = top_level; level >= 2 && llc < 0; --level) {
      const int cache = cache_at(level, cpu);
      if (cache >= 0 && reaches_other_cores(cache, cpu)) llc = cache;
    }
    (llc >= 0 ? any_shared : any_private) = true;
    const std::pair<int, int> fallback =
        t.nodes.size() > 1 ? std::pair{1, core.node} : std::pair{2, std::max(core.package_id, 0)};
    core.llc = number(llc_ids, llc >= 0 ? std::pair{0, llc} : fallback);
    const int l2 = cache_at(2, cpu);
    core.l2 = number(l2_ids, l2 >= 0 ? std::pair{0, l2} : std::pair{1, static_cast<int>(i)});
  }
  if (any_private && !any_shared) t.domain_basis = t.nodes.size() > 1 ? "NUMA node" : "package";
}

std::string cache_label(const CacheInstance& c) {
  std::string label = "L" + std::to_string(c.level);
  if (c.type == "Data") label += "d";
  else if (c.type == "Instruction") label += "i";
  return label;
}

}  // namespace

const char* to_string(CoreKind kind) {
  switch (kind) {
    case CoreKind::Performance: return "performance";
    case CoreKind::Efficiency: return "efficiency";
    default: return "unknown";
  }
}

TopologyRoots roots_from_environment() {
  TopologyRoots roots;
  if (const char* dir = std::getenv("COREPILOT_SYSROOT"); dir && *dir) {
    roots.sys = std::string(dir) + "/sys";
    roots.proc = std::string(dir) + "/proc";
    roots.use_process_affinity = false;
    roots.root = dir;
  }
  return roots;
}

Topology discover_topology(const TopologyRoots& roots) {
  Topology t;
  const std::string cpu_root = roots.sys + "/devices/system/cpu";

  const std::vector<int> online = online_cpus(cpu_root);
  if (online.empty()) throw Error("no CPUs found under " + cpu_root);

  std::set<int> allowed(online.begin(), online.end());
  if (roots.use_process_affinity) {
    cpu_set_t mask;
    CPU_ZERO(&mask);
    if (sched_getaffinity(0, sizeof(mask), &mask) == 0) {
      std::set<int> in_mask;
      for (int c : online) {
        if (c < CPU_SETSIZE && CPU_ISSET(c, &mask)) in_mask.insert(c);
      }
      if (!in_mask.empty()) allowed = std::move(in_mask);
    }
  }

  // A saved machine has no process to ask, but it may record the cpuset its process was in.
  bool cpuset_limits_cpus = false;
  if (!roots.root.empty()) {
    const SavedCpuset saved = read_saved_cpuset(roots);
    t.cpuset = saved.name;
    if (saved.cpus) {
      std::set<int> inside;
      for (int c : *saved.cpus) {
        if (allowed.count(c)) inside.insert(c);
      }
      if (!inside.empty() && inside.size() < allowed.size()) {
        allowed = std::move(inside);
        cpuset_limits_cpus = true;
      }
    }
    if (saved.mems) t.cpuset_mems = *saved.mems;  // read_numa keeps it only if it leaves a node out
  }

  const std::set<int> online_set(online.begin(), online.end());
  std::map<std::tuple<int, std::string, int>, CacheInstance> caches;
  // Packages are told apart by the CPUs they hold, not by physical_package_id: that id is
  // -1 on POWER and s390, and is reused across packages by some firmware. Numbered from 0
  // in CPU order. Key: (0, lowest CPU of the package), or (1, kernel id) without a CPU set.
  std::map<std::pair<int, int>, int> package_ids;
  for (int id : online) {
    LogicalCpu c;
    c.id = id;
    c.allowed = allowed.count(id) > 0;
    const std::string dir = cpu_root + "/cpu" + std::to_string(id);
    const std::string topo = dir + "/topology/";
    c.core_id = static_cast<int>(read_long(topo + "core_id").value_or(-1));

    // Each set has a current name and the one older kernels use.
    auto package = read_cpus(topo + "package_cpus", topo + "package_cpus_list", online_set);
    if (package.empty()) package = read_cpus(topo + "core_siblings", topo + "core_siblings_list", online_set);
    const std::pair<int, int> package_key =
        !package.empty() ? std::pair{0, package.front()}
                         : std::pair{1, static_cast<int>(read_long(topo + "physical_package_id").value_or(-1))};
    c.package_id = package_ids.try_emplace(package_key, static_cast<int>(package_ids.size())).first->second;

    c.siblings = read_cpus(topo + "core_cpus", topo + "core_cpus_list", online_set);
    if (c.siblings.empty()) c.siblings = read_cpus(topo + "thread_siblings", topo + "thread_siblings_list", online_set);
    if (std::find(c.siblings.begin(), c.siblings.end(), id) == c.siblings.end()) c.siblings = {id};

    c.max_freq_khz = static_cast<uint64_t>(
        std::max(0L, read_long(dir + "/cpufreq/cpuinfo_max_freq").value_or(0)));
    c.capacity = read_long(dir + "/cpu_capacity").value_or(0);

    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir + "/cache", ec)) {
      if (!entry.path().filename().string().starts_with("index")) continue;
      const std::string idx = entry.path().string();
      CacheInstance ci;
      ci.level = static_cast<int>(read_long(idx + "/level").value_or(0));
      if (ci.level <= 0) continue;
      ci.type = read_text(idx + "/type").value_or("");
      ci.size_bytes = parse_size(read_text(idx + "/size").value_or("")).value_or(0);
      ci.shared_cpus = read_cpus(idx + "/shared_cpu_map", idx + "/shared_cpu_list", online_set);
      // No usable set (missing, or empty as on some ia64 kernels): the cache is the core's.
      if (std::find(ci.shared_cpus.begin(), ci.shared_cpus.end(), id) == ci.shared_cpus.end()) ci.shared_cpus = c.siblings;
      // One entry per physical cache: CPUs that share it report the same lowest CPU id.
      caches.emplace(std::make_tuple(ci.level, ci.type, ci.shared_cpus.front()), std::move(ci));
    }
    t.cpus.push_back(std::move(c));
  }
  for (auto& [key, cache] : caches) t.caches.push_back(std::move(cache));

  classify_cores(roots, t);

  // Group hardware threads into physical cores by their lowest sibling id.
  std::map<int, PhysicalCore> by_first_sibling;
  for (const auto& c : t.cpus) {
    auto& core = by_first_sibling[c.siblings.front()];
    core.package_id = c.package_id;
    core.kind = c.kind;
    if (c.allowed) core.cpus.push_back(c.id);
    if (c.siblings.size() > 1) t.smt_active = true;
  }
  for (auto& [first, core] : by_first_sibling) {
    if (!core.cpus.empty()) t.cores.push_back(std::move(core));
  }

  read_proc(roots, t);
  read_numa(roots, t);
  if (!cpuset_limits_cpus && t.cpuset_mems.empty()) t.cpuset.clear();  // a cpuset that limits nothing
  read_cgroup(roots, t);
  locate_cores(t);
  return t;
}

int Topology::logical_count() const {
  int n = 0;
  for (const auto& core : cores) n += static_cast<int>(core.cpus.size());
  return n;
}

int Topology::physical_count() const { return static_cast<int>(cores.size()); }

int Topology::count(CoreKind kind) const {
  return static_cast<int>(
      std::count_if(cores.begin(), cores.end(), [&](const PhysicalCore& c) { return c.kind == kind; }));
}

std::vector<int> Topology::usable_cpus() const {
  std::vector<int> out;
  for (const auto& core : cores) out.insert(out.end(), core.cpus.begin(), core.cpus.end());
  std::sort(out.begin(), out.end());
  return out;
}

uint64_t Topology::llc_bytes() const {
  int top_level = 0;
  uint64_t size = 0;
  for (const auto& c : caches) {
    if (c.level > top_level || (c.level == top_level && c.size_bytes > size)) {
      top_level = c.level;
      size = c.size_bytes;
    }
  }
  return size;
}

int Topology::llc_domains() const {
  std::set<int> domains;
  for (const auto& core : cores) domains.insert(core.llc);
  return static_cast<int>(domains.size());
}

int Topology::cpu_budget() const {
  const int logical = std::max(logical_count(), 1);
  if (cpu_quota <= 0) return logical;
  // A quota of 2.5 CPUs can keep three threads busy most of the time; round up.
  return std::clamp(static_cast<int>(std::ceil(cpu_quota - 1e-9)), 1, logical);
}

uint64_t Topology::memory_headroom_bytes() const {
  const uint64_t machine = mem_available_bytes > 0 ? mem_available_bytes : mem_total_bytes;
  if (cgroup_mem_free_bytes && (machine == 0 || *cgroup_mem_free_bytes < machine)) return *cgroup_mem_free_bytes;
  return machine;
}

std::string Topology::signature() const {
  std::string shape = std::format("{}|{}|{}|{}|{}", model_name, logical_count(), physical_count(),
                                  count(CoreKind::Efficiency), virtualized ? "vm" : "bare");
  // A CPU quota changes what the best shape is, so it is part of the machine's identity.
  if (cpu_budget() < logical_count()) shape += std::format("|quota{}", cpu_budget());
  return hex(fnv1a(shape)).substr(0, 12);
}

std::string describe(const Topology& t) {
  std::string out;
  const auto row = [&](std::string_view label, const std::string& text) {
    out += std::format("{:<10} {}\n", label, text);
  };

  row("CPU", t.model_name);
  row("Cores", std::format("{} physical, {} logical (SMT {})", t.physical_count(), t.logical_count(),
                           t.smt_active ? "on" : "off"));
  if (t.hybrid) {
    row("", std::format("hybrid: {} performance + {} efficiency, detected from {}",
                        t.count(CoreKind::Performance), t.count(CoreKind::Efficiency), t.kind_source));
  }
  row("Usable", std::format("CPUs {}", format_cpu_list(t.usable_cpus())));
  if (!t.cpuset.empty()) {
    row("", std::format("as allowed by cpuset {}{}", t.cpuset,
                        t.cpuset_mems.empty() ? ""
                                              : std::format(", with memory from NUMA node{} {}",
                                                            t.cpuset_mems.size() == 1 ? "" : "s",
                                                            format_cpu_list(t.cpuset_mems))));
  }
  if (t.cpu_quota > 0) {
    row("", std::format("cgroup {} allows {:.2f} CPUs of time: at most {} threads are planned", t.cgroup_path,
                        t.cpu_quota, t.cpu_budget()));
  }

  // Collapse identical caches: "L2 2.5 MiB x8, private". Caches of one level that differ in
  // size or sharing (the two core types of a hybrid CPU) get a line each, largest first.
  std::map<std::tuple<int, std::string, uint64_t, size_t>, int> groups;
  for (const auto& c : t.caches) {
    ++groups[{c.level, cache_label(c), ~c.size_bytes, c.shared_cpus.size()}];
  }
  bool first = true;
  for (const auto& [key, count] : groups) {
    const auto& [level, label, inverted_size, shared_by] = key;
    const std::string sharing = shared_by <= 1 ? "private to one CPU" : std::format("shared by {} CPUs", shared_by);
    row(first ? "Caches" : "", std::format("{:<4} {:>9} x{}  {}", label, human_bytes(~inverted_size), count, sharing));
    first = false;
  }

  if (t.llc_domains() > 1 && t.domain_basis.empty()) {
    row("", std::format("{} cache domains: cores in one domain share a last-level cache", t.llc_domains()));
  } else if (t.llc_domains() > 1) {
    row("", std::format("no cache is shared between cores, so they are grouped by {}: {} groups", t.domain_basis,
                        t.llc_domains()));
  }
  if (t.nodes.size() > 1) {
    std::string text;
    for (const auto& node : t.nodes) {
      text += std::format("{}node {}: CPUs {} ({})", text.empty() ? "" : "; ", node.id, format_cpu_list(node.cpus),
                          human_bytes(node.mem_total_bytes));
    }
    row("NUMA", text);
  }
  if (t.memory_only_nodes > 0) {
    row(t.nodes.size() > 1 ? "" : "NUMA", std::format("{} more node{} with memory and no CPUs", t.memory_only_nodes,
                                                      t.memory_only_nodes == 1 ? "" : "s"));
  }
  if (!t.numa_note.empty()) row(t.nodes.size() > 1 || t.memory_only_nodes > 0 ? "" : "NUMA", t.numa_note);

  row("Memory", std::format("{} total, {} available", human_bytes(t.mem_total_bytes),
                            human_bytes(t.mem_available_bytes)));
  if (t.mem_limit_bytes > 0) {
    row("", std::format("cgroup {} limits memory to {}, {} of it free", t.cgroup_path, human_bytes(t.mem_limit_bytes),
                        human_bytes(t.cgroup_mem_free_bytes.value_or(t.mem_limit_bytes))));
  }
  if (t.virtualized) {
    row("Note", "running under a hypervisor: core types, SMT pairs and cache sharing may be");
    row("", "synthetic, and virtual CPUs are not fixed to physical cores.");
  }
  return out;
}

}  // namespace corepilot
