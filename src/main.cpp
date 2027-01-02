// corepilot: hardware-aware workload runner.
//
//   corepilot info                         what the machine looks like
//   corepilot run -- CMD...                run one command, measured, with a learned thread count
//   corepilot sweep --jobs FILE            run many independent jobs at the best measured shape
//   corepilot detect --jobs FILE           what the jobs are and what would be set for them
//   corepilot profiles                     what has been learned so far

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <deque>
#include <format>
#include <fstream>
#include <iostream>
#include <memory>
#include <numeric>
#include <string>
#include <map>
#include <set>
#include <tuple>
#include <vector>

#include <poll.h>
#include <unistd.h>

#include "apps.hpp"
#include "cgroup.hpp"
#include "energy.hpp"
#include "executor.hpp"
#include "jobs.hpp"
#include "load.hpp"
#include "pressure.hpp"
#include "json.hpp"
#include "optimizer.hpp"
#include "perf.hpp"
#include "placement.hpp"
#include "process.hpp"
#include "profile_store.hpp"
#include "topology.hpp"
#include "util.hpp"

using namespace corepilot;

namespace {

constexpr const char* kVersion = "0.3.1";

std::vector<std::string> g_command_line;  // as given, for starting again inside a systemd scope

constexpr const char* kUsage = R"(corepilot - hardware-aware workload runner

Usage:
  corepilot info [--json]
  corepilot run [options] -- COMMAND [ARGS...]
  corepilot sweep --jobs FILE [options]
  corepilot detect [--shape WxT] (--jobs FILE | -- COMMAND [ARGS...])
  corepilot profiles

info shows the hardware as CorePilot sees it; detect shows what a workload was
recognised as and exactly what would be set for it, without running anything.

run options:
  --threads N|auto|keep   thread count to give the command (default: auto)
                          auto  tries each candidate count across runs, then keeps the fastest
                          keep  leaves the command's threading alone
  --cpus LIST             pin the command to these CPUs, e.g. 0-3
  --pin auto|on|off       on confines the command to the best CPUs for its thread count,
                          performance cores first; auto (default) and off leave it to
                          the kernel, except that auto confines a program whose thread
                          count cannot be set in any other way (oneTBB)
  --app auto|none|NAMES   what the command is (default: auto-detect); see `corepilot detect`
  --name NAME             name this workload in the profile store
  --explore               measure the least-tried thread count again
  --no-learn              do not record this run
  --no-perf               do not open performance counters

sweep options:
  --jobs FILE             JSON job file (required)
  --mode adaptive|grid|fixed
                          adaptive  successive halving over candidate shapes (default)
                          grid      one measurement of every candidate, then the best
                          fixed     use --workers and --threads as given
  --workers N             concurrent jobs (fixed mode; default: all logical CPUs)
  --threads N             threads per job (fixed mode; default: 1)
  --max-workers N         never run more than N jobs at once
  --max-explore FRAC      share of the jobs that may be used to explore (default 0.35)
  --no-predict            measure every candidate shape; by default, a shape is skipped when
                          even jobs as fast as one running alone could not catch up
  --no-pressure           keep the number of jobs at once whatever memory they need; by
                          default no more are started than fit in the memory that was
                          free, going by what the running ones hold and a typical job,
                          the newest are paused if they outgrow that, and while the kernel
                          reports tasks stalled waiting for memory the number is
                          lowered and running jobs beyond it are paused
  --no-cgroup             do not give the jobs control groups of their own; by default,
                          where systemd lets a user have them, each job runs in one: it
                          is paused by freezing it, stopped together with everything it
                          started, and memory pressure is read for the jobs alone
  --job-memory SIZE       no job may use more memory than SIZE (500M, 2G, ...): one that
                          needs more is stopped, alone, and counts as failed. Needs the
                          control groups above
  --patience K            abandon a trial once it is K times slower than the best shape
                          so far; its unfinished jobs are run again later (default 3,
                          0 never abandons)
  --explore               ignore stored results and explore from scratch
  --pin auto|on|off       confine each job to its own CPUs, chosen from the topology
                          auto  only if that was measured to be faster: an adaptive or
                                grid sweep with enough jobs tries the chosen shape both
                                ways, unless other programs are keeping the CPUs busy
                                (default). Programs whose thread count cannot be set in
                                any other way (oneTBB) are confined without measuring
                          on    always
                          off   never; leave placement to the kernel
  --app auto|none|NAMES   what the jobs are (default: auto-detect), e.g. xgboost,sklearn
  --timeout SECONDS       kill any job that runs longer than this
  --log-dir DIR|none      where job output goes (default: corepilot-logs)
  --report FILE           write per-job results as JSON
  --name NAME             name this workload in the profile store
  --no-learn              do not record results
  --no-perf               do not open performance counters
  --dry-run               print the plan and exit
)";

struct Args {
  std::vector<std::string> v;
  size_t i = 0;

  bool empty() const { return i >= v.size(); }
  std::string pop() { return v[i++]; }
  std::string value(const std::string& flag) {
    if (empty()) throw Error(flag + " needs a value");
    return v[i++];
  }
  std::vector<std::string> rest() {
    std::vector<std::string> out(v.begin() + static_cast<std::ptrdiff_t>(i), v.end());
    i = v.size();
    return out;
  }
};

int int_value(const std::string& text, const std::string& flag, int min) {
  const auto v = parse_int(text);
  if (!v || *v < min || *v > 1'000'000) throw Error(std::format("{}: '{}' is not a valid number", flag, text));
  return static_cast<int>(*v);
}

// A size with its unit, as in 500M, 2G or 1.5GiB, in kB.
uint64_t size_kb_value(const std::string& text, const std::string& flag) {
  size_t unit_at = 0;
  while (unit_at < text.size() && (std::isdigit(static_cast<unsigned char>(text[unit_at])) || text[unit_at] == '.')) {
    ++unit_at;
  }
  const auto number = parse_double(text.substr(0, unit_at));
  std::string unit = text.substr(unit_at);
  for (char& c : unit) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (unit.ends_with("ib")) unit.resize(unit.size() - 2);
  else if (unit.size() == 2 && unit[1] == 'b') unit.resize(1);
  const double kb_per_unit = unit == "k" ? 1.0 : unit == "m" ? 1024.0 : unit == "g" ? 1024.0 * 1024 :
                             unit == "t" ? 1024.0 * 1024 * 1024 : 0.0;
  if (!number || kb_per_unit == 0.0 || *number * kb_per_unit < 1024.0 || *number * kb_per_unit > 1e15) {
    throw Error(std::format("{}: '{}' is not a size (give a number and a unit, as in 500M or 2G; 1M at the least)",
                            flag, text));
  }
  return static_cast<uint64_t>(*number * kb_per_unit);
}

double double_value(const std::string& text, const std::string& flag, double min, double max) {
  const auto v = parse_double(text);
  if (!v || *v < min || *v > max) throw Error(std::format("{}: '{}' is out of range", flag, text));
  return *v;
}

std::string join(const std::vector<std::string>& parts, std::string_view sep) {
  std::string out;
  for (const auto& p : parts) {
    if (!out.empty()) out += sep;
    out += p;
  }
  return out;
}

std::string config_list(const std::vector<ExecConfig>& configs) {
  std::vector<std::string> names;
  for (const auto& c : configs) names.push_back(c.str());
  return join(names, " ");
}

std::string with_commas(uint64_t n) {
  std::string s = std::to_string(n);
  for (int pos = static_cast<int>(s.size()) - 3; pos > 0; pos -= 3) s.insert(static_cast<size_t>(pos), ",");
  return s;
}

PinMode pin_value(const std::string& v) {
  if (v == "auto") return PinMode::Auto;
  if (v == "on") return PinMode::On;
  if (v == "off") return PinMode::Off;
  throw Error("--pin must be auto, on or off");
}

// --app: auto-detect, nothing, or runtimes named by the user.
template <typename Detect>
AppReport resolve_apps(const std::string& option, Detect&& detect) {
  if (option == "auto") return detect();
  if (option == "none") return {};
  std::vector<std::string> ids;
  for (auto id : split(option, ',')) {
    id = trim(id);
    if (id.empty()) continue;
    if (!known_runtime(id)) throw Error("--app: unknown runtime '" + id + "' (known: " + known_runtime_list() + ")");
    ids.push_back(id);
  }
  return report_for(ids);
}

// What the workload was recognised as. `verbose` adds the evidence and what is set for it.
std::string workload_text(const AppReport& apps, bool verbose) {
  std::string out = "workload: ";
  if (apps.runtimes.empty()) {
    out += "not recognised; thread counts are still set for every runtime CorePilot knows\n";
  } else {
    std::vector<std::string> titles;
    for (const auto& id : apps.runtimes) titles.push_back(runtime_title(id));
    out += join(titles, ", ") + "\n";
  }
  if (verbose) {
    for (const auto& why : apps.evidence) out += "  found: " + why + "\n";
    for (const auto& id : apps.runtimes) {
      out += std::format("  {}: {}\n", runtime_title(id), runtime_control(id));
    }
  }
  if (apps.single_threaded) {
    out += "  the jobs cannot use a second thread, so only the number of concurrent jobs is varied\n";
  }
  if (apps.nested_pools) {
    out += "  the jobs start joblib workers: a pinned job lets joblib divide its CPUs among them; an\n"
           "  unpinned job gets one native thread per worker, since joblib cannot see its share\n";
  }
  for (const auto& w : apps.warnings) out += "  warning: " + w + "\n";
  return out;
}

std::string env_text(const std::vector<std::pair<std::string, std::string>>& env) {
  std::string out, line = " ";
  for (const auto& [name, value] : env) {
    const std::string item = " " + name + "=" + value;
    if (line.size() + item.size() > 100) {
      out += line + "\n";
      line = " ";
    }
    line += item;
  }
  return out + line + "\n";
}

std::string placement_text(const Placement& p) {
  if (p.oversubscribed && !p.confined()) return p.summary;
  if (!p.confined()) return "not pinned: the kernel places the threads";
  return p.summary;
}

std::string human_joules(double j) {
  if (j >= 1e6) return std::format("{:.2f} MJ", j / 1e6);
  if (j >= 1e4) return std::format("{:.1f} kJ", j / 1e3);
  if (j >= 1e3) return std::format("{:.2f} kJ", j / 1e3);
  if (j >= 10) return std::format("{:.0f} J", j);
  return std::format("{:.2f} J", j);
}

// The machine CorePilot plans for: this one, or one described by a saved copy of its
// /sys and /proc under COREPILOT_SYSROOT. Jobs can only be run on this one.
Topology load_topology(bool will_run_jobs) {
  const TopologyRoots roots = roots_from_environment();
  if (roots.sys != "/sys" && will_run_jobs) {
    throw Error("COREPILOT_SYSROOT describes another machine; with it set, only info, detect and "
                "sweep --dry-run work");
  }
  return discover_topology(roots);
}

// What other programs are using of the CPUs jobs could be placed on, measured now, and
// whether that is enough for --pin auto not to try confining jobs (see load.hpp). Nothing
// for a machine described by COREPILOT_SYSROOT, whose load is not this machine's.
struct OtherLoad {
  double in_use = 0;
  int usable = 0;
  bool busy = false;

  std::string text() const {
    return std::format("other programs are using about {:.1f} of {} CPU{}", in_use, usable, usable == 1 ? "" : "s");
  }
};

std::optional<OtherLoad> other_load(const Topology& topo) {
  if (roots_from_environment().sys != "/sys") return std::nullopt;
  const std::vector<int> usable = topo.usable_cpus();
  const auto in_use = measure_cpus_in_use(usable);
  if (!in_use) return std::nullopt;
  OtherLoad load;
  load.in_use = *in_use;
  load.usable = static_cast<int>(usable.size());
  load.busy = busy_enough_to_leave_unpinned(load.in_use, load.usable);
  return load;
}

// One energy figure for a stretch of time, or why there is none.
std::string energy_text(EnergyMeter& meter, double start_s, double end_s, size_t jobs) {
  if (!meter.available()) return "not measured on this system (see `corepilot info`)";
  const auto joules = meter.joules_between(start_s, end_s);
  if (!joules) {
    if (meter.source() == EnergyMeter::Source::Battery && end_s - start_s < meter.min_window_s()) {
      return std::format("not measured: the battery gauge needs about {:.0f} s, this took {}",
                         meter.min_window_s(), human_duration(end_s - start_s));
    }
    return "not measured: " + meter.note();
  }
  std::string out = std::format("{}, {:.1f} W average", human_joules(*joules), *joules / (end_s - start_s));
  if (jobs > 1) out += std::format(", {} per job", human_joules(*joules / static_cast<double>(jobs)));
  return out + " - " + meter.scope();
}

// ---------------------------------------------------------------- info

int cmd_info(Args& args) {
  bool json = false;
  while (!args.empty()) {
    const std::string flag = args.pop();
    if (flag == "--json") json = true;
    else throw Error("info: unknown option '" + flag + "'");
  }
  const Topology topo = load_topology(false);
  if (json) {
    // The discovered hardware only, for scripts and for checking against other tools.
    std::set<int> packages;
    for (const auto& core : topo.cores) packages.insert(core.package_id);
    std::map<std::tuple<int, std::string, uint64_t, size_t>, int> caches;
    // Only caches that serve a CPU this process may use.
    const std::vector<int> usable = topo.usable_cpus();
    for (const auto& c : topo.caches) {
      const bool serves = std::any_of(c.shared_cpus.begin(), c.shared_cpus.end(), [&](int cpu) {
        return std::binary_search(usable.begin(), usable.end(), cpu);
      });
      if (serves) ++caches[{c.level, c.type, c.size_bytes, c.shared_cpus.size()}];
    }
    std::cout << std::format(
        "{{\"model\": \"{}\", \"logical\": {}, \"physical\": {}, \"packages\": {}, \"smt\": {}, \"hybrid\": {}, "
        "\"performance_cores\": {}, \"efficiency_cores\": {}, \"numa_nodes\": {}, \"memory_only_nodes\": {}, "
        "\"cache_domains\": {}, \"memory_bytes\": {}, \"virtualized\": {}, \"caches\": [",
        json_escape(topo.model_name), topo.logical_count(), topo.physical_count(), packages.size(), topo.smt_active,
        topo.hybrid, topo.count(CoreKind::Performance), topo.count(CoreKind::Efficiency), topo.nodes.size(),
        topo.memory_only_nodes, topo.llc_domains(), topo.mem_total_bytes, topo.virtualized);
    bool first_cache = true;
    for (const auto& [key, count] : caches) {
      const auto& [level, type, size, shared_by] = key;
      std::cout << std::format("{}{{\"level\": {}, \"type\": \"{}\", \"size_bytes\": {}, \"shared_by\": {}, \"count\": {}}}",
                               first_cache ? "" : ", ", level, json_escape(type), size, shared_by, count);
      first_cache = false;
    }
    std::cout << "]";
    if (!topo.cpuset.empty()) {
      std::cout << std::format(", \"cpuset\": \"{}\"", json_escape(topo.cpuset));
      if (!topo.cpuset_mems.empty()) std::cout << std::format(", \"allowed_memory_nodes\": {}", topo.cpuset_mems.size());
    }
    std::cout << "}\n";
    return 0;
  }
  const bool this_machine = roots_from_environment().sys == "/sys";
  if (!this_machine) std::cout << "Described by the files under COREPILOT_SYSROOT, not this machine.\n";
  std::cout << describe(topo);

  if (this_machine) {
    const PerfCapabilities caps = probe_perf();
    std::cout << std::format("{:<10} hardware counters: {}\n", "Perf",
                             caps.hardware ? "available" : "unavailable - " + caps.note);
    std::cout << std::format("{:<10} software counters: {}\n", "", caps.software ? "available" : "unavailable");

    EnergyMeter meter = EnergyMeter::open();
    std::string energy = meter.available() ? meter.scope() : "not measured - " + meter.note();
    if (const auto watts = meter.watts_now()) energy += std::format(", drawing {:.1f} W now", *watts);
    if (meter.available() && !meter.note().empty()) energy += "; " + meter.note();
    std::cout << std::format("{:<10} {}\n", "Energy", energy);

    if (const auto load = other_load(topo)) {
      std::cout << std::format("{:<10} {}: with --pin auto, jobs are {}\n", "Load", load->text(),
                               load->busy ? "not tried pinned, so that the kernel can move them out of the way"
                                          : "also tried pinned, which is kept if it is faster");
    }
    if (this_machine) {
      const auto cpu = read_pressure("cpu"), memory = read_pressure("memory"), io = read_pressure("io");
      if (cpu || memory || io) {
        const auto pct = [](const std::optional<PressureLine>& p) {
          return p ? std::format("{:.1f}%", p->avg10) : std::string("unknown");
        };
        std::cout << std::format("{:<10} in the last 10 s some task waited for a CPU {} of the time, for memory {}, "
                                 "for disk {}\n", "Pressure", pct(cpu), pct(memory), pct(io));
      } else {
        std::cout << std::format("{:<10} not reported by this kernel: a sweep cannot tell when its jobs run short "
                                 "of memory\n", "Pressure");
      }
      const std::string group = own_cgroup_path();
      const std::string group_dir = "/sys/fs/cgroup" + (group == "/" ? std::string() : group);
      const char* groups =
          group.empty()                    ? "not used: this system has no unified control group tree"
          : cgroup_is_delegated(group_dir) ? "a sweep gives each job a control group of its own"
          : may_move_to_scope(group) && can_start_scope()
              ? "a sweep starts itself inside a systemd scope and gives each job a control group of its own"
          : cgroup_is_plain_session(group) && !user_lingers()
              ? "not used by sweeps here: a sweep moved to the user's systemd would be stopped at logout. "
                "`loginctl enable-linger` changes that; so does starting one with systemd-run --user --scope "
                "-p Delegate=yes corepilot ..."
              : "not used by sweeps here: this control group is not ours to divide (systemd-run --user --scope "
                "-p Delegate=yes corepilot ... would make one that is)";
      std::cout << std::format("{:<10} {}\n", "Cgroups", groups);
    }
  }

  const ShapeSpace space = shape_space(topo);
  bool first_budget = true;
  for (const auto& b : space.budgets) {
    std::cout << std::format("{:<10} {:>3} threads at once: {}\n", first_budget ? "Budgets" : "", b.threads, b.what);
    first_budget = false;
  }
  std::cout << std::format("{:<10} {}  (workers x threads, tried by a large sweep)\n", "Shapes",
                           config_list(candidate_configs(space, 1'000'000)));

  const ProfileStore store;
  std::cout << std::format("{:<10} {} ({} measurements)\n", "Profiles", store.path(), store.all().size());
  std::cout << std::format("{:<10} {}\n", "Machine", topo.signature());
  return 0;
}

// ---------------------------------------------------------------- run

// Thread counts worth trying for a single command on this machine.
std::vector<int> thread_candidates(const Topology& topo) {
  std::vector<int> out;
  const auto add = [&](int n) {
    if (n >= 1 && std::find(out.begin(), out.end(), n) == out.end()) out.push_back(n);
  };
  const int budget = topo.cpu_budget();
  const int physical = std::min(topo.physical_count(), budget);
  add(physical);
  add(std::min(topo.logical_count(), budget));
  if (topo.hybrid) add(std::min(topo.count(CoreKind::Performance), budget));
  add(physical / 2);
  if (physical / 4 >= 2) add(physical / 4);
  return out;
}

struct ThreadChoice {
  int threads = 0;
  std::string why;
};

ThreadChoice choose_threads(const std::vector<int>& candidates, const std::vector<ProfileSummary>& history,
                            bool explore) {
  const auto find = [&](int threads) -> const ProfileSummary* {
    for (const auto& s : history) {
      if (s.cfg.threads == threads && s.jobs > 0) return &s;
    }
    return nullptr;
  };

  size_t measured = 0;
  for (int t : candidates) measured += find(t) ? 1 : 0;

  for (int t : candidates) {
    if (!find(t)) {
      return {t, std::format("exploring: {} of {} thread counts measured so far", measured, candidates.size())};
    }
  }

  if (explore) {
    int least = candidates.front();
    for (int t : candidates) {
      if (find(t)->samples < find(least)->samples) least = t;
    }
    return {least, "re-measuring the least-tried thread count (--explore)"};
  }

  int best = candidates.front();
  for (int t : candidates) {
    if (find(t)->mean_wall_per_job() < find(best)->mean_wall_per_job()) best = t;
  }
  return {best, std::format("fastest of {} measured thread counts (average {})", candidates.size(),
                            human_duration(find(best)->mean_wall_per_job()))};
}

void print_run_report(const std::string& command, int threads, const std::string& why, const std::string& placed,
                      const ExitStatus& st, const std::string& energy) {
  std::string out = "\n-- corepilot ---------------------------------------------\n";
  const auto row = [&](std::string_view label, const std::string& text) {
    out += std::format("{:<14} {}\n", label, text);
  };
  row("command", command);
  row("threads", threads > 0 ? std::format("{} ({})", threads, why) : "left to the command");
  if (!placed.empty()) row("placement", placed);
  if (st.term_signal != 0) row("result", std::format("killed by signal {}", st.term_signal));
  else row("result", std::format("exit code {}", st.exit_code));
  row("elapsed", human_duration(st.elapsed_s));
  const double cpu = st.user_s + st.sys_s;
  row("cpu time", std::format("{} user, {} system ({:.1f} cores busy on average)", human_duration(st.user_s),
                              human_duration(st.sys_s), st.elapsed_s > 0 ? cpu / st.elapsed_s : 0.0));
  row("energy", energy);
  row("peak memory", human_bytes(static_cast<uint64_t>(std::max(0L, st.max_rss_kb)) * 1024));
  row("ctx switches", std::format("{} voluntary, {} involuntary", with_commas(static_cast<uint64_t>(st.voluntary_cs)),
                                  with_commas(static_cast<uint64_t>(st.involuntary_cs))));
  row("page faults", std::format("{} minor, {} major", with_commas(static_cast<uint64_t>(st.minor_faults)),
                                 with_commas(static_cast<uint64_t>(st.major_faults))));
  if (const auto migrations = st.perf.get(Counter::CpuMigrations)) row("cpu migrations", with_commas(*migrations));

  if (st.perf.has_hardware()) {
    row("cycles", with_commas(*st.perf.get(Counter::Cycles)));
    row("instructions", with_commas(*st.perf.get(Counter::Instructions)));
    if (const auto ipc = st.perf.ipc()) row("IPC", std::format("{:.2f} instructions per cycle", *ipc));
    if (const auto mpki = st.perf.mpki()) row("cache MPKI", std::format("{:.2f} misses per 1000 instructions", *mpki));
    if (const auto rate = st.perf.branch_miss_rate()) {
      row("branch misses", std::format("{:.2f}% of branches", *rate * 100.0));
    }
  } else {
    row("hw counters", "unavailable on this system (see `corepilot info`)");
  }
  std::fputs(out.c_str(), stderr);
}

// Keeps a measurement for next time. Where that is impossible (no home directory, a full or
// read-only disk) the jobs matter more: it is said once, and the work goes on.
void remember(const ProfileStore& store, const ProfileRecord& record) {
  static bool failed = false;
  if (failed) return;
  try {
    store.append(record);
  } catch (const Error& e) {
    failed = true;
    std::cout.flush();
    std::cerr << std::format("note: {}: what is learned now is not kept for next time (COREPILOT_HOME names "
                             "another folder; --no-learn keeps nothing)\n", e.what());
  }
}

int cmd_run(Args& args) {
  std::string threads_opt = "auto", cpus_opt, name, app_opt = "auto";
  PinMode pin = PinMode::Auto;
  bool explore = false, learn = true, perf = true;
  std::vector<std::string> command;

  while (!args.empty()) {
    const std::string flag = args.pop();
    if (flag == "--") {
      command = args.rest();
    } else if (flag == "--threads") {
      threads_opt = args.value(flag);
    } else if (flag == "--cpus") {
      cpus_opt = args.value(flag);
    } else if (flag == "--name") {
      name = args.value(flag);
    } else if (flag == "--pin") {
      pin = pin_value(args.value(flag));
    } else if (flag == "--app") {
      app_opt = args.value(flag);
    } else if (flag == "--explore") {
      explore = true;
    } else if (flag == "--no-learn") {
      learn = false;
    } else if (flag == "--no-perf") {
      perf = false;
    } else if (!flag.starts_with("-")) {
      command = args.rest();
      command.insert(command.begin(), flag);
    } else {
      throw Error("run: unknown option '" + flag + "'");
    }
  }
  if (command.empty()) throw Error("run: no command given (usage: corepilot run -- COMMAND [ARGS...])");

  const Topology topo = load_topology(true);
  const ProfileStore store;
  const std::string machine = topo.signature();
  const std::string command_text = join(command, " ");
  const std::string workload =
      !name.empty() ? name : command_text.substr(0, 48) + " #" + hex(fnv1a(join(command, "\x1f"))).substr(0, 8);

  const AppReport apps = resolve_apps(app_opt, [&] { return detect_command(command, "", {}); });
  std::fputs(workload_text(apps, false).c_str(), stderr);

  int threads = 0;
  std::string why;
  if (threads_opt == "auto") {
    if (apps.single_threaded) {
      threads = 1;
      why = "the command cannot use more";
    } else {
      const auto choice = choose_threads(thread_candidates(topo), store.summarize("run", workload, machine), explore);
      threads = choice.threads;
      why = choice.why;
    }
  } else if (threads_opt != "keep") {
    threads = int_value(threads_opt, "--threads", 1);
    why = "as requested";
  }

  SpawnSpec spec;
  spec.argv = command;
  std::string placed;
  if (!cpus_opt.empty()) {
    spec.cpus = parse_cpu_list(cpus_opt);
    placed = "CPUs " + format_cpu_list(spec.cpus) + " (as requested)";
  } else if (threads > 0) {
    // With --pin on, the best CPUs for its thread count: performance cores first, one thread
    // per physical core, all under one cache where possible. Otherwise the kernel places it,
    // which was faster wherever it was measured on real cores. A command that goes by the
    // CPUs it may use and by nothing else is the exception, unless other programs are busy
    // on them.
    const bool only_way = pin == PinMode::Auto && needs_confining(apps);
    if (only_way) pin = PinMode::On;
    const auto load = only_way ? other_load(topo) : std::nullopt;
    if (load && load->busy) {
      placed = "not pinned: " + load->text() + ", and a pinned command cannot move out of their way (--pin on pins it anyway)";
    } else {
      const Placement p = resolve_placement(topo, ExecConfig{1, threads}, pin);
      if (p.confined()) spec.cpus = p.cpus.front();
      placed = p.confined() ? std::format("CPUs {} ({})", format_cpu_list(spec.cpus), p.summary) : placement_text(p);
    }
  }
  if (threads > 0) {
    EnvContext ctx;
    ctx.cfg = ExecConfig{1, threads};
    ctx.confined = !spec.cpus.empty();
    ctx.oversubscribed = threads > topo.logical_count();
    ctx.virtualized = topo.virtualized;
    spec.env = job_environment(JobSet{}, apps, ctx);
  }
  spec.attach_perf = perf;
  spec.new_process_group = false;  // stay in the terminal's foreground group

  // Ctrl-C reaches the command directly; corepilot waits for it and still reports.
  std::signal(SIGINT, SIG_IGN);
  std::signal(SIGQUIT, SIG_IGN);
  EnergyMeter meter = EnergyMeter::open();
  Child child = spawn(spec);
  const double started = child.start_s;
  if (meter.available() && child.pidfd.valid()) {
    // Wait in one-second steps so the meter is read while the command runs.
    meter.sample_at(started);
    pollfd exited{child.pidfd.get(), POLLIN, 0};
    for (;;) {
      const int ready = poll(&exited, 1, 1000);
      if (ready > 0 || (ready < 0 && errno != EINTR)) break;
      meter.sample();
    }
  }
  const ExitStatus st = reap(child);
  const double ended = monotonic_seconds();
  meter.sample_at(ended);
  std::signal(SIGINT, SIG_DFL);
  std::signal(SIGQUIT, SIG_DFL);

  print_run_report(command_text, threads, why, placed, st, energy_text(meter, started, ended, 1));
  if (learn && threads > 0 && st.ok()) {
    remember(store, ProfileRecord{"run", workload, machine, ExecConfig{1, threads}, 1, st.elapsed_s,
                                  static_cast<long long>(std::time(nullptr))});
  }
  return st.term_signal != 0 ? 128 + st.term_signal : st.exit_code;
}

// ---------------------------------------------------------------- sweep

struct SweepOptions {
  std::string jobs_path, mode = "adaptive", name, log_dir = "corepilot-logs", report, app = "auto";
  int workers = 0, threads = 0, max_workers = 0;
  PinMode pin = PinMode::Auto;
  double timeout_s = 0, explore_fraction = 0.35, patience = 3.0;
  bool explore = false, dry_run = false, learn = true, perf = true, predict = true, pressure = true;
  bool cgroup = true;
  uint64_t job_memory_kb = 0;  // --job-memory; 0 for no limit
};

// Whether the group at `dir` is ours to divide: delegated by systemd, or the scope we just
// started ourselves in.
bool cgroup_is_ours(const std::string& dir, bool scoped) {
  return cgroup_is_delegated(dir) || (scoped && access((dir + "/cgroup.procs").c_str(), W_OK) == 0);
}

// Control groups of the sweep's own, where they can be had (see cgroup.hpp). In a group
// that is ours to divide they are made on the spot. From a plain login session corepilot
// starts itself again inside a delegated scope of the user's systemd, and this function
// does not return; the new start finds itself in that scope. (Not where that would have a
// sweep stopped at logout: see may_move_to_scope.)
std::unique_ptr<SweepCgroup> sweep_cgroup() {
  const bool scoped = std::getenv("COREPILOT_SCOPED") != nullptr;
  unsetenv("COREPILOT_SCOPED");  // a note to ourselves, not for the jobs
  const std::string path = own_cgroup_path();
  if (path.empty()) return nullptr;
  const std::string dir = "/sys/fs/cgroup" + (path == "/" ? std::string() : path);
  if (cgroup_is_ours(dir, scoped)) return SweepCgroup::create(dir);
  if (scoped || g_command_line.empty() || !may_move_to_scope(path) || !can_start_scope()) return nullptr;

  char exe[4096];
  const ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
  if (len <= 0) return nullptr;
  std::vector<std::string> self = {std::string(exe, static_cast<size_t>(len))};
  self.insert(self.end(), g_command_line.begin() + 1, g_command_line.end());
  const std::vector<std::string> command = scope_command(self);
  std::vector<char*> argv;
  for (const auto& arg : command) argv.push_back(const_cast<char*>(arg.c_str()));
  argv.push_back(nullptr);
  setenv("COREPILOT_SCOPED", "1", 1);
  std::cout.flush();
  execvp(argv[0], argv.data());
  unsetenv("COREPILOT_SCOPED");
  return nullptr;
}

SweepOptions parse_sweep(Args& args) {
  SweepOptions o;
  while (!args.empty()) {
    const std::string flag = args.pop();
    if (flag == "--jobs") o.jobs_path = args.value(flag);
    else if (flag == "--mode") o.mode = args.value(flag);
    else if (flag == "--workers") o.workers = int_value(args.value(flag), flag, 1);
    else if (flag == "--threads") o.threads = int_value(args.value(flag), flag, 1);
    else if (flag == "--max-workers") o.max_workers = int_value(args.value(flag), flag, 1);
    else if (flag == "--max-explore") o.explore_fraction = double_value(args.value(flag), flag, 0.0, 1.0);
    else if (flag == "--patience") o.patience = double_value(args.value(flag), flag, 0.0, 1e6);
    else if (flag == "--timeout") o.timeout_s = double_value(args.value(flag), flag, 0.0, 1e9);
    else if (flag == "--log-dir") o.log_dir = args.value(flag);
    else if (flag == "--report") o.report = args.value(flag);
    else if (flag == "--name") o.name = args.value(flag);
    else if (flag == "--explore") o.explore = true;
    else if (flag == "--no-predict") o.predict = false;
    else if (flag == "--no-pressure") o.pressure = false;
    else if (flag == "--no-cgroup") o.cgroup = false;
    else if (flag == "--job-memory") o.job_memory_kb = size_kb_value(args.value(flag), flag);
    else if (flag == "--dry-run") o.dry_run = true;
    else if (flag == "--no-learn") o.learn = false;
    else if (flag == "--no-perf") o.perf = false;
    else if (flag == "--pin") o.pin = pin_value(args.value(flag));
    else if (flag == "--app") o.app = args.value(flag);
    else {
      throw Error("sweep: unknown option '" + flag + "'");
    }
  }
  if (o.jobs_path.empty()) throw Error("sweep: --jobs FILE is required");
  if (o.mode != "adaptive" && o.mode != "grid" && o.mode != "fixed") {
    throw Error("--mode must be adaptive, grid or fixed");
  }
  if (o.mode != "fixed" && (o.workers > 0 || o.threads > 0)) {
    throw Error("--workers and --threads apply to --mode fixed (use --max-workers to cap the other modes)");
  }
  if (o.log_dir == "none") o.log_dir.clear();
  return o;
}

std::string wave_line(std::string_view phase, const WaveStats& s) {
  std::string line = std::format("  {:<11} {:>6}  {:>4} jobs  {:>8}  {:>8.1f} jobs/min", phase, s.cfg.str(),
                                 s.completed(), human_duration(s.wall_s), s.throughput() * 60.0);
  if (s.abandoned) line += std::format("  abandoned, {} jobs put back", s.unfinished.size());
  if (s.stopped_early) line += "  slower than a rival shape, choosing again";
  if (s.failed > 0) line += std::format("  ({} failed)", s.failed);
  if (const auto ipc = s.perf.ipc()) line += std::format("  IPC {:.2f}", *ipc);
  if (const auto mpki = s.perf.mpki()) line += std::format("  MPKI {:.1f}", *mpki);
  if (s.energy_j >= 0 && s.succeeded > 0) {
    line += std::format("  {} per job", human_joules(s.energy_j / static_cast<double>(s.succeeded)));
  }
  return line;
}

// Energy per shape: joules and the jobs they paid for, from the waves that could be measured.
using ShapeEnergy = std::map<ExecConfig, std::pair<double, size_t>>;

// The chosen shape measured both ways (see pin_check_jobs).
struct PinCheck {
  size_t jobs_each = 0;
  double pinned_rate = 0, unpinned_rate = 0;  // jobs per second
  bool pinned_kept = false;
};

struct EnergySummary {
  std::optional<double> joules;  // for the whole sweep
  std::string source, scope;
  size_t jobs = 0;
};

void write_report(const std::string& path, const JobSet& jobs, const Topology& topo, const std::string& mode,
                  const ExecConfig& selected, double total_wall, const std::vector<Arm>& arms,
                  const std::vector<JobResult>& results, const AppReport& apps, const Placement& placement,
                  const EnergySummary& energy, const ShapeEnergy& shape_energy,
                  const std::optional<PinCheck>& pin_check, const std::string& pressure_json) {
  std::ofstream out(path);
  if (!out) throw Error("cannot write report '" + path + "'");
  out << "{\n";
  out << std::format("  \"workload\": \"{}\",\n  \"mode\": \"{}\",\n", json_escape(jobs.name), mode);
  out << std::format("  \"machine\": {{\"signature\": \"{}\", \"model\": \"{}\", \"logical\": {}, \"physical\": {}, "
                     "\"virtualized\": {}}},\n",
                     topo.signature(), json_escape(topo.model_name), topo.logical_count(), topo.physical_count(),
                     topo.virtualized);
  out << "  \"runtimes\": [";
  for (size_t i = 0; i < apps.runtimes.size(); ++i) {
    out << std::format("{}\"{}\"", i ? ", " : "", json_escape(apps.runtimes[i]));
  }
  out << "],\n";
  out << std::format("  \"selected\": {{\"workers\": {}, \"threads\": {}, \"pinned\": {}, \"placement\": \"{}\"}},\n"
                     "  \"wall_s\": {:.3f},\n",
                     selected.workers, selected.threads, placement.confined(), json_escape(placement_text(placement)),
                     total_wall);
  if (pin_check) {
    out << std::format("  \"pin_check\": {{\"jobs_each\": {}, \"pinned_jobs_per_s\": {:.5f}, "
                       "\"unpinned_jobs_per_s\": {:.5f}, \"kept\": \"{}\"}},\n",
                       pin_check->jobs_each, pin_check->pinned_rate, pin_check->unpinned_rate,
                       pin_check->pinned_kept ? "pinned" : "unpinned");
  } else {
    out << "  \"pin_check\": null,\n";
  }
  out << "  \"pressure\": " << pressure_json << ",\n";
  if (energy.joules) {
    out << std::format("  \"energy\": {{\"joules\": {:.1f}, \"watts\": {:.2f}, \"joules_per_job\": {:.2f}, "
                       "\"source\": \"{}\", \"scope\": \"{}\"}},\n",
                       *energy.joules, total_wall > 0 ? *energy.joules / total_wall : 0.0,
                       energy.jobs > 0 ? *energy.joules / static_cast<double>(energy.jobs) : 0.0, energy.source,
                       json_escape(energy.scope));
  } else {
    out << "  \"energy\": null,\n";
  }
  out << "  \"explored\": [";
  for (size_t i = 0; i < arms.size(); ++i) {
    const auto& a = arms[i];
    out << std::format("{}\n    {{\"workers\": {}, \"threads\": {}, \"jobs\": {}, \"wall_s\": {:.3f}, "
                       "\"jobs_per_s\": {:.5f}, \"note\": \"{}\"",
                       i ? "," : "", a.cfg.workers, a.cfg.threads, a.jobs, a.wall_s, a.throughput(),
                       json_escape(a.note));
    if (const auto e = shape_energy.find(a.cfg); e != shape_energy.end() && e->second.second > 0) {
      out << std::format(", \"joules_per_job\": {:.2f}", e->second.first / static_cast<double>(e->second.second));
    }
    out << "}";
  }
  out << "\n  ],\n  \"jobs\": [";
  for (size_t i = 0; i < results.size(); ++i) {
    const auto& r = results[i];
    const auto& st = r.status;
    out << std::format("{}\n    {{\"index\": {}, \"cmd\": \"{}\", \"phase\": \"{}\", \"workers\": {}, \"threads\": {}, "
                       "\"ok\": {}, \"exit_code\": {}, \"signal\": {}, \"timed_out\": {}, \"elapsed_s\": {:.4f}, "
                       "\"user_s\": {:.4f}, \"sys_s\": {:.4f}, \"max_rss_kb\": {}, \"voluntary_cs\": {}, "
                       "\"involuntary_cs\": {}",
                       i ? "," : "", r.job, json_escape(jobs.jobs[r.job].display), json_escape(r.phase),
                       r.cfg.workers, r.cfg.threads, r.ok(), st.exit_code, st.term_signal, r.timed_out, st.elapsed_s,
                       st.user_s, st.sys_s, st.max_rss_kb, st.voluntary_cs, st.involuntary_cs);
    if (r.over_memory) out << ", \"over_memory\": true";
    if (!r.error.empty()) out << std::format(", \"error\": \"{}\"", json_escape(r.error));
    if (const auto v = st.perf.get(Counter::Cycles)) out << std::format(", \"cycles\": {}", *v);
    if (const auto v = st.perf.get(Counter::Instructions)) out << std::format(", \"instructions\": {}", *v);
    if (const auto v = st.perf.get(Counter::CacheMisses)) out << std::format(", \"cache_misses\": {}", *v);
    if (const auto v = st.perf.get(Counter::BranchMisses)) out << std::format(", \"branch_misses\": {}", *v);
    out << "}";
  }
  out << "\n  ]\n}\n";
}

int cmd_sweep(Args& args) {
  SweepOptions o = parse_sweep(args);
  // First of all, since it may mean starting again; and declared before the executor, so
  // that it outlives it.
  std::unique_ptr<SweepCgroup> cgroup;
  if (o.cgroup && !o.dry_run) cgroup = sweep_cgroup();
  if (o.job_memory_kb > 0 && !o.dry_run && !(cgroup && cgroup->accounts_memory())) {
    throw Error(!o.cgroup ? "--job-memory needs a control group for each job, so it cannot be used with --no-cgroup"
                          : "--job-memory needs a control group for each job, and this sweep cannot have them here "
                            "(the Cgroups line of `corepilot info` says why)");
  }
  const Topology topo = load_topology(!o.dry_run);
  JobSet jobs = load_jobs(o.jobs_path);
  if (!o.name.empty()) jobs.name = o.name;
  const size_t n = jobs.jobs.size();
  if (n == 0) throw Error(o.jobs_path + ": no jobs to run");

  const ProfileStore store;
  const std::string machine = topo.signature();
  const int logical = topo.logical_count(), physical = topo.physical_count();
  const int job_cap = static_cast<int>(std::min<size_t>(n, 1'000'000));

  const AppReport apps = resolve_apps(o.app, [&] { return detect_jobs(jobs); });
  ShapeSpace space = shape_space(topo);
  space.single_threaded = apps.single_threaded;

  // Candidate shapes.
  std::vector<ExecConfig> candidates;
  std::string plan;
  if (o.mode == "fixed") {
    int workers = std::min(o.workers > 0 ? o.workers : topo.cpu_budget(), job_cap);
    if (o.max_workers > 0) workers = std::min(workers, o.max_workers);
    candidates = {ExecConfig{workers, o.threads > 0 ? o.threads : 1}};
    plan = "fixed shape " + candidates.front().str();
  } else {
    candidates = candidate_configs(space, n);
    if (o.mode == "adaptive" && !o.explore) {
      // Warm start: re-check only the best few shapes seen for this workload before.
      auto history = store.summarize("sweep", jobs.name, machine);
      std::erase_if(history, [](const ProfileSummary& s) { return s.jobs == 0; });
      if (history.size() >= 2) {
        std::sort(history.begin(), history.end(),
                  [](const ProfileSummary& a, const ProfileSummary& b) { return a.throughput() > b.throughput(); });
        candidates.clear();
        for (size_t i = 0; i < history.size() && candidates.size() < 3; ++i) {
          ExecConfig c = history[i].cfg;
          c.workers = std::min(c.workers, job_cap);
          if (space.single_threaded) c.threads = 1;
          if (std::find(candidates.begin(), candidates.end(), c) == candidates.end()) candidates.push_back(c);
        }
        plan = std::format("warm start from {} stored shapes; ", history.size());
      }
    }
    if (o.max_workers > 0) {
      std::erase_if(candidates, [&](const ExecConfig& c) { return c.workers > o.max_workers; });
      if (candidates.empty()) candidates = {ExecConfig{std::min(o.max_workers, job_cap), 1}};
    }
  }

  SuccessiveHalving::Params params;
  params.total_jobs = n;
  params.explore_fraction = o.explore_fraction;
  params.max_rounds = o.mode == "grid" ? 1 : 8;
  params.predict = o.predict;
  SuccessiveHalving search(candidates, params);

  if (o.mode != "fixed") {
    std::vector<ExecConfig> tried;
    for (const auto& arm : search.arms()) tried.push_back(arm.cfg);
    if (search.exploring()) {
      plan += std::format("comparing {} (workers x threads), using at most {} of {} jobs to explore",
                          config_list(tried), search.budget(), n);
    } else {
      plan += std::format("too few jobs to compare shapes; using {}", search.best().str());
    }
  }

  std::cout << std::format("corepilot sweep '{}': {} jobs, {} logical / {} physical CPUs, mode {}\n", jobs.name, n,
                           logical, physical, o.mode);
  if (topo.cpu_quota > 0 && topo.cpu_budget() < logical) {
    std::cout << std::format("cgroup quota: {:.2f} CPUs of time, so at most {} threads are planned\n", topo.cpu_quota,
                             topo.cpu_budget());
  }
  std::cout << workload_text(apps, o.dry_run);
  std::cout << "plan: " << plan << "\n";
  if (cgroup) {
    std::cout << "control groups: each job runs in a group of its own, so it is paused and stopped whole, and "
                 "pressure is read for the jobs alone (--no-cgroup turns this off)\n";
  }
  if (o.job_memory_kb > 0) {
    std::cout << std::format("memory limit: a job that needs more than {} is stopped and counts as failed "
                             "(--job-memory)\n", human_bytes(o.job_memory_kb * 1024));
  }
  // Jobs are left to the kernel until confining them was measured to be faster, which a fixed
  // sweep never does. Only jobs that go by the CPUs they may use are confined from the start.
  if (const bool only_way = needs_confining(apps); o.pin == PinMode::Auto && (only_way || o.mode != "fixed")) {
    // Measured once, before any job starts; it holds for the whole sweep.
    if (const auto load = other_load(topo); load && load->busy) {
      if (o.dry_run) {
        std::cout << "note: " << load->text()
                  << " right now; a sweep started now would not pin its jobs (--pin on pins them anyway)\n";
      } else {
        o.pin = PinMode::Off;
        std::cout << "not pinning: " << load->text()
                  << ", and pinned jobs cannot move out of their way (--pin on pins them anyway)\n";
      }
    }
    if (only_way && o.pin == PinMode::Auto) {
      o.pin = PinMode::On;
      std::cout << "pinning: these jobs start a thread for every CPU they may use, and nothing else can tell them "
                   "how many to start (--pin off leaves them alone)\n";
    }
  }
  if (o.dry_run) {
    const bool tried = o.pin == PinMode::Auto && o.mode != "fixed";
    std::cout << (tried ? "placement of each shape when pinned (tried at the chosen one, and kept if it is faster):\n"
                        : "placement of each shape:\n");
    for (const auto& arm : search.arms()) {
      const Placement p = resolve_placement(topo, arm.cfg, tried ? PinMode::On : o.pin);
      std::cout << std::format("  {:>6}  {}\n", arm.cfg.str(), placement_text(p));
    }
    const ExecConfig example = search.arms().front().cfg;
    const Placement p = resolve_placement(topo, example, o.pin);
    EnvContext ctx;
    ctx.cfg = example;
    ctx.confined = p.confined();
    ctx.oversubscribed = p.oversubscribed;
    ctx.virtualized = topo.virtualized;
    JobSet no_user_env = jobs;
    no_user_env.env.clear();
    std::cout << std::format("set for each job at {}:\n", example.str())
              << env_text(job_environment(no_user_env, apps, ctx));
    return 0;
  }

  ExecOptions eopts;
  eopts.pin = o.pin;
  eopts.apps = apps;
  eopts.timeout_s = o.timeout_s;
  eopts.log_dir = o.log_dir;
  eopts.perf = o.perf;
  eopts.heed_memory_pressure = o.pressure;
  eopts.cgroup = cgroup.get();
  eopts.job_memory_limit_kb = o.job_memory_kb;
  // What was free before any job ran. Once a job's size is known, no more are started at
  // once than fit in it; the search drops shapes that would not fit whatever the flag says.
  const uint64_t mem_free_kb = topo.memory_headroom_bytes() / 1024;
  eopts.memory_free_kb = mem_free_kb;
  eopts.fit_to_memory = o.pressure;
  int announced_fit = 0;
  // A sweep that has run before starts from the size its jobs had then.
  const long remembered_kb = o.explore ? 0 : store.recent_job_kb("sweep", jobs.name);
  eopts.expected_job_kb = remembered_kb;
  if (const int fits = jobs_that_fit(mem_free_kb, remembered_kb); fits > 0) {
    int most = 0;
    for (const auto& arm : search.arms()) most = std::max(most, arm.cfg.workers);
    if (fits < most) {
      std::cout << std::format("memory: a typical job of this sweep used {} the last time and {} is free: {} job{} at once "
                               "would fit\n",
                               human_bytes(static_cast<uint64_t>(remembered_kb) * 1024), human_bytes(mem_free_kb * 1024),
                               fits, fits == 1 ? "" : "s");
      search.set_aside_above(fits, std::format("dropped: needs more than 85% of the {} that is free, at {} per "
                                               "job the last time",
                                               human_bytes(mem_free_kb * 1024),
                                               human_bytes(static_cast<uint64_t>(remembered_kb) * 1024)));
    }
  }
  EnergyMeter meter = EnergyMeter::open();
  if (meter.available()) eopts.energy = &meter;
  ShapeEnergy shape_energy;
  Executor exec(topo, jobs, eopts);
  exec.set_total(n);

  std::deque<size_t> pending(n);
  std::iota(pending.begin(), pending.end(), size_t{0});
  size_t succeeded = 0, failed = 0;
  bool aborted = false;
  const double start = monotonic_seconds();
  const PressureTotals pressure_start = read_pressure_totals(exec.pressure_source());
  meter.sample_at(start);

  const auto run = [&](ExecConfig cfg, size_t count, const std::string& phase, const WaveOptions& wave) {
    count = std::min(count, pending.size());
    const auto batch_end = pending.begin() + static_cast<std::ptrdiff_t>(count);
    const std::vector<size_t> batch(pending.begin(), batch_end);
    pending.erase(pending.begin(), batch_end);
    const WaveStats s = exec.run_wave(cfg, batch, phase, wave);
    pending.insert(pending.begin(), s.unfinished.begin(), s.unfinished.end());
    succeeded += s.succeeded;
    failed += s.failed;
    if (s.energy_j >= 0 && s.succeeded > 0) {
      shape_energy[cfg].first += s.energy_j;
      shape_energy[cfg].second += s.succeeded;
    }
    exec.clear_status();
    std::cout << wave_line(phase, s) << std::endl;
    if (s.fewest_at_once > 0) {
      // Tasks were stalled waiting for memory, and the wave ran fewer jobs at once to let
      // it pass. Shapes with more jobs at once than it settled on are out of the running.
      const std::string paused =
          s.paused > 0 ? std::format(", pausing running jobs {} time{} until there was room", s.paused,
                                     s.paused == 1 ? "" : "s")
                       : "";
      std::cout << std::format("memory pressure: some task was stalled waiting for memory up to {:.0f}% of the time; "
                               "jobs at once lowered from {} to {}{} (--no-pressure keeps them)\n",
                               s.memory_stall * 100.0, cfg.workers, s.fewest_at_once, paused);
      search.prune_workers_above(s.fewest_at_once,
                                 std::format("dropped: memory pressure with more than {} job{} at once",
                                             s.fewest_at_once, s.fewest_at_once == 1 ? "" : "s"));
    }
    if (s.paused_for_use > 0) {
      std::cout << std::format("memory: the running jobs came to hold more than 85% of the {} that was free; the "
                               "newest were paused {} time{} until there was room (--no-pressure keeps them)\n",
                               human_bytes(mem_free_kb * 1024), s.paused_for_use, s.paused_for_use == 1 ? "" : "s");
    }
    if (s.memory_fit > 0 && s.memory_fit != announced_fit) {
      announced_fit = s.memory_fit;
      std::cout << std::format("memory: a typical job used {}, the largest {}, and {} was free when the sweep started: "
                               "as few as {} job{} at once, so that they fit (--no-pressure starts them all)\n",
                               human_bytes(static_cast<uint64_t>(exec.typical_job_kb()) * 1024),
                               human_bytes(static_cast<uint64_t>(exec.largest_job_kb()) * 1024),
                               human_bytes(mem_free_kb * 1024), s.memory_fit, s.memory_fit == 1 ? "" : "s");
    }
    if (o.learn && s.succeeded > 0 && !exec.interrupted()) {
      remember(store, ProfileRecord{"sweep", jobs.name, machine, cfg, s.succeeded, s.wall_s,
                                    static_cast<long long>(std::time(nullptr)), exec.typical_job_kb()});
    }
    // Nothing has worked yet after several attempts: the command itself is probably broken.
    if (succeeded == 0 && failed >= std::min<size_t>(3, n)) aborted = true;
    return s;
  };

  // Shapes set aside because the jobs looked too big for them come back when the usual size
  // says that they fit: the first jobs of a sweep need not be like the others.
  const auto bring_back = [&] {
    const int fits = exec.memory_fit();
    if (fits <= 0 || search.bring_back(fits) == 0) return false;
    std::cout << std::format("memory: a typical job now used {}: shapes with up to {} jobs at once are back in the "
                             "running\n", human_bytes(static_cast<uint64_t>(exec.typical_job_kb()) * 1024), fits);
    return true;
  };

  double best_rate = 0;  // jobs per second of the fastest shape measured so far
  const auto explore = [&] {
    while (!aborted && !exec.interrupted() && !pending.empty()) {
      const auto trial = search.next();
      if (!trial) break;
      const size_t count = std::min(trial->jobs, pending.size());
      // A trial that has already taken `patience` times as long as the best shape would
      // need for the same jobs cannot win. Cut it short and put its jobs back in the queue.
      WaveOptions wave;
      if (o.patience > 0 && best_rate > 0) {
        wave.give_up_after_s = std::max(1.0, o.patience * static_cast<double>(count) / best_rate);
      }
      const WaveStats s = run(trial->cfg, count, std::format("explore r{}", trial->round), wave);
      search.report(trial->cfg, s.completed(), s.succeeded, s.wall_s);
      if (s.abandoned) {
        search.drop(trial->cfg, std::format("abandoned: over {:g}x slower than the best so far", o.patience));
      } else {
        best_rate = std::max(best_rate, s.throughput());
      }
      if (const int fits = exec.memory_fit(); fits > 0) {
        // Keep the jobs running at once inside 85% of the memory that was free, judged by
        // a typical job so far.
        search.set_aside_above(fits,
                               std::format("dropped: needs more than 85% of the {} that was free, at {} per job",
                                           human_bytes(mem_free_kb * 1024),
                                           human_bytes(static_cast<uint64_t>(exec.typical_job_kb()) * 1024)));
        bring_back();
      }
    }
  };
  explore();

  // Run everything that is left at the best shape, but keep checking it. A trial of a few
  // jobs can be lucky; once the chosen shape has finished three waves of jobs, its rate in
  // this phase is solid, and if that is clearly below what a rival measured, the rival
  // gets its turn. A rival known only from a short trial has to look much better (its
  // own number may be the lucky one) than a rival that has run for a while. Only jobs
  // not yet started move over, so no work is lost.
  ExecConfig selected = search.best();

  // Whether confining jobs to chosen CPUs pays is measured too, at the chosen shape: some
  // jobs left to the kernel, then as many confined, one batch straight after the other so
  // that both run on a machine in the same state. They are confined from then on only if
  // that was clearly faster. Fixed mode measures nothing, and --pin on or off, or a busy
  // machine, has settled the matter already.
  //
  // Two batches of the same jobs easily differ by a tenth by chance, so confining has to win
  // twice, the second time with the order turned round. Losing once settles it.
  std::optional<PinCheck> pin_check;
  const auto check_pinning = [&] {
    if (o.pin != PinMode::Auto || o.mode == "fixed" || resolve_placement(topo, selected, PinMode::On).oversubscribed) return;
    const size_t each = pin_check_jobs(pending.size(), selected.workers);
    if (each == 0) return;
    // (A wave held up by memory pressure says nothing about pinning.)
    const auto measure = [&](PinMode pin) -> std::optional<WaveStats> {
      if (aborted || exec.interrupted()) return std::nullopt;
      WaveOptions wave;
      if (o.patience > 0 && best_rate > 0) {
        wave.give_up_after_s = std::max(1.0, o.patience * static_cast<double>(each) / best_rate);
      }
      exec.set_pin(pin);
      const WaveStats s = run(selected, each, pin == PinMode::On ? "pinned" : "unpinned", wave);
      exec.set_pin(PinMode::Auto);
      if (s.abandoned || s.failed > 0 || s.succeeded != each || s.fewest_at_once != 0 || s.paused_for_use != 0) return std::nullopt;
      return s;
    };
    int won = 0;
    PinCheck check;
    double pinned_s = 0, unpinned_s = 0;
    for (const bool pinned_first : {false, true}) {
      const auto first = measure(pinned_first ? PinMode::On : PinMode::Auto);
      if (!first) break;
      const auto second = measure(pinned_first ? PinMode::Auto : PinMode::On);
      if (!second) break;
      const WaveStats& held = pinned_first ? *first : *second;
      const WaveStats& loose = pinned_first ? *second : *first;
      check.jobs_each += each;
      pinned_s += held.wall_s;
      unpinned_s += loose.wall_s;
      if (!pinned_is_faster(held.throughput(), loose.throughput())) break;
      ++won;
    }
    if (check.jobs_each == 0 || pinned_s <= 0 || unpinned_s <= 0) return;
    check.pinned_rate = static_cast<double>(check.jobs_each) / pinned_s;
    check.unpinned_rate = static_cast<double>(check.jobs_each) / unpinned_s;
    check.pinned_kept = won == 2;
    pin_check = check;
    if (check.pinned_kept) {
      o.pin = PinMode::On;
      exec.set_pin(PinMode::On);
    }
    std::cout << std::format("pinning check at {}: {:.1f} jobs/min pinned, {:.1f} unpinned: {}\n", selected.str(),
                             check.pinned_rate * 60.0, check.unpinned_rate * 60.0,
                             won == 2   ? "the rest are pinned"
                             : won == 1 ? "jobs stay unpinned (pinned was faster once, but not twice)"
                                        : "jobs stay unpinned");
  };
  check_pinning();
  // What was found about pinning holds for the shape it was measured at.
  const auto forget_pinning = [&] {
    pin_check.reset();
    o.pin = PinMode::Auto;
    exec.set_pin(PinMode::Auto);
  };

  WaveStats exploit;
  int switches = 0;
  size_t evidence_waves = 3;
  const int max_switches = 2 * static_cast<int>(search.arms().size());
  while (!aborted && !exec.interrupted() && !pending.empty()) {
    if (bring_back()) {
      // Compare again, now that more shapes can be.
      explore();
      if (const ExecConfig next = search.best(); next != selected) {
        if (pin_check) forget_pinning();
        selected = next;
        check_pinning();
      }
      continue;
    }
    const Arm* rival = switches < max_switches ? search.rival(selected) : nullptr;
    WaveOptions wave;
    // While shapes are set aside, a finished job may show that one of them fits. It is worth
    // stopping for if there is still work for several waves of it.
    const int waiting = search.fewest_set_aside();
    const size_t left = pending.size();
    const double threshold = rival ? (rival->solid() ? 0.85 : 0.6) * rival->throughput() : 0.0;
    const size_t enough = std::max<size_t>(evidence_waves * static_cast<size_t>(selected.workers), 6);
    if (rival || waiting > 0) {
      wave.stop_early = [&exec, threshold, enough, waiting, left](const WaveStats& s, double elapsed_s) {
        if (waiting > 0 && exec.memory_fit() >= waiting && left - s.launched >= 4 * static_cast<size_t>(waiting)) {
          return true;
        }
        return s.succeeded >= enough && elapsed_s > 0 && static_cast<double>(s.succeeded) / elapsed_s < threshold;
      };
    }
    exploit = run(selected, pending.size(), "run", wave);
    if (!exploit.stopped_early) break;
    if (exploit.succeeded >= enough) search.replace(selected, exploit.succeeded, exploit.wall_s);
    if (waiting > 0 && exec.memory_fit() >= waiting) continue;
    const ExecConfig next = search.best();
    // The dip did not last: over the whole wave this shape still leads. Ask for twice
    // the evidence before interrupting it again.
    if (next == selected) evidence_waves *= 2;
    else if (pin_check && pin_check->pinned_kept) forget_pinning();
    selected = next;
    ++switches;
  }

  const double finish = monotonic_seconds();
  const double total_wall = finish - start;
  meter.sample_at(finish);
  exec.clear_status();

  // Summary.
  std::cout << "\n";
  if (search.arms().size() > 1) {
    std::cout << "shapes measured (workers x threads):\n";
    for (const auto& arm : search.arms()) {
      std::string status = arm.cfg == selected ? "selected" : arm.note;
      if (status.empty()) status = arm.waves == 0 ? "not measured" : "kept to the end, slower";
      std::string energy;
      if (const auto e = shape_energy.find(arm.cfg); e != shape_energy.end() && e->second.second > 0) {
        energy = std::format("  {:>8} per job", human_joules(e->second.first / static_cast<double>(e->second.second)));
      }
      std::cout << std::format("  {:>6}  {:>4} jobs  {:>8}  {:>8.1f} jobs/min{}  {}\n", arm.cfg.str(), arm.jobs,
                               human_duration(arm.wall_s), arm.throughput() * 60.0, energy, status);
    }
  }
  if (search.skipped_by_prediction() > 0) {
    std::cout << "skipped shapes were not measured: they could not have caught up (--no-predict measures every shape)\n";
  }
  std::cout << std::format("selected {}: {} concurrent job{}, {} thread{} each\n", selected.str(), selected.workers,
                           selected.workers == 1 ? "" : "s", selected.threads, selected.threads == 1 ? "" : "s");
  const Placement final_placement = resolve_placement(topo, selected, o.pin);
  std::cout << "placement: " << placement_text(final_placement) << "\n";
  std::cout << std::format("finished {} of {} jobs in {} ({} ok, {} failed)\n", exec.results().size(), n,
                           human_duration(total_wall), succeeded, failed);
  EnergySummary energy;
  energy.jobs = succeeded;
  if (meter.available()) {
    energy.joules = meter.joules_between(start, finish);
    energy.source = meter.source() == EnergyMeter::Source::Rapl ? "rapl" : "battery";
    energy.scope = meter.scope();
    std::cout << "energy: " << energy_text(meter, start, finish, succeeded) << "\n";
  }

  // How much of the sweep some task spent stalled, by resource (the jobs' own where they have
  // control groups, else the whole machine's).
  std::string pressure_json = "null";
  if (const PressureTotals pressure_end = read_pressure_totals(exec.pressure_source()); pressure_end.any()) {
    const auto cpu = stalled_share(pressure_start.cpu_us, pressure_end.cpu_us, total_wall);
    const auto memory = stalled_share(pressure_start.memory_us, pressure_end.memory_us, total_wall);
    const auto io = stalled_share(pressure_start.io_us, pressure_end.io_us, total_wall);
    const auto pct = [](const std::optional<double>& s) { return s ? std::format("{:.0f}%", *s * 100.0) : "unknown"; };
    const auto num = [](const std::optional<double>& s) { return s ? std::format("{:.4f}", *s) : "null"; };
    std::cout << std::format("pressure: some task waited for a CPU {} of the time, for memory {}, for disk {}\n",
                             pct(cpu), pct(memory), pct(io));
    pressure_json = std::format("{{\"cpu\": {}, \"memory\": {}, \"io\": {}}}", num(cpu), num(memory), num(io));
  }

  // What the measurements imply for the whole sweep, at the slowest and the selected shape.
  if (search.arms().size() > 1 && exploit.succeeded > 0 && exploit.throughput() > 0) {
    double slowest = 0;
    ExecConfig slowest_cfg;
    for (const auto& arm : search.arms()) {
      if (arm.jobs > 0 && (slowest == 0 || arm.throughput() < slowest)) {
        slowest = arm.throughput();
        slowest_cfg = arm.cfg;
      }
    }
    if (slowest > 0 && slowest_cfg != selected) {
      std::cout << std::format("at the measured rates, all {} jobs would take about {} at {} and {} at {}\n", n,
                               human_duration(static_cast<double>(n) / slowest), slowest_cfg.str(),
                               human_duration(static_cast<double>(n) / exploit.throughput()), selected.str());
    }
  }

  if (failed > 0) {
    std::cout << "failed jobs:";
    size_t shown = 0;
    for (const auto& r : exec.results()) {
      if (r.ok()) continue;
      if (++shown > 10) {
        std::cout << " ...";
        break;
      }
      std::cout << " " << r.job;
    }
    std::cout << "\n";
    for (const auto& r : exec.results()) {
      if (!r.error.empty()) {
        std::cout << "  first start error: " << r.error << "\n";
        break;
      }
    }
    size_t over_memory = 0;
    for (const auto& r : exec.results()) over_memory += r.over_memory ? 1 : 0;
    if (over_memory > 0) {
      std::cout << std::format("  {} of them needed more than the {} a job may use (--job-memory) and {} stopped:",
                               over_memory, human_bytes(o.job_memory_kb * 1024), over_memory == 1 ? "was" : "were");
      size_t listed = 0;
      for (const auto& r : exec.results()) {
        if (!r.over_memory) continue;
        if (++listed > 10) {
          std::cout << " ...";
          break;
        }
        std::cout << " " << r.job;
      }
      std::cout << "\n";
    }
    if (!o.log_dir.empty()) std::cout << std::format("job output is in {}/job-NNNN.log\n", o.log_dir);
  }
  if (aborted) std::cout << "stopped early: no job has succeeded, so the remaining jobs were not started\n";
  if (exec.interrupted()) std::cout << "interrupted: remaining jobs were not started\n";

  if (!o.report.empty()) {
    write_report(o.report, jobs, topo, o.mode, selected, total_wall, search.arms(), exec.results(), apps,
                 final_placement, energy, shape_energy, pin_check, pressure_json);
    std::cout << "report written to " << o.report << "\n";
  }

  if (exec.interrupted()) return 130;
  return failed > 0 || aborted ? 1 : 0;
}

// ---------------------------------------------------------------- detect

int cmd_detect(Args& args) {
  std::string jobs_path, shape_opt;
  PinMode pin = PinMode::Auto;
  std::vector<std::string> command;
  while (!args.empty()) {
    const std::string flag = args.pop();
    if (flag == "--") command = args.rest();
    else if (flag == "--jobs") jobs_path = args.value(flag);
    else if (flag == "--shape") shape_opt = args.value(flag);
    else if (flag == "--pin") pin = pin_value(args.value(flag));
    else if (!flag.starts_with("-")) {
      command = args.rest();
      command.insert(command.begin(), flag);
    } else {
      throw Error("detect: unknown option '" + flag + "'");
    }
  }
  if (jobs_path.empty() == command.empty()) throw Error("detect: give either --jobs FILE or a command after --");

  const Topology topo = load_topology(false);
  JobSet jobs;
  if (!jobs_path.empty()) jobs = load_jobs(jobs_path);
  const AppReport apps = jobs_path.empty() ? detect_command(command, "", {}) : detect_jobs(jobs);
  std::cout << workload_text(apps, true);

  ShapeSpace space = shape_space(topo);
  space.single_threaded = apps.single_threaded;
  const auto candidates = candidate_configs(space, jobs_path.empty() ? 1'000'000 : std::max<size_t>(jobs.jobs.size(), 1));
  ExecConfig shape = candidates.front();
  if (!shape_opt.empty()) {
    const auto x = shape_opt.find('x');
    const auto w = x == std::string::npos ? std::nullopt : parse_int(shape_opt.substr(0, x));
    const auto t = x == std::string::npos ? std::nullopt : parse_int(shape_opt.substr(x + 1));
    if (!w || !t || *w < 1 || *t < 1) throw Error("--shape must look like 4x2 (workers x threads)");
    shape = ExecConfig{static_cast<int>(*w), static_cast<int>(*t)};
  }
  std::cout << "shapes a sweep would compare: " << config_list(candidates) << "\n";

  const bool only_way = pin == PinMode::Auto && needs_confining(apps);
  const Placement p = resolve_placement(topo, shape, only_way ? PinMode::On : pin);
  EnvContext ctx;
  ctx.cfg = shape;
  ctx.confined = p.confined();
  ctx.oversubscribed = p.oversubscribed;
  ctx.virtualized = topo.virtualized;
  jobs.env.clear();
  std::cout << std::format("at {} ({} job{} at once, {} thread{} each):\n", shape.str(), shape.workers,
                           shape.workers == 1 ? "" : "s", shape.threads, shape.threads == 1 ? "" : "s");
  std::cout << "  placement: " << placement_text(p) << "\n";
  // Left to the kernel for now, but a sweep may find that confining the jobs is faster.
  const bool tried = pin == PinMode::Auto && !p.confined() && !p.oversubscribed;
  const Placement planned = tried ? resolve_placement(topo, shape, PinMode::On) : p;
  if (tried) {
    std::cout << "  placement when pinned (a sweep with enough jobs tries it; --pin on always does it): "
              << planned.summary << "\n";
  }
  for (size_t w = 0; w < planned.cpus.size() && w < 8; ++w) {
    std::cout << std::format("    job slot {}: CPUs {}\n", w, format_cpu_list(planned.cpus[w]));
  }
  if (planned.cpus.size() > 8) std::cout << std::format("    ... and {} more\n", planned.cpus.size() - 8);
  if (pin == PinMode::Auto && planned.confined()) {
    if (const auto load = other_load(topo); load && load->busy) {
      std::cout << "    note: " << load->text()
                << " right now; jobs started now would not be pinned (--pin on pins them anyway)\n";
    }
  }
  std::cout << "  set for each job:\n" << env_text(job_environment(jobs, apps, ctx));
  return 0;
}

// ---------------------------------------------------------------- profiles

int cmd_profiles(Args& args) {
  if (!args.empty()) throw Error("profiles takes no options");
  const ProfileStore store;
  const auto records = store.all();
  std::cout << std::format("{} ({} measurements)\n", store.path(), records.size());

  // Distinct (kind, workload, machine) groups, in first-seen order.
  struct Key {
    std::string kind, workload, machine;
    bool operator==(const Key&) const = default;
  };
  std::vector<Key> keys;
  for (const auto& r : records) {
    const Key k{r.kind, r.workload, r.machine};
    if (std::find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(k);
  }

  for (const auto& k : keys) {
    std::cout << std::format("\n{} '{}' on machine {}\n", k.kind, k.workload, k.machine);
    auto summaries = store.summarize(k.kind, k.workload, k.machine);
    if (k.kind == "run") {
      std::sort(summaries.begin(), summaries.end(), [](const ProfileSummary& a, const ProfileSummary& b) {
        return a.mean_wall_per_job() < b.mean_wall_per_job();
      });
      for (const auto& s : summaries) {
        std::cout << std::format("  {:>3} threads  {:>8} average over {} run{}\n", s.cfg.threads,
                                 human_duration(s.mean_wall_per_job()), s.jobs, s.jobs == 1 ? "" : "s");
      }
    } else {
      std::sort(summaries.begin(), summaries.end(),
                [](const ProfileSummary& a, const ProfileSummary& b) { return a.throughput() > b.throughput(); });
      for (const auto& s : summaries) {
        std::cout << std::format("  {:>6}  {:>8.1f} jobs/min over {} jobs\n", s.cfg.str(), s.throughput() * 60.0,
                                 s.jobs);
      }
    }
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  g_command_line.assign(argv, argv + argc);
  Args args;
  for (int i = 1; i < argc; ++i) args.v.emplace_back(argv[i]);
  try {
    if (args.empty()) {
      std::fputs(kUsage, stderr);
      return 2;
    }
    const std::string command = args.pop();
    if (command == "help" || command == "--help" || command == "-h") {
      std::fputs(kUsage, stdout);
      return 0;
    }
    if (command == "--version" || command == "version") {
      std::cout << "corepilot " << kVersion << "\n";
      return 0;
    }
    if (command == "info") return cmd_info(args);
    if (command == "run") return cmd_run(args);
    if (command == "sweep") return cmd_sweep(args);
    if (command == "detect") return cmd_detect(args);
    if (command == "profiles") return cmd_profiles(args);
    throw Error("unknown command '" + command + "' (try: corepilot help)");
  } catch (const std::exception& e) {
    std::fprintf(stderr, "corepilot: %s\n", e.what());
    return 2;
  }
}
