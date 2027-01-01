// Unit tests. No framework: each TEST registers itself, CHECK records failures.

#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <numeric>
#include <string>
#include <vector>

#include <unistd.h>

#include "apps.hpp"
#include "energy.hpp"
#include "executor.hpp"
#include "jobtree.hpp"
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
namespace fs = std::filesystem;

namespace {

int g_checks = 0, g_failures = 0;

struct TestCase {
  const char* name;
  std::function<void()> fn;
};
std::vector<TestCase>& registry() {
  static std::vector<TestCase> tests;
  return tests;
}
struct Registrar {
  Registrar(const char* name, std::function<void()> fn) { registry().push_back({name, std::move(fn)}); }
};

#define TEST(name)                                         \
  void test_##name();                                      \
  const Registrar registrar_##name(#name, test_##name);    \
  void test_##name()

#define CHECK(cond)                                                                 \
  do {                                                                              \
    ++g_checks;                                                                     \
    if (!(cond)) {                                                                  \
      ++g_failures;                                                                 \
      std::fprintf(stderr, "  %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
    }                                                                               \
  } while (0)

#define CHECK_THROWS(expr)                                                                    \
  do {                                                                                        \
    ++g_checks;                                                                               \
    bool threw = false;                                                                       \
    try {                                                                                     \
      (void)(expr);                                                                           \
    } catch (const Error&) {                                                                  \
      threw = true;                                                                           \
    }                                                                                         \
    if (!threw) {                                                                             \
      ++g_failures;                                                                           \
      std::fprintf(stderr, "  %s:%d: expected %s to throw\n", __FILE__, __LINE__, #expr);     \
    }                                                                                         \
  } while (0)

// A scratch directory removed at the end of the test.
struct TempDir {
  fs::path path;
  TempDir() {
    std::string tmpl = (fs::temp_directory_path() / "corepilot-test-XXXXXX").string();
    if (!mkdtemp(tmpl.data())) throw Error("mkdtemp failed");
    path = tmpl;
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
  void write(const std::string& rel, const std::string& content) const {
    const fs::path file = path / rel;
    fs::create_directories(file.parent_path());
    std::ofstream(file) << content << "\n";
  }
};

// Builds a fake /sys and /proc for one CPU layout.
struct FakeMachine {
  TempDir dir;
  std::vector<int> ids;
  int package = 0;  // socket given to CPUs added from now on

  // Declares a NUMA node.
  void add_node(int node, const std::string& cpus, long mem_kb) {
    const std::string base = "sys/devices/system/node/node" + std::to_string(node);
    dir.write(base + "/cpulist", cpus);
    dir.write(base + "/meminfo", "Node " + std::to_string(node) + " MemTotal:       " + std::to_string(mem_kb) + " kB");
  }

  void add_cpu(int id, const std::string& siblings, const std::string& l2_shared, const std::string& l3_shared,
               long max_freq_khz = 0) {
    const std::string base = "sys/devices/system/cpu/cpu" + std::to_string(id);
    dir.write(base + "/topology/physical_package_id", std::to_string(package));
    dir.write(base + "/topology/core_id", std::to_string(id));
    dir.write(base + "/topology/thread_siblings_list", siblings);
    if (max_freq_khz > 0) dir.write(base + "/cpufreq/cpuinfo_max_freq", std::to_string(max_freq_khz));
    const auto cache = [&](int index, int level, const char* type, const char* size, const std::string& shared) {
      const std::string c = base + "/cache/index" + std::to_string(index);
      dir.write(c + "/level", std::to_string(level));
      dir.write(c + "/type", type);
      dir.write(c + "/size", size);
      dir.write(c + "/shared_cpu_list", shared);
    };
    cache(0, 1, "Data", "48K", siblings);
    cache(1, 1, "Instruction", "32K", siblings);
    cache(2, 2, "Unified", "2048K", l2_shared);
    if (!l3_shared.empty()) cache(3, 3, "Unified", "24576K", l3_shared);  // empty: this CPU has no L3
    ids.push_back(id);
  }

  Topology discover(bool hypervisor = false) {
    dir.write("sys/devices/system/cpu/online", format_cpu_list(ids));
    dir.write("proc/cpuinfo",
              std::string("processor\t: 0\nmodel name\t: Test CPU 9000\nflags\t\t: fpu sse2") +
                  (hypervisor ? " hypervisor" : "") + " avx2\n");
    dir.write("proc/meminfo", "MemTotal:       16000000 kB\nMemFree:  1 kB\nMemAvailable:    8000000 kB");
    TopologyRoots roots;
    roots.sys = (dir.path / "sys").string();
    roots.proc = (dir.path / "proc").string();
    roots.use_process_affinity = false;
    return discover_topology(roots);
  }
};

// 4 performance cores with SMT (CPUs 0-7) and 4 efficiency cores sharing one L2 (CPUs 8-11).
void build_hybrid(FakeMachine& m, bool with_pmu_dirs) {
  for (int core = 0; core < 4; ++core) {
    const std::string pair = std::to_string(2 * core) + "-" + std::to_string(2 * core + 1);
    m.add_cpu(2 * core, pair, pair, "0-11", 5'000'000);
    m.add_cpu(2 * core + 1, pair, pair, "0-11", 5'000'000);
  }
  for (int id = 8; id < 12; ++id) m.add_cpu(id, std::to_string(id), "8-11", "0-11", 3'800'000);
  if (with_pmu_dirs) {
    m.dir.write("sys/devices/cpu_core/cpus", "0-7");
    m.dir.write("sys/devices/cpu_atom/cpus", "8-11");
  }
}

// ------------------------------------------------------------------ util

TEST(cpu_list_round_trip) {
  CHECK((parse_cpu_list("0-3,8,10-11") == std::vector<int>{0, 1, 2, 3, 8, 10, 11}));
  CHECK((parse_cpu_list(" 5 \n") == std::vector<int>{5}));
  CHECK((parse_cpu_list("3,1,1,2") == std::vector<int>{1, 2, 3}));
  CHECK(parse_cpu_list("").empty());
  CHECK(format_cpu_list({0, 1, 2, 3, 8, 10, 11}) == "0-3,8,10-11");
  CHECK(format_cpu_list({7}) == "7");
  CHECK_THROWS(parse_cpu_list("3-1"));
  CHECK_THROWS(parse_cpu_list("a-b"));
}

TEST(sizes_and_durations) {
  CHECK(parse_size("48K") == 48u * 1024);
  CHECK(parse_size("12288K") == 12288ull * 1024);
  CHECK(parse_size("2M") == 2ull * 1024 * 1024);
  CHECK(parse_size("512") == 512u);
  CHECK(!parse_size("lots"));
  CHECK(human_bytes(12288ull * 1024) == "12 MiB");
  CHECK(human_bytes(2560ull * 1024) == "2.5 MiB");
  CHECK(human_duration(3.14159) == "3.14s");
  CHECK(human_duration(192) == "3m12s");
  CHECK(human_duration(3725) == "1h02m");
}

// ------------------------------------------------------------------ json and jobs

TEST(json_values) {
  const Json doc = Json::parse(R"({"a": [1, 2.5, -3e2], "s": "x\n\"q\" é", "t": true, "n": null, "o": {}})");
  CHECK(doc.is(Json::Type::Object));
  const Json* a = doc.find("a");
  CHECK(a && a->items.size() == 3);
  CHECK(a && a->items[1].number == 2.5);
  CHECK(a && a->items[2].number == -300.0);
  CHECK(doc.find("s") && doc.find("s")->string == "x\n\"q\" \xC3\xA9");
  CHECK(doc.find("t") && doc.find("t")->boolean);
  CHECK(doc.find("n") && doc.find("n")->is(Json::Type::Null));
  CHECK(doc.find("missing") == nullptr);
  CHECK(json_escape("a\"b\\c\n") == "a\\\"b\\\\c\\n");
}

TEST(json_errors) {
  CHECK_THROWS(Json::parse("{\"a\": }"));
  CHECK_THROWS(Json::parse("[1, 2"));
  CHECK_THROWS(Json::parse("{} extra"));
  CHECK_THROWS(Json::parse("\"unterminated"));
  CHECK_THROWS(Json::parse(""));
}

TEST(job_file_forms) {
  const JobSet set = parse_jobs(R"({
      "name": "demo", "cwd": "work", "env": {"A": "1", "B": 2}, "thread_env": ["MY_THREADS"],
      "jobs": ["echo one", ["echo", "two", 3], {"cmd": "fit --nthread {threads} --id {index}", "repeat": 3}]
    })",
                                "fallback");
  CHECK(set.name == "demo");
  CHECK(set.cwd == "work");
  CHECK(set.env.size() == 2 && set.env[1].second == "2");
  CHECK(set.jobs.size() == 5);
  CHECK((set.jobs[0].argv == std::vector<std::string>{"/bin/sh", "-c", "echo one"}));
  CHECK((set.jobs[1].argv == std::vector<std::string>{"echo", "two", "3"}));
  const auto argv = materialize_argv(set.jobs[4], 6, 4);
  CHECK(argv[2] == "fit --nthread 6 --id 4");

  EnvContext ctx;
  ctx.cfg = ExecConfig{2, 4};
  bool omp = false, mine = false;
  for (const auto& var : runtime_environment({}, set.thread_env, ctx)) {
    omp = omp || (var.name == "OMP_NUM_THREADS" && var.value == "4");
    mine = mine || (var.name == "MY_THREADS" && var.value == "4");
  }
  CHECK(omp && mine);

  CHECK(parse_jobs(R"(["a", "b"])", "bare").jobs.size() == 2);
  CHECK(parse_jobs(R"(["a"])", "bare").name == "bare");
  CHECK_THROWS(parse_jobs(R"({"jobs": [{"repeat": 2}]})", "x"));
  CHECK_THROWS(parse_jobs(R"({"jobs": [""]})", "x"));
  CHECK_THROWS(parse_jobs(R"({"name": "no jobs"})", "x"));
}

// ------------------------------------------------------------------ topology

TEST(topology_flat_vm) {
  // What WSL2 shows: eight identical CPUs, no SMT, one shared L3, hypervisor flag.
  FakeMachine m;
  for (int id = 0; id < 8; ++id) m.add_cpu(id, std::to_string(id), std::to_string(id), "0-7");
  const Topology t = m.discover(true);
  CHECK(t.model_name == "Test CPU 9000");
  CHECK(t.virtualized);
  CHECK(!t.smt_active);
  CHECK(!t.hybrid);
  CHECK(t.logical_count() == 8);
  CHECK(t.physical_count() == 8);
  CHECK(t.mem_total_bytes == 16000000ull * 1024);
  CHECK(t.mem_available_bytes == 8000000ull * 1024);
  CHECK(t.llc_bytes() == 24576ull * 1024);
  // 8 L1d + 8 L1i + 8 L2 + 1 L3
  CHECK(t.caches.size() == 25);
}

TEST(topology_hybrid_from_pmus) {
  FakeMachine m;
  build_hybrid(m, true);
  const Topology t = m.discover();
  CHECK(!t.virtualized);
  CHECK(t.smt_active);
  CHECK(t.hybrid);
  CHECK(t.logical_count() == 12);
  CHECK(t.physical_count() == 8);
  CHECK(t.count(CoreKind::Performance) == 4);
  CHECK(t.count(CoreKind::Efficiency) == 4);
  // 4 L1d + 4 L1i + 4 L2 on the performance cores, 4 + 4 L1 and one L2 on the efficiency
  // cluster, one L3.
  CHECK(t.caches.size() == 4 + 4 + 4 + 4 + 4 + 1 + 1);
}

TEST(topology_hybrid_from_frequency) {
  FakeMachine m;
  build_hybrid(m, false);
  const Topology t = m.discover();
  CHECK(t.hybrid);
  CHECK(t.kind_source == "cpufreq maximum frequency");
  CHECK(t.count(CoreKind::Performance) == 4);
  CHECK(t.count(CoreKind::Efficiency) == 4);
}

TEST(topology_ignores_small_frequency_gaps) {
  // Turbo "favoured cores" differ by a few percent; that is not a hybrid CPU.
  FakeMachine m;
  for (int id = 0; id < 4; ++id) {
    m.add_cpu(id, std::to_string(id), std::to_string(id), "0-3", id < 2 ? 5'000'000 : 4'800'000);
  }
  CHECK(!m.discover().hybrid);
}

TEST(topology_numa_and_cache_domains) {
  // Two sockets of four cores, each with its own L3 and its own NUMA node.
  FakeMachine m;
  for (int id = 0; id < 8; ++id) {
    m.package = id / 4;
    m.add_cpu(id, std::to_string(id), std::to_string(id), id < 4 ? "0-3" : "4-7");
  }
  m.add_node(0, "0-3", 8000000);
  m.add_node(1, "4-7", 8000000);
  const Topology t = m.discover();
  CHECK(t.nodes.size() == 2);
  CHECK(t.nodes[1].mem_total_bytes == 8000000ull * 1024);
  CHECK(t.llc_domains() == 2);
  CHECK(t.cores[0].llc != t.cores[4].llc);
  CHECK(t.cores[5].node == 1);
  CHECK(t.cores[1].l2 != t.cores[2].l2);
  CHECK(describe(t).find("2 cache domains") != std::string::npos);

  // One whole cache domain per job is among the shapes to try.
  const ShapeSpace space = shape_space(t);
  CHECK((space.thread_counts == std::vector<int>{4}));
}

static bool near(double x, double want) { return x > want - 1e-9 && x < want + 1e-9; }

TEST(rate_ceiling_from_a_job_alone) {
  const Probe probe{{1, 8}, 3.0};  // one job alone on 8 threads took 3 s
  CHECK(near(*rate_ceiling(probe, {1, 4}), 1.0 / 3.0));
  CHECK(near(*rate_ceiling(probe, {2, 4}), 2.0 / 3.0));
  CHECK(near(*rate_ceiling(probe, {8, 1}), 8.0 / 3.0));
  CHECK(near(*rate_ceiling(probe, {1, 8}), 1.0 / 3.0));
  // With more threads than the probe had, a job might be faster: no ceiling.
  CHECK(!rate_ceiling(probe, {1, 16}));
  CHECK(!rate_ceiling(Probe{{1, 8}, 0.0}, {1, 4}));
}

// Runs a search against a machine on which a job is `serial` + `parallel` seconds of work
// (the parallel part spreads over the job's threads) and a core's speed falls in a
// straight line to `full_speed` when all `cpus` are busy. Returns the shapes measured.
static std::vector<ExecConfig> simulate_search(SuccessiveHalving& search, double serial, double parallel, int cpus,
                                               double full_speed) {
  std::vector<ExecConfig> order;
  while (const auto trial = search.next()) {
    order.push_back(trial->cfg);
    const double alone = serial + parallel / trial->cfg.threads;
    const double load = std::min<double>(trial->cfg.workers * (serial + parallel) / alone, cpus);
    const double speed = 1.0 - (1.0 - full_speed) * load / cpus;
    const double waves = static_cast<double>(trial->jobs) / trial->cfg.workers;
    search.report(trial->cfg, trial->jobs, trial->jobs, waves * alone / speed);
  }
  return order;
}

TEST(search_skips_shapes_that_cannot_win) {
  SuccessiveHalving::Params params;
  params.total_jobs = 48;
  const std::vector<ExecConfig> candidates = {{8, 1}, {4, 2}, {2, 4}, {1, 8}, {1, 4}};
  const auto measured = [](const std::vector<ExecConfig>& order, ExecConfig cfg) {
    return std::find(order.begin(), order.end(), cfg) != order.end();
  };
  {
    // Jobs that are mostly serial. One alone on 8 threads takes 5.7 s; eight at once do
    // 0.7 jobs/s. One or two at a time cannot come near that; four at a time might.
    SuccessiveHalving search(candidates, params);
    const auto order = simulate_search(search, 5.0, 3.0, 8, 0.7);
    CHECK(order.size() >= 3);
    CHECK(order.size() >= 3 && order[0] == (ExecConfig{1, 8}) && order[1] == (ExecConfig{8, 1}) &&
          order[2] == (ExecConfig{4, 2}));
    CHECK(!measured(order, {1, 4}) && !measured(order, {2, 4}));
    CHECK(search.skipped_by_prediction() == 2);
    CHECK(search.best() == (ExecConfig{8, 1}));
    size_t noted = 0;
    for (const auto& arm : search.arms()) noted += arm.note.starts_with("skipped: at most") ? 1 : 0;
    CHECK(noted == 2);
  }
  {
    // The same search told not to predict measures all five, fewest workers first.
    SuccessiveHalving::Params off = params;
    off.predict = false;
    SuccessiveHalving search(candidates, off);
    const auto order = simulate_search(search, 5.0, 3.0, 8, 0.7);
    CHECK(order.size() >= 5);
    CHECK(order.size() >= 2 && order[0] == (ExecConfig{1, 4}) && order[1] == (ExecConfig{1, 8}));
    CHECK(search.best() == (ExecConfig{8, 1}));
    CHECK(search.skipped_by_prediction() == 0);
  }
  {
    // Jobs that scale perfectly: one alone on 8 threads is so quick that even one at a
    // time might match eight at once. Nothing can be ruled out, so nothing is skipped.
    SuccessiveHalving search(candidates, params);
    const auto order = simulate_search(search, 0.0, 8.0, 8, 0.7);
    CHECK(search.skipped_by_prediction() == 0);
    CHECK(order.size() >= 5);
  }
  {
    // A job that was slower alone on 8 threads (20 s) than each of eight at once (5 s):
    // threads hurt it, the ceiling means nothing, and every shape is measured.
    SuccessiveHalving search(candidates, params);
    size_t trials = 0;
    while (const auto trial = search.next()) {
      ++trials;
      const double waves = static_cast<double>(trial->jobs) / trial->cfg.workers;
      search.report(trial->cfg, trial->jobs, trial->jobs, waves * (trial->cfg.threads == 8 ? 20.0 : 5.0));
    }
    CHECK(trials >= 5);
    CHECK(search.skipped_by_prediction() == 0);
  }
  {
    // A first job that fails is no probe.
    SuccessiveHalving search(candidates, params);
    const auto first = search.next();
    CHECK(first.has_value());
    search.report(first->cfg, 1, 0, 1.0);
    size_t trials = 1;
    while (const auto trial = search.next()) {
      ++trials;
      search.report(trial->cfg, trial->jobs, trial->jobs, 1.0);
    }
    CHECK(trials >= 5);
    CHECK(search.skipped_by_prediction() == 0);
  }
  {
    // A wave of eight in which a job failed does not settle whether the probe can be
    // trusted; the next clean wave does.
    SuccessiveHalving search(candidates, params);
    auto t = search.next();   // 1x8
    search.report(t->cfg, 1, 1, 6.0);
    t = search.next();        // 8x1
    CHECK(t && t->cfg == (ExecConfig{8, 1}));
    search.report(t->cfg, 8, 7, 11.0);
    CHECK(search.skipped_by_prediction() == 0);
    t = search.next();        // 1x4, back in the usual order
    CHECK(t && t->cfg == (ExecConfig{1, 4}));
    search.report(t->cfg, 1, 1, 7.0);
    t = search.next();        // 2x4
    CHECK(t && t->cfg == (ExecConfig{2, 4}));
    search.report(t->cfg, 2, 2, 8.0);   // clean: the probe (6 s) was quicker than a job here (8 s)
    // 8x1 did 7 jobs in 11 s; nothing left unmeasured can be ruled out against that.
    CHECK(search.skipped_by_prediction() == 0);
  }
}
TEST(only_tbb_goes_by_its_cpus_alone) {
  CHECK(needs_confining(report_for({"tbb"})));
  CHECK(needs_confining(report_for({"openmp", "tbb"})));
  CHECK(!needs_confining(report_for({"openmp", "blas", "duckdb"})));
  CHECK(!needs_confining(AppReport{}));
}
TEST(pin_check_sizes_and_verdict) {
  // Two waves each way when at least twelve are left, one when at least six, else none: done
  // twice, the check leaves a third of them.
  CHECK(pin_check_jobs(96, 8) == 16);
  CHECK(pin_check_jobs(95, 8) == 8);
  CHECK(pin_check_jobs(48, 8) == 8);
  CHECK(pin_check_jobs(47, 8) == 0);
  CHECK(pin_check_jobs(12, 1) == 2);
  CHECK(pin_check_jobs(11, 1) == 1);
  CHECK(pin_check_jobs(5, 1) == 0);
  CHECK(pin_check_jobs(12, 0) == 2);
  CHECK(pin_check_jobs(0, 4) == 0);
  // Pinned has to win by more than a twentieth.
  CHECK(!pinned_is_faster(9.0, 10.0));
  CHECK(!pinned_is_faster(10.0, 10.0));
  CHECK(!pinned_is_faster(10.4, 10.0));
  CHECK(pinned_is_faster(10.6, 10.0));
  CHECK(!pinned_is_faster(0.0, 0.0));
  CHECK(!pinned_is_faster(10.0, 0.0));
}

TEST(pressure_lines) {
  const std::string text = "some avg10=1.50 avg60=0.25 avg300=0.05 total=123456\n"
                           "full avg10=0.10 avg60=0.00 avg300=0.00 total=789\n";
  const auto some = parse_pressure(text);
  CHECK(some.has_value());
  CHECK(some && near(some->avg10, 1.5) && near(some->avg60, 0.25) && near(some->avg300, 0.05));
  CHECK(some && some->total_us == 123456);
  const auto full = parse_pressure(text, "full");
  CHECK(full && full->total_us == 789 && near(full->avg10, 0.1));
  // The CPU file of older kernels has no "full" line.
  CHECK(!parse_pressure("some avg10=0.00 avg60=0.00 avg300=0.00 total=5\n", "full"));
  CHECK(!parse_pressure(""));
  CHECK(!parse_pressure("some avg10=x avg60=0 avg300=0 total=1\n"));
  CHECK(!parse_pressure("some avg10=1.00 avg60=0.00 avg300=0.00\n"));
  CHECK(!parse_pressure("something avg10=1.00 total=4\n"));

  CHECK(near(*stalled_share(1'000'000, 1'500'000, 2.0), 0.25));
  CHECK(near(*stalled_share(0, 9'000'000, 2.0), 1.0));
  CHECK(!stalled_share(std::nullopt, 5, 2.0));
  CHECK(!stalled_share(5, 4, 2.0));
  CHECK(!stalled_share(1, 2, 0.0));

  TempDir tmp;
  tmp.write("memory", text);
  const auto read = read_pressure("memory", tmp.path.string());
  CHECK(read && read->total_us == 123456);
  CHECK(!read_pressure("io", tmp.path.string()));
  const PressureTotals totals = read_pressure_totals(tmp.path.string());
  CHECK(totals.any() && totals.memory_us && *totals.memory_us == 123456 && !totals.cpu_us && !totals.io_us);
}

TEST(memory_governor_lowers_and_restores) {
  MemoryGovernor g(8);  // looks every 2 s; 20% stalled or more halves, under 5% three times raises
  CHECK(g.update(0.0, 0, 8) == 8);            // the first reading is only a starting point
  CHECK(g.update(1.0, 900'000, 8) == 8);      // too soon to look again
  CHECK(g.lowest() == 0);
  CHECK(g.update(2.0, 1'000'000, 8) == 4);    // stalled half of the last 2 s
  CHECK(g.update(4.0, 2'000'000, 4) == 4);    // the reading right after a cut does not count
  CHECK(g.update(6.0, 3'000'000, 6) == 4);    // 6 still active: the cut has not taken effect yet
  CHECK(g.update(8.0, 4'000'000, 4) == 2);    // now it has, and the stalls go on
  CHECK(g.lowest() == 2);
  CHECK(near(g.worst(), 0.5));
  CHECK(g.update(10.0, 4'200'000, 2) == 2);   // 10%: neither lowered nor counted as calm
  CHECK(g.update(12.0, 4'200'000, 2) == 2);
  CHECK(g.update(14.0, 4'200'000, 2) == 2);
  CHECK(g.update(16.0, 4'200'000, 2) == 3);   // three calm readings in a row
  CHECK(g.lowest() == 2);                     // the lowest it has been stays on record
  for (int i = 0; i < 20; ++i) g.update(18.0 + 2.0 * i, 4'200'000, 3);
  CHECK(g.limit() == 8);                      // back up, and never past the wave's own count

  MemoryGovernor two(2);
  two.update(0.0, 0, 2);
  CHECK(two.update(2.0, 2'000'000, 2) == 1);
  CHECK(two.update(4.0, 4'000'000, 1) == 1);  // never below one
  CHECK(two.update(6.0, 6'000'000, 1) == 1);
  CHECK(two.lowest() == 1);

  // The next wave starts from what this one found, whatever its own number of jobs.
  MemoryGovernor waves(8);
  waves.update(0.0, 0, 8);
  CHECK(waves.update(2.0, 2'000'000, 8) == 4);
  waves.begin_wave(8);
  CHECK(waves.limit() == 4 && waves.lowest() == 0 && waves.worst() == 0);
  waves.begin_wave(2);
  CHECK(waves.limit() == 2);
  waves.begin_wave(8);
  CHECK(waves.limit() == 8);  // two of two was no restriction
  MemoryGovernor fresh(2);
  fresh.begin_wave(8);
  CHECK(fresh.limit() == 8);

  // A counter that goes backwards (another source, a wrapped value) reads as no stall.
  MemoryGovernor odd(4);
  odd.update(0.0, 5'000'000, 4);
  CHECK(odd.update(2.0, 1'000'000, 4) == 4);
  CHECK(odd.lowest() == 0);
}

TEST(memory_governor_counts_swap_thrashing) {
  // Readings are {memory stall, disk stall, pages swapped in, pages swapped out}.
  // Disk stalls alone are not memory pressure: jobs reading files.
  MemoryGovernor disk(4);
  disk.update(0.0, MemoryReading{0, 0, 0, 0}, 4);
  CHECK(disk.update(2.0, MemoryReading{100'000, 1'600'000, 0, 0}, 4) == 4);
  // Nor is a continued job reading its pages back: swapped in, nothing swapped out.
  CHECK(disk.update(4.0, MemoryReading{200'000, 3'200'000, 100'000, 0}, 4) == 4);
  // Pages going out and coming back while tasks wait for the disk: thrashing, though the
  // memory stall itself is only 5%.
  CHECK(disk.update(6.0, MemoryReading{300'000, 4'800'000, 200'000, 100'000}, 4) == 2);
  CHECK(near(disk.worst(), 0.8));

  // A raise that brings the stalls straight back makes the next raise wait twice as long.
  MemoryGovernor g(4);
  uint64_t stall = 0;
  double t = 0;
  const auto calm = [&](int active) { t += 2.0; return g.update(t, stall, active); };
  const auto busy = [&](int active) { t += 2.0; stall += 1'000'000; return g.update(t, stall, active); };
  g.update(t, stall, 4);
  CHECK(busy(4) == 2);
  for (int i = 0; i < 2; ++i) CHECK(calm(2) == 2);
  CHECK(calm(2) == 3);   // three calm readings: try three again
  CHECK(busy(3) == 2);   // the stalls are back: the raise is undone, by one and not by half
  for (int i = 0; i < 5; ++i) CHECK(calm(2) == 2);
  CHECK(calm(2) == 3);   // now it took six
}

TEST(swap_counts) {
  TempDir tmp;
  CHECK(!read_swap_counts(tmp.path.string()));
  tmp.write("vmstat", "nr_free_pages 1000\npswpin 42\npswpout 7\npgfault 99\n");
  const auto counts = read_swap_counts(tmp.path.string());
  CHECK(counts && counts->in == 42 && counts->out == 7);
  CHECK(!read_memory_reading(tmp.path.string()));  // no memory pressure file: nothing to go by
  tmp.write("memory", "some avg10=0.00 avg60=0.00 avg300=0.00 total=5\nfull avg10=0.00 avg60=0.00 avg300=0.00 total=1\n");
  tmp.write("io", "some avg10=0.00 avg60=0.00 avg300=0.00 total=9\n");
  const auto reading = read_memory_reading(tmp.path.string());
  CHECK(reading && reading->memory_us == 5 && reading->io_us == 9 && reading->swapins == 42 && reading->swapouts == 7);
}

TEST(load_from_proc_stat) {
  // Two readings of /proc/stat 20 ticks apart: CPU 0 worked through all of them, CPU 1
  // through 5, CPU 2 was idle or waiting for a disk.
  const std::string before =
      "cpu  100 0 50 1500 15 0 5 0 0 0\n"
      "cpu0 40 0 20 500 5 0 2 0 0 0\n"
      "cpu1 60 0 30 500 5 0 3 0 0 0\n"
      "cpu2 0 0 0 500 5 0 0 0 0 0\n"
      "intr 12345 0 0\nctxt 99\n";
  const std::string after =
      "cpu  125 0 50 1545 20 0 5 0 0 0\n"
      "cpu0 55 2 21 500 5 1 2 1 0 0\n"
      "cpu1 64 0 31 515 5 0 3 0 0 0\n"
      "cpu2 0 0 0 510 15 0 0 0 0 0\n";
  const auto a = parse_cpu_ticks(before), b = parse_cpu_ticks(after);
  CHECK(a.size() == 3);  // the line for all CPUs together is not a CPU
  CHECK(a.at(0).busy == 62);
  CHECK(a.at(0).total == 567);
  const auto near = [](double x, double want) { return x > want - 1e-9 && x < want + 1e-9; };
  CHECK(near(cpus_in_use(a, b, {0, 1, 2}), 1.25));
  CHECK(near(cpus_in_use(a, b, {1}), 0.25));
  CHECK(near(cpus_in_use(a, b, {2}), 0.0));
  // A CPU that is not listed, or whose counters did not move, counts as idle.
  CHECK(near(cpus_in_use(a, b, {0, 7}), 1.0));
  CHECK(near(cpus_in_use(a, a, {0, 1, 2}), 0.0));
  CHECK(parse_cpu_ticks("cpu\ncpux 1 2 3 4\ncpu5 1 2\n").empty());

  // Other programs using a tenth of the CPUs, and at least half of one, is busy.
  CHECK(!busy_enough_to_leave_unpinned(0.3, 8));
  CHECK(!busy_enough_to_leave_unpinned(0.79, 8));
  CHECK(busy_enough_to_leave_unpinned(0.8, 8));
  CHECK(busy_enough_to_leave_unpinned(4.0, 8));
  CHECK(!busy_enough_to_leave_unpinned(0.4, 2));
  CHECK(busy_enough_to_leave_unpinned(0.5, 2));
  CHECK(!busy_enough_to_leave_unpinned(3.0, 64));
  CHECK(busy_enough_to_leave_unpinned(6.4, 64));
}

TEST(cpu_mask_formats) {
  CHECK((parse_cpu_mask("0000000f") == std::vector<int>{0, 1, 2, 3}));
  CHECK((parse_cpu_mask("00000001,00000000") == std::vector<int>{32}));
  CHECK((parse_cpu_mask("0000,00000000,00000101\n") == std::vector<int>{0, 8}));
  CHECK((parse_cpu_mask("ff") == std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7}));
  CHECK(parse_cpu_mask("00000000,00000000").empty());
  CHECK(parse_cpu_mask("").empty());
  CHECK_THROWS(parse_cpu_mask("0-3"));
  CHECK_THROWS(parse_cpu_mask("123456789"));
  CHECK_THROWS(parse_cpu_mask("ff,,ff"));
}

TEST(topology_from_an_old_kernel) {
  // What kernels of the 2.6 era publish, as on several of hwloc's saved machines: CPU sets
  // as masks only, no cpu/online file, a CPU taken offline left as a bare directory, one
  // package id for both sockets, and NUMA nodes described by mask.
  TempDir dir;
  const auto cpu = [&](int id, const char* threads, const char* package) {
    const std::string base = "sys/devices/system/cpu/cpu" + std::to_string(id);
    dir.write(base + "/topology/physical_package_id", "0");
    dir.write(base + "/topology/thread_siblings", threads);
    dir.write(base + "/topology/core_siblings", package);
    dir.write(base + "/cache/index0/level", "2");
    dir.write(base + "/cache/index0/type", "Unified");
    dir.write(base + "/cache/index0/size", "4096K");
    dir.write(base + "/cache/index0/shared_cpu_map", package);
    // An L3 whose mask is empty, as one ia64 kernel publishes it: it then belongs to the core.
    dir.write(base + "/cache/index1/level", "3");
    dir.write(base + "/cache/index1/type", "Unified");
    dir.write(base + "/cache/index1/size", "9216K");
    dir.write(base + "/cache/index1/shared_cpu_map", "00000000");
  };
  // Socket A holds CPUs 0, 1, 4, 5 as two cores of two threads; socket B holds 2, 6 as one
  // core, 3 alone, and CPU 7, which is offline.
  for (int id : {0, 4}) cpu(id, "00000011", "00000033");
  for (int id : {1, 5}) cpu(id, "00000022", "00000033");
  for (int id : {2, 6}) cpu(id, "00000044", "0000004c");
  cpu(3, "00000008", "0000004c");
  dir.write("sys/devices/system/cpu/cpu7/online", "0");
  dir.write("sys/devices/system/node/node0/cpumap", std::string("00000033\n\0", 10));  // some files end in a NUL
  dir.write("sys/devices/system/node/node0/meminfo", "Node 0 MemTotal:       4000000 kB");
  dir.write("sys/devices/system/node/node1/cpumap", "000000cc");  // still names the offline CPU
  dir.write("sys/devices/system/node/node1/meminfo", "Node 1 MemTotal:       4000000 kB");
  dir.write("sys/devices/system/node/node2/cpumap", "00000000");
  dir.write("sys/devices/system/node/node2/meminfo", "Node 2 MemTotal:       1000000 kB");
  dir.write("proc/cpuinfo", "processor\t: 0\nmodel name\t: Old CPU\n");
  dir.write("proc/meminfo", "MemTotal:       9000000 kB");
  TopologyRoots roots;
  roots.sys = (dir.path / "sys").string();
  roots.proc = (dir.path / "proc").string();
  roots.use_process_affinity = false;
  const Topology t = discover_topology(roots);

  CHECK(t.logical_count() == 7);
  CHECK(t.physical_count() == 4);
  CHECK(t.smt_active);
  CHECK((t.cores[0].cpus == std::vector<int>{0, 4}));
  CHECK((t.cores[3].cpus == std::vector<int>{3}));
  CHECK(t.cores[0].package_id == t.cores[1].package_id);
  CHECK(t.cores[0].package_id != t.cores[2].package_id);
  CHECK(t.caches.size() == 2 + 4);  // an L2 per socket, an L3 per core
  // The L3 groups nothing, so the domains are those of the largest cache cores do share.
  CHECK(t.llc_domains() == 2);
  CHECK(t.domain_basis.empty());
  CHECK(t.cores[0].l2 == t.cores[1].l2);
  CHECK(t.cores[0].l2 != t.cores[2].l2);
  CHECK(t.nodes.size() == 2);
  CHECK((t.nodes[1].cpus == std::vector<int>{2, 3, 6}));
  CHECK(t.cores[2].node == 1);
  CHECK(t.memory_only_nodes == 1);
  CHECK(describe(t).find("1 more node with memory and no CPUs") != std::string::npos);
}

TEST(topology_numa_nodes_that_cannot_be_right) {
  // No node directory: the machine is one node.
  FakeMachine flat;
  for (int id = 0; id < 4; ++id) flat.add_cpu(id, std::to_string(id), std::to_string(id), "0-3");
  const Topology one = flat.discover();
  CHECK(one.nodes.size() == 1);
  CHECK(one.nodes[0].cpus.size() == 4);
  CHECK(one.nodes[0].mem_total_bytes == one.mem_total_bytes);
  CHECK(one.numa_note.empty());

  // Firmware that puts every CPU in every node: nothing usable, so one node again.
  FakeMachine buggy;
  for (int id = 0; id < 4; ++id) buggy.add_cpu(id, std::to_string(id), std::to_string(id), "0-3");
  for (int node = 0; node < 4; ++node) buggy.add_node(node, "0-3", 1000000);
  const Topology t = buggy.discover();
  CHECK(t.nodes.size() == 1);
  CHECK(t.cores[3].node == 0);
  CHECK(t.numa_note.find("overlap") != std::string::npos);
}

TEST(topology_capacity_varies_within_a_core_type) {
  // As on hwloc's saved NVIDIA GB10: the big cores report 997 to 1024, the little ones
  // 718 to 731.
  FakeMachine m;
  for (int id = 0; id < 8; ++id) {
    m.add_cpu(id, std::to_string(id), std::to_string(id), "0-7");
    const long capacity = id < 4 ? (id % 2 ? 731 : 718) : (id % 2 ? 1024 : 997);
    m.dir.write("sys/devices/system/cpu/cpu" + std::to_string(id) + "/cpu_capacity", std::to_string(capacity));
  }
  const Topology t = m.discover();
  CHECK(t.hybrid);
  CHECK(t.kind_source == "cpu_capacity");
  CHECK(t.count(CoreKind::Performance) == 4);
  CHECK(t.count(CoreKind::Efficiency) == 4);
  CHECK(t.cores[0].kind == CoreKind::Efficiency);
  CHECK(t.cores[4].kind == CoreKind::Performance);

  // A few percent between cores of one type is not a second type.
  FakeMachine same;
  for (int id = 0; id < 4; ++id) {
    same.add_cpu(id, std::to_string(id), std::to_string(id), "0-3");
    same.dir.write("sys/devices/system/cpu/cpu" + std::to_string(id) + "/cpu_capacity", id < 2 ? "997" : "1024");
  }
  CHECK(!same.discover().hybrid);
}

TEST(topology_saved_machine_remembers_its_cpuset) {
  // A saved machine can record the cpuset its process was in, three ways. Each machine
  // has eight CPUs on two NUMA nodes.
  const auto machine = [](FakeMachine& m, const std::string& mounts, const std::string& name) {
    for (int id = 0; id < 8; ++id) m.add_cpu(id, std::to_string(id), std::to_string(id), "0-7");
    m.add_node(0, "0-3", 8000000);
    m.add_node(1, "4-7", 8000000);
    m.dir.write("proc/mounts", "proc /proc proc rw 0 0\n" + mounts);
    m.dir.write("proc/self/cpuset", name);
    m.discover();  // writes the rest of the tree
    TopologyRoots roots;
    roots.sys = (m.dir.path / "sys").string();
    roots.proc = (m.dir.path / "proc").string();
    roots.use_process_affinity = false;
    roots.root = m.dir.path.string();
    return discover_topology(roots);
  };

  // cgroup v2, as a batch scheduler sets it up for a job step.
  FakeMachine v2;
  v2.dir.write("sys/fs/cgroup/job/step/cpuset.cpus.effective", "2-5");
  v2.dir.write("sys/fs/cgroup/job/step/cpuset.mems.effective", "1");
  const Topology t = machine(v2, "none /sys/fs/cgroup cgroup2 rw 0 0", "/job/step");
  CHECK((t.usable_cpus() == std::vector<int>{2, 3, 4, 5}));
  CHECK(t.physical_count() == 4);
  CHECK(t.cpuset == "/job/step");
  CHECK((t.cpuset_mems == std::vector<int>{1}));
  CHECK(describe(t).find("as allowed by cpuset /job/step, with memory from NUMA node 1") != std::string::npos);
  // Jobs are planned on the allowed CPUs only.
  CHECK((plan_placement(t, {2, 2}).cpus == std::vector<std::vector<int>>{{2, 3}, {4, 5}}));

  // cgroup v1 with the cpuset controller.
  FakeMachine v1;
  v1.dir.write("sys/fs/cgroup/cpuset/batch/cpuset.cpus", "0-1,6");
  const Topology one = machine(v1, "cgroup /sys/fs/cgroup/cpuset cgroup rw,nosuid,relatime,cpuset 0 0", "/batch");
  CHECK((one.usable_cpus() == std::vector<int>{0, 1, 6}));
  CHECK(one.cpuset_mems.empty());

  // The cpuset filesystem of older kernels, whose files have no prefix.
  FakeMachine old;
  old.dir.write("dev/cpuset/dummy/cpus", "7");
  old.dir.write("dev/cpuset/dummy/mems", "0-1");
  const Topology legacy = machine(old, "none /dev/cpuset cpuset rw 0 0", "/dummy");
  CHECK((legacy.usable_cpus() == std::vector<int>{7}));

  // No record, or a cpuset that names none of this machine's CPUs: everything is usable.
  FakeMachine free_machine;
  CHECK(machine(free_machine, "none /sys/fs/cgroup cgroup2 rw 0 0", "/").usable_cpus().size() == 8);
  FakeMachine wrong;
  wrong.dir.write("sys/fs/cgroup/x/cpuset.cpus.effective", "64-71");
  CHECK(machine(wrong, "none /sys/fs/cgroup cgroup2 rw 0 0", "/x").usable_cpus().size() == 8);
}

TEST(topology_reads_cgroup_limits) {
  FakeMachine m;
  for (int id = 0; id < 8; ++id) m.add_cpu(id, std::to_string(id), std::to_string(id), "0-7");
  const std::string unlimited = m.discover().signature();
  CHECK(m.discover().cpu_budget() == 8);

  // The quota sits on a parent group; the process's own group has none.
  m.dir.write("proc/self/cgroup", "0::/user.slice/job");
  m.dir.write("sys/fs/cgroup/user.slice/cpu.max", "300000 100000");
  m.dir.write("sys/fs/cgroup/user.slice/job/cpu.max", "max 100000");
  m.dir.write("sys/fs/cgroup/user.slice/job/memory.max", "8589934592");
  const Topology t = m.discover();
  CHECK(t.cgroup_path == "/user.slice/job");
  CHECK(std::fabs(t.cpu_quota - 3.0) < 1e-9);
  CHECK(t.cpu_budget() == 3);
  // The limit (8 GiB) leaves more than the machine has available (8000000 kB): the
  // machine decides.
  CHECK(t.mem_limit_bytes == 8589934592ull);
  CHECK(t.cgroup_mem_free_bytes && *t.cgroup_mem_free_bytes == 8589934592ull);
  CHECK(t.memory_headroom_bytes() == 8000000ull * 1024);
  // A soft limit on the parent is a limit too, and what the group already holds in
  // anonymous memory is not free; its file pages are.
  m.dir.write("sys/fs/cgroup/user.slice/memory.high", "2147483648");
  m.dir.write("sys/fs/cgroup/user.slice/memory.max", "max");
  m.dir.write("sys/fs/cgroup/user.slice/job/memory.high", "max");
  m.dir.write("sys/fs/cgroup/user.slice/memory.stat", "anon 536870912\nfile 1000000000\nkernel 4096\n");
  const Topology soft = m.discover();
  CHECK(soft.mem_limit_bytes == 2147483648ull);
  CHECK(soft.cgroup_mem_free_bytes && *soft.cgroup_mem_free_bytes == 1610612736ull);
  CHECK(soft.memory_headroom_bytes() == 1610612736ull);
  // A group holding more than its limit has nothing free.
  m.dir.write("sys/fs/cgroup/user.slice/memory.stat", "anon 4294967296\n");
  CHECK(m.discover().memory_headroom_bytes() == 0);
  CHECK(t.signature() != unlimited);
  const ShapeSpace space = shape_space(t);
  CHECK(space.budgets.front().threads == 3);
  for (const auto& c : candidate_configs(space, 1000)) CHECK(c.total_threads() <= 3);

  // Inside a container the group is "/", and a fractional quota rounds up.
  FakeMachine c;
  for (int id = 0; id < 4; ++id) c.add_cpu(id, std::to_string(id), std::to_string(id), "0-3");
  c.dir.write("proc/self/cgroup", "0::/");
  c.dir.write("sys/fs/cgroup/cpu.max", "150000 100000");
  c.dir.write("sys/fs/cgroup/memory.max", "max");
  const Topology ct = c.discover();
  CHECK(ct.cpu_budget() == 2);
  CHECK(!ct.cgroup_mem_free_bytes);
  CHECK(ct.memory_headroom_bytes() == 8000000ull * 1024);  // no limit: what the machine has available
}

// ------------------------------------------------------------------ placement

TEST(placement_on_a_hybrid_cpu) {
  // 4 performance cores with SMT (CPUs 0-7), 4 efficiency cores sharing one L2 (8-11).
  FakeMachine m;
  build_hybrid(m, true);
  const Topology t = m.discover();
  using Sets = std::vector<std::vector<int>>;

  // Few threads: performance cores only, one hardware thread of each.
  const Placement four = plan_placement(t, {4, 1});
  CHECK((four.cpus == Sets{{0}, {2}, {4}, {6}}));
  CHECK(four.efficiency_cores == 0 && four.smt_cores == 0);
  CHECK(four.summary.find("performance cores only") != std::string::npos);

  // A thread per physical core: every core before any second hardware thread, and each
  // job on one kind of core.
  CHECK((plan_placement(t, {2, 4}).cpus == Sets{{0, 2, 4, 6}, {8, 9, 10, 11}}));
  CHECK((plan_placement(t, {8, 1}).cpus == Sets{{0}, {2}, {4}, {6}, {8}, {9}, {10}, {11}}));

  // Every hardware thread: both siblings of a core go to the same job.
  const Placement full = plan_placement(t, {6, 2});
  CHECK((full.cpus == Sets{{0, 1}, {2, 3}, {4, 5}, {6, 7}, {8, 9}, {10, 11}}));
  CHECK(full.smt_cores == 4);

  // In between: only as many cores are doubled up as needed, and no core is split
  // between two jobs.
  CHECK((plan_placement(t, {5, 2}).cpus == Sets{{0, 1}, {2, 3}, {4, 6}, {8, 9}, {10, 11}}));

  // Nothing is confined until pinning is asked for or was measured to be faster.
  CHECK(!resolve_placement(t, {4, 1}, PinMode::Auto).confined());
  CHECK(resolve_placement(t, {4, 1}, PinMode::On).cpus == four.cpus);

  // Too many threads: a plan leaves them unconfined, and pinning them anyway shares out the CPUs.
  const Placement over = plan_placement(t, {13, 1});
  CHECK(over.oversubscribed && !over.confined());
  CHECK(!resolve_placement(t, {13, 1}, PinMode::Auto).confined());
  const Placement forced = resolve_placement(t, {13, 1}, PinMode::On);
  CHECK(forced.cpus.size() == 13 && forced.cpus[12] == forced.cpus[0]);
  CHECK(!resolve_placement(t, {4, 1}, PinMode::Off).confined());
}

TEST(efficiency_cores_without_an_l3) {
  // The layout of a real Core Ultra 7 258V, as Windows reports it on the development
  // laptop: four performance cores, each with its own L2, sharing an L3; four efficiency
  // cores sharing one L2, with no L3. No SMT.
  FakeMachine m;
  for (int id = 0; id < 4; ++id) m.add_cpu(id, std::to_string(id), std::to_string(id), "0-3");
  for (int id = 4; id < 8; ++id) m.add_cpu(id, std::to_string(id), "4-7", "");
  m.dir.write("sys/bus/event_source/devices/cpu_core/cpus", "0-3");
  m.dir.write("sys/bus/event_source/devices/cpu_atom/cpus", "4-7");
  const Topology t = m.discover();

  CHECK(t.hybrid && t.count(CoreKind::Performance) == 4 && t.count(CoreKind::Efficiency) == 4);
  // The efficiency cores' last-level cache is their L2, not the L3 they do not have.
  CHECK(t.llc_domains() == 2);
  CHECK(t.cores[0].llc == t.cores[3].llc && t.cores[4].llc == t.cores[7].llc);
  CHECK(t.cores[0].llc != t.cores[4].llc);
  CHECK(t.cores[4].l2 == t.cores[7].l2 && t.cores[0].l2 != t.cores[1].l2);

  // Two jobs of four threads: one per kind of core, neither straddling the two caches.
  const Placement two = plan_placement(t, ExecConfig{2, 4});
  CHECK((two.cpus == std::vector<std::vector<int>>{{0, 1, 2, 3}, {4, 5, 6, 7}}));
  CHECK(two.split_jobs == 0);
  // Four jobs of two threads: two on the performance cores, two on the efficiency cores.
  const Placement four = plan_placement(t, ExecConfig{4, 2});
  CHECK((four.cpus == std::vector<std::vector<int>>{{0, 1}, {2, 3}, {4, 5}, {6, 7}}));
  // Four single-threaded jobs stay off the efficiency cores; a fifth has to use one.
  const Placement fast = plan_placement(t, ExecConfig{4, 1});
  CHECK(fast.efficiency_cores == 0 && fast.cores_used == 4);
  CHECK(plan_placement(t, ExecConfig{5, 1}).efficiency_cores == 1);
  // A job of six threads has to span both: all four fast cores, then two efficiency cores.
  const Placement six = plan_placement(t, ExecConfig{1, 6});
  CHECK((six.cpus.front() == std::vector<int>{0, 1, 2, 3, 4, 5}));
  CHECK(six.split_jobs == 1);
}

TEST(placement_spreads_jobs_over_cache_domains) {
  // Two sockets of four cores, one L3 each.
  FakeMachine m;
  for (int id = 0; id < 8; ++id) {
    m.package = id / 4;
    m.add_cpu(id, std::to_string(id), std::to_string(id), id < 4 ? "0-3" : "4-7");
  }
  m.add_node(0, "0-3", 8000000);
  m.add_node(1, "4-7", 8000000);
  const Topology t = m.discover();
  using Sets = std::vector<std::vector<int>>;

  // Two jobs get a socket each instead of sharing the first one.
  const Placement two = plan_placement(t, {2, 2});
  CHECK((two.cpus == Sets{{0, 1}, {4, 5}}));
  CHECK(two.domains_used == 2 && two.split_jobs == 0);
  CHECK((plan_placement(t, {4, 2}).cpus == Sets{{0, 1}, {4, 5}, {2, 3}, {6, 7}}));
  CHECK((plan_placement(t, {2, 4}).cpus == Sets{{0, 1, 2, 3}, {4, 5, 6, 7}}));
  CHECK((plan_placement(t, {2, 3}).cpus == Sets{{0, 1, 2}, {4, 5, 6}}));
  // A job larger than a socket has to span both, and says so.
  const Placement wide = plan_placement(t, {1, 6});
  CHECK(wide.split_jobs == 1);
  CHECK(wide.summary.find("span") != std::string::npos);
}

TEST(placement_groups_by_numa_node_when_no_cache_is_shared) {
  // Like hwloc's saved POWER machine: every core has caches of its own. Two threads a core
  // here, four cores to a NUMA node.
  FakeMachine m;
  for (int core = 0; core < 8; ++core) {
    const std::string pair = std::to_string(2 * core) + "-" + std::to_string(2 * core + 1);
    m.package = core;
    m.add_cpu(2 * core, pair, pair, pair);
    m.add_cpu(2 * core + 1, pair, pair, pair);
  }
  m.add_node(0, "0-7", 8000000);
  m.add_node(1, "8-15", 8000000);
  const Topology t = m.discover();
  using Sets = std::vector<std::vector<int>>;
  CHECK(t.llc_domains() == 2);
  CHECK(t.domain_basis == "NUMA node");
  CHECK(describe(t).find("grouped by NUMA node") != std::string::npos);

  // Two jobs get a node each, and a job of four threads stays inside one.
  CHECK((plan_placement(t, {2, 1}).cpus == Sets{{0}, {8}}));
  const Placement p = plan_placement(t, {2, 4});
  CHECK((p.cpus == Sets{{0, 2, 4, 6}, {8, 10, 12, 14}}));
  CHECK(p.split_jobs == 0);
  CHECK(p.summary.find("across 2 of 2 NUMA nodes") != std::string::npos);
}

TEST(placement_shares_out_doubled_cores) {
  // The layout of hwloc's saved Core i7-1370P: six performance cores of two threads (CPUs
  // 0-11), eight efficiency cores in two modules of four (12-15 and 16-19), one L3.
  FakeMachine m;
  for (int core = 0; core < 6; ++core) {
    const std::string pair = std::to_string(2 * core) + "-" + std::to_string(2 * core + 1);
    m.add_cpu(2 * core, pair, pair, "0-19", 5'000'000);
    m.add_cpu(2 * core + 1, pair, pair, "0-19", 5'000'000);
  }
  for (int id = 12; id < 20; ++id) m.add_cpu(id, std::to_string(id), id < 16 ? "12-15" : "16-19", "0-19", 3'900'000);
  const Topology t = m.discover();
  using Sets = std::vector<std::vector<int>>;

  // Sixteen threads on fourteen cores: two performance cores carry two threads. The two
  // jobs on the performance cores get one of those each and two cores to themselves,
  // not two cores for one job and four for the other.
  const Placement p = plan_placement(t, {4, 4});
  CHECK((p.cpus == Sets{{0, 1, 4, 6}, {2, 3, 8, 10}, {12, 13, 14, 15}, {16, 17, 18, 19}}));
  CHECK(p.smt_cores == 2);
}

TEST(placement_spreads_jobs_over_l2_clusters) {
  // Eight cores in two modules of four that share an L2 each (like efficiency-core modules).
  FakeMachine m;
  for (int id = 0; id < 8; ++id) m.add_cpu(id, std::to_string(id), id < 4 ? "0-3" : "4-7", "0-7");
  const Topology t = m.discover();
  using Sets = std::vector<std::vector<int>>;
  CHECK((plan_placement(t, {2, 1}).cpus == Sets{{0}, {4}}));
  CHECK((plan_placement(t, {4, 2}).cpus == Sets{{0, 1}, {4, 5}, {2, 3}, {6, 7}}));
  CHECK((plan_placement(t, {2, 4}).cpus == Sets{{0, 1, 2, 3}, {4, 5, 6, 7}}));
}

// ------------------------------------------------------------------ optimizer

TEST(candidate_shapes) {
  const auto c8 = candidate_configs(8, 8, 1000);
  CHECK((c8 == std::vector<ExecConfig>{{8, 1}, {4, 2}, {2, 4}, {1, 8}, {4, 1}, {2, 2}, {1, 4}}));
  const auto smt = candidate_configs(16, 8, 1000);
  CHECK(smt.front() == (ExecConfig{16, 1}));
  CHECK(std::find(smt.begin(), smt.end(), ExecConfig{8, 1}) != smt.end());
  // Never more workers than jobs.
  for (const auto& c : candidate_configs(8, 8, 3)) CHECK(c.workers <= 3);
  CHECK(!candidate_configs(1, 1, 10).empty());
  // Budgets that are not a power of two still give shapes that use them fully.
  const auto c6 = candidate_configs(6, 6, 1000);
  CHECK(std::find(c6.begin(), c6.end(), ExecConfig{3, 2}) != c6.end());
  CHECK(std::find(c6.begin(), c6.end(), ExecConfig{1, 6}) != c6.end());
}

TEST(shape_space_follows_the_topology) {
  FakeMachine m;
  build_hybrid(m, true);  // 12 hardware threads, 8 cores, 4 of them performance cores
  ShapeSpace space = shape_space(m.discover());
  std::vector<int> budgets;
  for (const auto& b : space.budgets) budgets.push_back(b.threads);
  CHECK((budgets == std::vector<int>{12, 8, 4}));
  CHECK(space.budgets[2].what == "performance cores only");
  const auto shapes = candidate_configs(space, 1000);
  CHECK(shapes.front() == (ExecConfig{12, 1}));
  CHECK(std::find(shapes.begin(), shapes.end(), ExecConfig{2, 4}) != shapes.end());

  // Jobs that cannot use a second thread: only the job count varies.
  space.single_threaded = true;
  CHECK((candidate_configs(space, 1000) == std::vector<ExecConfig>{{12, 1}, {8, 1}, {4, 1}}));
}

// ------------------------------------------------------------------ applications

TEST(detects_plain_python) {
  TempDir d;
  d.write("pure.py", "import os, sys\nimport json as j\nfrom pathlib import Path\nfrom collections import defaultdict\n");
  const std::string dir = d.path.string();
  const AppReport direct = detect_command({"python3", "-u", dir + "/pure.py", "--alpha", "0.1"}, "");
  CHECK(direct.single_threaded);
  CHECK(direct.has("python"));
  CHECK(direct.warnings.empty());

  // The same script behind a shell line with a cd, an assignment, a wrapper and redirections.
  const AppReport shell = detect_command(
      {"/bin/sh", "-c", "cd " + dir + " && SEED=3 nice -n 5 python3 pure.py > out.log 2>&1"}, dir);
  CHECK(shell.single_threaded);
  CHECK(shell.commands == 1);

  // A package this tool knows nothing about may use threads: no claim is made.
  d.write("solver.py", "import os\nimport cvxpy\n");
  const AppReport unknown = detect_command({"python3", dir + "/solver.py"}, "");
  CHECK(!unknown.single_threaded);
  CHECK(unknown.runtimes.empty());
}

TEST(detects_python_libraries_through_local_modules) {
  TempDir d;
  d.write("fit.py", "import xgboost as xgb\nimport numpy as np\nfrom helpers import load\nfrom . import nothing\n");
  d.write("helpers.py", "import polars\nfrom features.build import make\n");
  d.write("features/__init__.py", "");
  d.write("features/build.py", "import torch\n");
  const AppReport r = detect_command({"python3", "fit.py"}, d.path.string());
  CHECK(r.has("xgboost"));
  CHECK(r.has("blas"));
  CHECK(r.has("polars"));  // one local import away
  CHECK(r.has("torch"));   // two away, inside a package
  CHECK(!r.single_threaded);

  // A shell script that runs the Python script, found through its shebang line.
  d.write("run.sh", "#!/bin/bash\nset -e\nexport SEED=1\npython3 fit.py --x \"$1\"\n");
  fs::permissions(d.path / "run.sh", fs::perms::owner_all);
  const AppReport wrapped = detect_command({"./run.sh", "3"}, d.path.string());
  CHECK(wrapped.has("xgboost"));

  // ${VAR:-default} is expanded when working out which program runs.
  const AppReport expanded =
      detect_command({"/bin/sh", "-c", "${PY_FOR_TEST_UNSET:-python3} fit.py"}, d.path.string());
  CHECK(expanded.has("xgboost"));
}

TEST(warns_about_thread_counts_fixed_in_the_script) {
  TempDir d;
  d.write("grid.py",
          "from sklearn.model_selection import GridSearchCV\nimport xgboost\n"
          "search = GridSearchCV(est, grid, n_jobs=-1)\nmodel = xgboost.XGBRegressor(nthread=8)\n");
  const AppReport r = detect_command({"python3", "grid.py"}, d.path.string());
  CHECK(r.has("sklearn"));
  CHECK(r.nested_pools);
  CHECK(r.warnings.size() == 1);
  CHECK(r.warnings.front().find("nthread=8") != std::string::npos);

  d.write("pool.py", "import multiprocessing as mp\npool = mp.Pool(mp.cpu_count())\n");
  const AppReport pool = detect_command({"python3", "pool.py"}, d.path.string());
  CHECK(pool.has("procpool"));
  CHECK(!pool.single_threaded);
  CHECK(pool.warnings.size() == 1);
}

TEST(detects_native_programs) {
  CHECK(detect_command({"java", "-jar", "app.jar"}, "").has("java"));
  CHECK(detect_command({"env", "FOO=1", "taskset", "-c", "0-3", "julia", "sim.jl"}, "").has("julia"));
  CHECK(detect_command({"uv", "run", "python", "-c", "import lightgbm"}, "").has("lightgbm"));
  CHECK(detect_command({"/bin/sh", "-c", "make -C build all"}, "").has("make"));

  // An ELF binary with no threading library says nothing either way.
  const AppReport self = detect_command({"/proc/self/exe"}, "");
  CHECK(self.commands == 1 && !self.single_threaded && self.runtimes.empty());

  // The synthetic workload links libgomp (path given by `make check`).
  if (const char* burn = std::getenv("COREPILOT_TEST_BURN")) {
    const AppReport r = detect_command({burn, "--mode", "omp"}, "");
    CHECK(r.has("openmp"));
  }

  JobSet set = parse_jobs(R"({"jobs": [{"cmd": ["java", "-jar", "a.jar", "{index}"], "repeat": 50}]})", "x");
  CHECK(detect_jobs(set).has("java"));
}

TEST(runtime_environment_rules) {
  const auto find = [](const std::vector<EnvVar>& env, const std::string& name) -> const EnvVar* {
    for (const auto& v : env) {
      if (v.name == name) return &v;
    }
    return nullptr;
  };
  EnvContext ctx;
  ctx.cfg = ExecConfig{2, 3};
  ctx.confined = true;

  // Confined on bare metal: threads own their CPUs, so OpenMP may keep spinning.
  auto env = runtime_environment({}, {}, ctx);
  CHECK(find(env, "OMP_NUM_THREADS")->value == "3");
  CHECK(find(env, "LOKY_MAX_CPU_COUNT")->value == "3");
  CHECK(find(env, "OMP_WAIT_POLICY") == nullptr);
  CHECK(find(env, "JAVA_TOOL_OPTIONS") == nullptr);

  // Anywhere a spinning thread could be in another thread's way, waiting is passive.
  EnvContext loose = ctx;
  loose.confined = false;
  CHECK(wants_passive_waiting(loose));
  EnvContext vm = ctx;
  vm.virtualized = true;
  CHECK(wants_passive_waiting(vm));
  EnvContext over = ctx;
  over.oversubscribed = true;
  env = runtime_environment({}, {}, over);
  CHECK(find(env, "OMP_WAIT_POLICY") && find(env, "OMP_WAIT_POLICY")->soft);
  CHECK(find(env, "KMP_BLOCKTIME")->value == "0");
  EnvContext single = ctx;
  single.confined = false;
  single.cfg = ExecConfig{1, 8};
  CHECK(!wants_passive_waiting(single));

  // Program-specific settings appear only for that program.
  env = runtime_environment(report_for({"java", "make"}), {}, ctx);
  CHECK(find(env, "JAVA_TOOL_OPTIONS")->value.find("-XX:ActiveProcessorCount=3") != std::string::npos);
  CHECK(find(env, "MAKEFLAGS")->value == "-j3");

  // joblib divides a confined job's CPUs among its workers, but only if the native
  // thread variables are not exported. Unconfined, each worker gets one native thread.
  AppReport joblib = report_for({"sklearn"});
  joblib.nested_pools = true;
  env = runtime_environment(joblib, {}, ctx);
  CHECK(find(env, "OMP_NUM_THREADS") == nullptr);
  CHECK(find(env, "LOKY_MAX_CPU_COUNT")->value == "3");
  env = runtime_environment(joblib, {}, loose);
  CHECK(find(env, "OMP_NUM_THREADS")->value == "1");
  CHECK(find(env, "OPENBLAS_THREAD_TIMEOUT")->soft);

  // A waiting policy the user set in the job file is kept.
  JobSet jobs;
  jobs.env = {{"OMP_WAIT_POLICY", "active"}};
  size_t policies = 0;
  for (const auto& [name, value] : job_environment(jobs, {}, over)) {
    if (name == "OMP_WAIT_POLICY") {
      ++policies;
      CHECK(value == "active");
    }
  }
  CHECK(policies == 1);
}

// Simulates a sweep where a job takes `job_seconds(cfg)` and runs in waves of cfg.workers.
ExecConfig simulate(SuccessiveHalving& search, const std::function<double(ExecConfig)>& job_seconds) {
  while (const auto trial = search.next()) {
    const double waves = std::ceil(static_cast<double>(trial->jobs) / trial->cfg.workers);
    search.report(trial->cfg, trial->jobs, trial->jobs, waves * job_seconds(trial->cfg));
  }
  return search.best();
}

TEST(halving_finds_the_best_shape) {
  // Amdahl: 30% of each job is serial, so more single-threaded jobs beats fewer wide ones.
  SuccessiveHalving::Params p;
  p.total_jobs = 200;
  SuccessiveHalving search(candidate_configs(8, 8, 200), p);
  const auto best = simulate(search, [](ExecConfig c) { return 10.0 * (0.3 + 0.7 / c.threads); });
  CHECK(best == (ExecConfig{8, 1}));
  CHECK(search.jobs_used() <= search.budget());
  CHECK(search.jobs_used() > 0);
  size_t alive = 0;
  for (const auto& arm : search.arms()) alive += arm.alive ? 1 : 0;
  CHECK(alive >= 1 && alive < search.arms().size());
}

TEST(halving_adapts_to_contention) {
  // Memory-bound jobs: past four at once, each one slows down in proportion.
  SuccessiveHalving::Params p;
  p.total_jobs = 400;
  SuccessiveHalving search(candidate_configs(8, 8, 400), p);
  const auto best = simulate(search, [](ExecConfig c) {
    const double slowdown = std::max(1.0, c.total_threads() / 4.0);
    return 5.0 * slowdown * (c.threads == 1 ? 1.0 : 1.2);
  });
  // 8x1 and 4x1 finish jobs at the same rate; the tie goes to the one with fewer threads.
  CHECK(best == (ExecConfig{4, 1}));
}

TEST(halving_skips_exploring_small_sweeps) {
  SuccessiveHalving::Params p;
  p.total_jobs = 6;
  SuccessiveHalving search(candidate_configs(8, 8, 6), p);
  CHECK(!search.exploring());
  CHECK(!search.next());
  CHECK(search.best() == (ExecConfig{6, 1}));
}

TEST(grid_mode_measures_everything_once) {
  SuccessiveHalving::Params p;
  p.total_jobs = 500;
  p.max_rounds = 1;
  SuccessiveHalving search(candidate_configs(8, 8, 500), p);
  simulate(search, [](ExecConfig c) { return 1.0 + c.threads; });
  for (const auto& arm : search.arms()) CHECK(arm.waves == 1);
}

TEST(memory_pruning) {
  SuccessiveHalving::Params p;
  p.total_jobs = 500;
  SuccessiveHalving search(candidate_configs(8, 8, 500), p);
  search.prune_workers_above(2, "too much memory");
  for (const auto& arm : search.arms()) CHECK(arm.alive == (arm.cfg.workers <= 2));
  const auto best = simulate(search, [](ExecConfig) { return 1.0; });
  CHECK(best.workers <= 2);
  // Pruning never removes every candidate.
  search.prune_workers_above(0, "nothing fits");
  size_t alive = 0;
  for (const auto& arm : search.arms()) alive += arm.alive ? 1 : 0;
  CHECK(alive >= 1);
}

TEST(shapes_set_aside_for_memory_come_back) {
  SuccessiveHalving::Params p;
  p.total_jobs = 500;
  p.predict = false;
  const auto seconds = [](ExecConfig) { return 1.0; };  // a job takes as long in any shape: more at once is faster
  {
    // The first jobs look too big for more than one at a time, and the search ends with
    // that; then they turn out to be small.
    SuccessiveHalving search(candidate_configs(8, 8, 500), p);
    CHECK(search.fewest_set_aside() == 0);
    search.set_aside_above(1, "too big");
    CHECK(search.fewest_set_aside() == 2);
    CHECK(simulate(search, seconds).workers == 1);
    CHECK(!search.exploring());
    CHECK(search.bring_back(1) == 0 && !search.exploring());
    CHECK(search.bring_back(4) == 4);  // 2x2, 2x4, 4x1 and 4x2
    CHECK(search.exploring() && search.fewest_set_aside() == 8);
    // Those that come back are measured, starting with one wave each like any other.
    const auto trial = search.next();
    CHECK(trial && trial->cfg.workers > 1 && trial->jobs == static_cast<size_t>(trial->cfg.workers));
    if (trial) search.report(trial->cfg, trial->jobs, trial->jobs, 1.0);
    CHECK(simulate(search, seconds).workers == 4);
    CHECK(search.bring_back(8) == 1);
    CHECK((simulate(search, seconds) == ExecConfig{8, 1}));
  }
  {
    // Once back, a shape set aside again stays out: no going back and forth.
    SuccessiveHalving search(candidate_configs(8, 8, 500), p);
    search.set_aside_above(4, "too big");
    CHECK(search.bring_back(8) == 1);
    search.set_aside_above(4, "too big after all");
    CHECK(search.fewest_set_aside() == 0 && search.bring_back(8) == 0);
    CHECK(simulate(search, seconds).workers == 4);
  }
  {
    // A shape that made the machine run short of memory is out for good, also if it had
    // been set aside before.
    SuccessiveHalving search(candidate_configs(8, 8, 500), p);
    search.set_aside_above(4, "too big");
    search.prune_workers_above(2, "memory pressure");
    CHECK(search.fewest_set_aside() == 0 && search.bring_back(8) == 0);
    CHECK(simulate(search, seconds).workers == 2);
  }
}

// ------------------------------------------------------------------ profile store

TEST(profile_store_round_trip) {
  TempDir dir;
  const ProfileStore store((dir.path / "store").string());
  CHECK(store.all().empty());
  store.append({"sweep", "my\tworkload", "m1", {8, 1}, 16, 20.0, 100});
  store.append({"sweep", "my\tworkload", "m1", {8, 1}, 8, 10.0, 101});
  store.append({"sweep", "my\tworkload", "m1", {4, 2}, 4, 10.0, 102});
  store.append({"sweep", "my\tworkload", "other-machine", {1, 8}, 1, 1.0, 103});
  store.append({"run", "cmd", "m1", {1, 4}, 1, 3.0, 104});
  CHECK(store.all().size() == 5);

  const auto sums = store.summarize("sweep", "my\tworkload", "m1");
  CHECK(sums.size() == 2);
  CHECK(sums[0].cfg == (ExecConfig{8, 1}) && sums[0].jobs == 24 && sums[0].samples == 2);
  CHECK(std::fabs(sums[0].throughput() - 0.8) < 1e-9);
  CHECK(std::fabs(sums[1].throughput() - 0.4) < 1e-9);
  CHECK(store.summarize("run", "cmd", "m1").size() == 1);
  CHECK(store.summarize("run", "unknown", "m1").empty());

  // The memory a job used is recorded too, and the most recent sizes are what counts.
  CHECK(store.recent_job_kb("sweep", "my\tworkload") == 0);  // none of the above recorded it
  store.append({"sweep", "my\tworkload", "m1", {8, 1}, 8, 10.0, 105, 300'000});
  store.append({"sweep", "my\tworkload", "m2", {2, 4}, 2, 10.0, 106, 310'000});
  store.append({"sweep", "other", "m1", {2, 4}, 2, 10.0, 107, 999'000});
  CHECK(store.all().size() == 8 && store.all()[5].job_kb == 300'000 && store.all()[0].job_kb == 0);
  CHECK(store.recent_job_kb("sweep", "my\tworkload") == 310'000);
  CHECK(store.recent_job_kb("run", "my\tworkload") == 0);
  for (int i = 0; i < 8; ++i) store.append({"sweep", "my\tworkload", "m1", {8, 1}, 8, 10.0, 110 + i, 200'000});
  CHECK(store.recent_job_kb("sweep", "my\tworkload") == 200'000);  // the jobs got smaller since
  // A store written before memory was recorded still reads.
  {
    std::ofstream old(store.path(), std::ios::app);
    old << "sweep\tolder\tm1\t4\t2\t4\t10.000000\t90\n";
  }
  CHECK(store.all().size() == 17 && store.all().back().workload == "older" && store.all().back().job_kb == 0);
  CHECK(store.summarize("sweep", "older", "m1").size() == 1);
}

// ------------------------------------------------------------------ energy

EnergyRoots energy_roots(const TempDir& dir, std::optional<double> host_wh = std::nullopt) {
  EnergyRoots roots;
  roots.sys = (dir.path / "sys").string();
  roots.host_battery_wh = [host_wh] { return host_wh; };
  return roots;
}

TEST(energy_from_rapl_counters) {
  TempDir dir;
  const std::string cap = "sys/class/powercap/";
  const auto zone = [&](const std::string& name, const std::string& label, long long uj) {
    dir.write(cap + name + "/name", label);
    dir.write(cap + name + "/energy_uj", std::to_string(uj));
    dir.write(cap + name + "/max_energy_range_uj", "1000000000");
  };
  zone("intel-rapl:0", "package-0", 999'000'000);  // about to wrap
  zone("intel-rapl:1", "package-1", 5'000'000);
  zone("intel-rapl:0:0", "core", 1);          // part of package 0: already counted
  zone("intel-rapl:2", "psys", 7);            // the whole platform: would count twice
  zone("intel-rapl-mmio:0", "package-0", 9);  // the same counter through another interface

  EnergyMeter m = EnergyMeter::open(energy_roots(dir));
  CHECK(m.source() == EnergyMeter::Source::Rapl);
  CHECK(m.min_window_s() == 0.0);
  m.sample_at(10.0);
  dir.write(cap + "intel-rapl:0/energy_uj", "3000000");   // wrapped: 1 J to the end, then 3 J
  dir.write(cap + "intel-rapl:1/energy_uj", "11000000");  // 6 J
  dir.write(cap + "intel-rapl:0:0/energy_uj", "900000000");
  dir.write(cap + "intel-rapl:2/energy_uj", "900000000");
  m.sample_at(12.0);
  const auto used = m.joules_between(10.0, 12.0);
  CHECK(used.has_value() && std::abs(*used - 10.0) < 1e-6);
  // Half the stretch: read off between the two samples.
  const auto half = m.joules_between(10.0, 11.0);
  CHECK(half.has_value() && std::abs(*half - 5.0) < 1e-6);
  CHECK(!m.joules_between(5.0, 12.0).has_value());  // starts before the first sample
  CHECK(!m.watts_now().has_value());
}

TEST(energy_rapl_readable_only_by_root) {
  if (geteuid() == 0) return;  // root can read anything
  TempDir dir;
  dir.write("sys/class/powercap/intel-rapl:0/name", "package-0");
  dir.write("sys/class/powercap/intel-rapl:0/energy_uj", "123");
  fs::permissions(dir.path / "sys/class/powercap/intel-rapl:0/energy_uj", fs::perms::none);
  EnergyMeter m = EnergyMeter::open(energy_roots(dir));
  CHECK(!m.available());
  CHECK(m.note().find("only root may read") != std::string::npos);
  CHECK(!m.joules_between(0, 100).has_value());
}

// A battery as Linux shows it: values in millionths (uWh, uW).
void write_battery(const TempDir& dir, const std::string& status, long long energy_uwh, long long power_uw,
                   const std::string& model = "Real Pack") {
  const std::string b = "sys/class/power_supply/BAT0/";
  dir.write(b + "type", "Battery");
  dir.write(b + "status", status);
  dir.write(b + "energy_now", std::to_string(energy_uwh));
  dir.write(b + "energy_full", "50000000");
  dir.write(b + "power_now", std::to_string(power_uw));
  dir.write(b + "model_name", model);
  dir.write("sys/class/power_supply/AC/type", "Mains");
  // A wireless mouse reports a battery too; it is not the machine's.
  dir.write("sys/class/power_supply/hid-mouse/type", "Battery");
  dir.write("sys/class/power_supply/hid-mouse/scope", "Device");
  dir.write("sys/class/power_supply/hid-mouse/status", "Charging");
}

TEST(energy_from_a_discharging_battery) {
  TempDir dir;
  write_battery(dir, "Discharging", 40'000'000, 20'000'000);
  EnergyMeter m = EnergyMeter::open(energy_roots(dir));
  CHECK(m.source() == EnergyMeter::Source::Battery);
  CHECK(m.min_window_s() > 30.0);
  const auto watts = m.watts_now();
  CHECK(watts.has_value() && std::abs(*watts - 20.0) < 1e-9);

  // The gauge refreshes at 10 s, 40 s and 70 s; in between it repeats the old value.
  // 20 W is 1/180 Wh per second.
  const auto at = [&](double t, double wh_used) {
    write_battery(dir, "Discharging", 40'000'000 - static_cast<long long>(wh_used * 1e6), 20'000'000);
    m.sample_at(t);
  };
  m.sample_at(0.0);
  at(10.0, 10.0 / 180);
  m.sample_at(20.0);
  CHECK(!m.joules_between(0.0, 20.0).has_value());  // one refresh is not a rate
  at(40.0, 40.0 / 180);
  at(70.0, 70.0 / 180);
  m.sample_at(80.0);
  // 20 W between the refreshes at 10 s and 70 s, applied to the whole 80 s.
  const auto used = m.joules_between(0.0, 80.0);
  CHECK(used.has_value() && std::abs(*used - 1600.0) < 2.0);
  // A stretch holding only the refreshes at 40 s and 70 s still spans enough.
  const auto tail = m.joules_between(30.0, 80.0);
  CHECK(tail.has_value() && std::abs(*tail - 1000.0) < 2.0);
  CHECK(!m.joules_between(60.0, 80.0).has_value());
}

TEST(energy_stops_when_the_charger_is_connected) {
  TempDir dir;
  write_battery(dir, "Charging", 40'000'000, 20'000'000);
  EnergyMeter plugged = EnergyMeter::open(energy_roots(dir));
  CHECK(!plugged.available());
  CHECK(plugged.note().find("charger") != std::string::npos);

  write_battery(dir, "Discharging", 40'000'000, 20'000'000);
  EnergyMeter m = EnergyMeter::open(energy_roots(dir));
  m.sample_at(0.0);
  write_battery(dir, "Discharging", 39'900'000, 20'000'000);
  m.sample_at(10.0);
  write_battery(dir, "Charging", 39'950'000, 20'000'000);
  m.sample_at(30.0);
  write_battery(dir, "Discharging", 39'700'000, 20'000'000);
  m.sample_at(50.0);
  write_battery(dir, "Discharging", 39'500'000, 20'000'000);
  m.sample_at(90.0);
  write_battery(dir, "Discharging", 39'300'000, 20'000'000);
  m.sample_at(120.0);
  CHECK(!m.joules_between(0.0, 120.0).has_value());  // the charger was in for part of it
  // After it was pulled again. The value found at 50 s is of unknown age, so the rate
  // comes from the refreshes at 90 s and 120 s: 0.2 Wh in 30 s is 24 W.
  const auto after = m.joules_between(40.0, 120.0);
  CHECK(after.has_value() && std::abs(*after - 24.0 * 80) < 1.0);
}

TEST(energy_rescales_a_virtual_battery) {
  // Hyper-V (and so WSL2) shows the host's battery as a 5 Wh pack. The real one here holds
  // 66.62 Wh, so every value is 13.324 times too small.
  const auto pack = [](const TempDir& dir, long long energy_uwh) {
    write_battery(dir, "Discharging", energy_uwh, 2'181'000, "Microsoft Hyper-V Virtual Battery");
    dir.write("sys/class/power_supply/BAT0/energy_full", "5000000");
  };
  {
    TempDir dir;
    pack(dir, 4'395'000);
    EnergyMeter m = EnergyMeter::open(energy_roots(dir, 66.62));
    const auto watts = m.watts_now();
    CHECK(watts.has_value() && std::abs(*watts - 29.06) < 0.01);  // what Windows itself reported
    m.sample_at(0.0);
    pack(dir, 4'390'000);
    m.sample_at(5.0);
    pack(dir, 4'360'000);  // 30 mWh nominal in 40 s
    m.sample_at(45.0);
    const auto used = m.joules_between(0.0, 50.0);
    // 0.030 Wh x 13.324 x 3600 J/Wh over 40 s is 35.97 W; 50 s of that.
    CHECK(used.has_value() && std::abs(*used - 35.97 * 50) < 1.0);
  }
  {
    TempDir dir;
    pack(dir, 4'395'000);
    EnergyMeter m = EnergyMeter::open(energy_roots(dir));  // Windows cannot be asked
    m.sample_at(0.0);
    pack(dir, 4'390'000);
    m.sample_at(5.0);
    pack(dir, 4'360'000);
    m.sample_at(45.0);
    CHECK(!m.joules_between(0.0, 50.0).has_value());  // better no number than one 13 times off
    CHECK(m.note().find("COREPILOT_BATTERY_WH") != std::string::npos);
  }
}

TEST(energy_absent_without_any_source) {
  TempDir dir;
  dir.write("sys/class/power_supply/AC/type", "Mains");
  EnergyMeter m = EnergyMeter::open(energy_roots(dir));
  CHECK(!m.available());
  CHECK(m.scope() == "not measured");
  m.sample_at(1.0);
  CHECK(!m.joules_between(0.0, 100.0).has_value());
}

// ------------------------------------------------------------------ processes

TEST(spawn_and_reap) {
  SpawnSpec ok;
  ok.argv = {"/bin/sh", "-c", "test \"$COREPILOT_TEST\" = hello"};
  ok.env = {{"COREPILOT_TEST", "hello"}};
  Child a = spawn(ok);
  CHECK(a.pidfd.valid());
  const ExitStatus sa = reap(a);
  CHECK(sa.ok());
  CHECK(sa.elapsed_s >= 0 && sa.max_rss_kb > 0);

  SpawnSpec bad;
  bad.argv = {"/bin/sh", "-c", "exit 7"};
  Child b = spawn(bad);
  const ExitStatus sb = reap(b);
  CHECK(!sb.ok() && sb.exit_code == 7 && sb.term_signal == 0);

  SpawnSpec killed;
  killed.argv = {"/bin/sh", "-c", "kill -9 $$"};
  Child c = spawn(killed);
  CHECK(reap(c).term_signal == 9);

  SpawnSpec missing;
  missing.argv = {"/definitely/not/a/program"};
  CHECK_THROWS(spawn(missing));
}

TEST(spawn_redirects_output_and_pins) {
  TempDir dir;
  const std::string out = (dir.path / "out.log").string();
  const int cpu = discover_topology().usable_cpus().back();
  SpawnSpec spec;
  spec.argv = {"/bin/sh", "-c", "grep Cpus_allowed_list /proc/self/status; echo to-stderr >&2"};
  spec.output_path = out;
  spec.cpus = {cpu};
  spec.null_stdin = true;
  Child child = spawn(spec);
  CHECK(reap(child).ok());
  const std::string text = read_text(out).value_or("");
  CHECK(text.find("Cpus_allowed_list:\t" + std::to_string(cpu) + "\n") != std::string::npos);
  CHECK(text.find("to-stderr") != std::string::npos);
}

TEST(software_counters_follow_the_child) {
  if (!probe_perf().software) {
    std::fprintf(stderr, "  (skipped: perf software events unavailable)\n");
    return;
  }
  SpawnSpec spec;
  // Burn CPU in a grandchild, to check counters are inherited across fork.
  spec.argv = {"/bin/sh", "-c", "(i=0; while [ $i -lt 200000 ]; do i=$((i+1)); done)"};
  spec.output_path = "/dev/null";
  Child child = spawn(spec);
  CHECK(child.perf.any());
  const ExitStatus st = reap(child);
  CHECK(st.ok());
  const auto task_clock = st.perf.get(Counter::TaskClockNs);
  CHECK(task_clock.has_value());
  // Counted CPU time should be close to what rusage reports for the tree.
  if (task_clock) {
    const double counted = static_cast<double>(*task_clock) * 1e-9;
    const double rusage = st.user_s + st.sys_s;
    CHECK(counted > 0.3 * rusage && counted < 3.0 * rusage + 0.05);
  }
}

// ------------------------------------------------------------------ executor

JobSet sleep_jobs(size_t count, const std::string& command) {
  JobSet set;
  set.name = "test";
  for (size_t i = 0; i < count; ++i) set.jobs.push_back(Job{{"/bin/sh", "-c", command}, command});
  return set;
}

std::vector<size_t> all_ids(const JobSet& set) {
  std::vector<size_t> ids(set.jobs.size());
  std::iota(ids.begin(), ids.end(), size_t{0});
  return ids;
}

TEST(executor_runs_jobs_concurrently) {
  const Topology topo = discover_topology();
  const JobSet jobs = sleep_jobs(6, "sleep 0.2");
  ExecOptions opts;
  opts.progress = false;
  Executor exec(topo, jobs, opts);
  const auto ids = all_ids(jobs);
  const WaveStats s = exec.run_wave({3, 1}, ids, "test");
  CHECK(s.launched == 6 && s.succeeded == 6 && s.failed == 0);
  // Two rounds of three sleeps: about 0.4s, far from the 1.2s a serial run would take.
  CHECK(s.wall_s > 0.35 && s.wall_s < 1.0);
  CHECK(exec.results().size() == 6);
  CHECK(!exec.interrupted());
}

TEST(executor_passes_threads_and_writes_logs) {
  TempDir dir;
  const Topology topo = discover_topology();
  JobSet jobs = sleep_jobs(2, "echo threads=$OMP_NUM_THREADS job=$COREPILOT_JOB_INDEX arg={threads}");
  ExecOptions opts;
  opts.progress = false;
  opts.log_dir = (dir.path / "logs").string();
  Executor exec(topo, jobs, opts);
  const auto ids = all_ids(jobs);
  CHECK(exec.run_wave({2, 3}, ids, "test").succeeded == 2);
  CHECK(read_text((dir.path / "logs/job-0000.log").string()).value_or("") == "threads=3 job=0 arg=3");
  CHECK(read_text((dir.path / "logs/job-0001.log").string()).value_or("") == "threads=3 job=1 arg=3");
}

TEST(executor_counts_failures_and_timeouts) {
  const Topology topo = discover_topology();
  JobSet jobs = sleep_jobs(1, "exit 3");
  jobs.jobs.push_back(Job{{"/no/such/binary"}, "/no/such/binary"});
  jobs.jobs.push_back(Job{{"/bin/sh", "-c", "sleep 30"}, "sleep 30"});
  jobs.jobs.push_back(Job{{"/bin/sh", "-c", "true"}, "true"});
  ExecOptions opts;
  opts.progress = false;
  opts.timeout_s = 0.5;
  Executor exec(topo, jobs, opts);
  const auto ids = all_ids(jobs);
  const WaveStats s = exec.run_wave({4, 1}, ids, "test");
  CHECK(s.launched == 4 && s.succeeded == 1 && s.failed == 3);
  CHECK(s.wall_s < 5.0);
  bool saw_timeout = false, saw_start_error = false;
  for (const auto& r : exec.results()) {
    saw_timeout = saw_timeout || r.timed_out;
    saw_start_error = saw_start_error || !r.error.empty();
  }
  CHECK(saw_timeout && saw_start_error);
}

TEST(executor_abandons_slow_waves) {
  const Topology topo = discover_topology();
  JobSet jobs = sleep_jobs(1, "true");
  for (int i = 0; i < 4; ++i) jobs.jobs.push_back(Job{{"/bin/sh", "-c", "sleep 30"}, "sleep 30"});
  ExecOptions opts;
  opts.progress = false;
  Executor exec(topo, jobs, opts);
  const auto ids = all_ids(jobs);
  WaveOptions wave;
  wave.give_up_after_s = 0.5;
  const WaveStats s = exec.run_wave({3, 1}, ids, "test", wave);
  CHECK(s.abandoned);
  CHECK(s.wall_s < 3.0);
  // The quick job is a real result; the four sleeps are handed back, not counted as failures.
  CHECK(s.succeeded == 1 && s.failed == 0);
  CHECK(s.unfinished.size() == 4);
  CHECK(exec.results().size() == 1);
  CHECK(!exec.interrupted());
}

TEST(cgroup_paths_and_sources) {
  // Where a login shell starts, and nowhere else, corepilot may move itself to a scope.
  CHECK(cgroup_is_plain_session("/init.scope"));
  CHECK(cgroup_is_plain_session("/user.slice/user-1000.slice/session-3.scope"));
  CHECK(cgroup_is_plain_session("/user.slice/user-0.slice/session-c12.scope"));
  CHECK(!cgroup_is_plain_session("/"));
  CHECK(!cgroup_is_plain_session(""));
  CHECK(!cgroup_is_plain_session("/user.slice/user-1000.slice/user@1000.service/app.slice/run-r1.scope"));
  CHECK(!cgroup_is_plain_session("/user.slice/user-1000.slice/session-3.scope/sub"));
  CHECK(!cgroup_is_plain_session("/user.slice/user-abc.slice/session-3.scope"));
  CHECK(!cgroup_is_plain_session("/system.slice/slurmstepd.scope/job_12"));
  CHECK(!cgroup_is_plain_session("/docker/0123456789abcdef"));

  const auto command = scope_command({"/usr/bin/corepilot", "sweep", "--jobs", "a b.json"});
  CHECK(command.size() == 11 && command[0] == "systemd-run" && command[6] == "--");
  CHECK(command[5] == "Delegate=yes" && command[7] == "/usr/bin/corepilot" && command[10] == "a b.json");

  // Which unit to ask systemd about, and which systemd.
  const auto in_user = cgroup_unit("/user.slice/user-1000.slice/user@1000.service/app.slice/run-r1.scope/corepilot-5/jobs");
  CHECK(in_user && in_user->name == "run-r1.scope" && in_user->of_user_manager);
  const auto in_system = cgroup_unit("/system.slice/batch.service");
  CHECK(in_system && in_system->name == "batch.service" && !in_system->of_user_manager);
  const auto session = cgroup_unit("/user.slice/user-1000.slice/session-3.scope");
  CHECK(session && session->name == "session-3.scope" && !session->of_user_manager);
  const auto manager = cgroup_unit("/user.slice/user-1000.slice/user@1000.service/init.scope");
  CHECK(manager && manager->name == "init.scope" && manager->of_user_manager);
  CHECK(!cgroup_unit("/docker/0123456789abcdef"));
  CHECK(!cgroup_unit("/"));
  CHECK(!cgroup_is_delegated("/sys/fs/cgroup/no-such-group"));

  // A group's own files: its pressure, and the counters that stand in for swap traffic.
  TempDir tmp;
  const std::string dir = tmp.path.string();
  CHECK(!read_memory_reading(cgroup_pressure(dir)));
  tmp.write("memory.pressure", "some avg10=1.00 avg60=0.00 avg300=0.00 total=700\nfull avg10=0.00 avg60=0.00 avg300=0.00 total=1\n");
  tmp.write("io.pressure", "some avg10=0.00 avg60=0.00 avg300=0.00 total=900\n");
  tmp.write("cpu.pressure", "some avg10=0.00 avg60=0.00 avg300=0.00 total=50\n");
  // Without memory accounting in the group, the machine's counters stand in.
  CHECK(cgroup_pressure(dir).counters == "/proc/vmstat" && cgroup_pressure(dir).in_key == "pswpin");
  tmp.write("memory.stat", "anon 4096\nfile 0\npgsteal 12\npgscan 40\nworkingset_refault_anon 5\nworkingset_refault_file 3\n");
  const PressureSource source = cgroup_pressure(dir);
  CHECK(source.counters == dir + "/memory.stat");
  const auto reading = read_memory_reading(source);
  CHECK(reading && reading->memory_us == 700 && reading->io_us == 900);
  CHECK(reading && reading->swapins == 5 && reading->swapouts == 12);
  const PressureTotals totals = read_pressure_totals(source);
  CHECK(totals.cpu_us && *totals.cpu_us == 50 && totals.memory_us && *totals.memory_us == 700);
}

// Jobs that each hold 40 MB for a little over half a second: tail keeps what it has read
// until its input ends. The memory is there before the job has done any work to speak of,
// and does not change after. A job that grew bit by bit, with lulls, was sometimes taken for
// a smaller one on a slow or busy machine, and more were started than these tests allow.
std::string big_job(const std::string& hold_s) {
  return "{ head -c 40000000 /dev/zero; i=0; while [ $i -lt 60000 ]; do i=$((i+1)); done; sleep " + hold_s +
         "; } | tail -c 40000000 > /dev/null";
}
const std::string kBigJob = big_job("0.6");
// The same for longer, for tests in which it must be seen while it runs: where a reading of
// /proc takes long, the next one waits, for a second or more on a slow machine.
const std::string kLongBigJob = big_job("2");

// What a sweep does with the memory its running jobs hold, wherever that is read.
void check_running_jobs_are_measured(const Topology& topo, const ExecOptions& opts) {
  {
    // Jobs of unknown size and room for two at the most: one is started and measured
    // before the others, so they are never all running together.
    const JobSet jobs = sleep_jobs(4, kBigJob);
    ExecOptions tight = opts;
    tight.memory_free_kb = 140'000;
    Executor exec(topo, jobs, tight);
    const WaveStats s = exec.run_wave({4, 1}, all_ids(jobs), "test");
    CHECK(s.succeeded == 4 && s.failed == 0);
    CHECK(exec.largest_job_kb() >= 30'000);
    CHECK(s.max_rss_kb >= 30'000);
    CHECK(s.memory_fit >= 1 && s.memory_fit <= 3);
    CHECK(s.wall_s >= 1.1);  // all four at once would take about 0.8 s
  }
  {
    // Jobs that do nothing for their first half second: holding next to nothing for that
    // long is not taken for having stopped growing, so they are not all let go. (On a very
    // busy machine one too many may be, and is paused. With all four running, two at least
    // would have to be.)
    const JobSet jobs = sleep_jobs(4, "sleep 0.5; " + kBigJob);
    ExecOptions tight = opts;
    tight.memory_free_kb = 140'000;
    Executor exec(topo, jobs, tight);
    const WaveStats s = exec.run_wave({4, 1}, all_ids(jobs), "test");
    CHECK(s.succeeded == 4 && s.failed == 0);
    CHECK(s.paused_for_use <= 1);
    CHECK(s.memory_fit >= 1 && s.memory_fit <= 3);
  }
  {
    // A remembered size that is far too small lets all four start; when they grow past
    // what fits, the newest are paused, and all of them finish.
    const JobSet jobs = sleep_jobs(4, kLongBigJob);
    ExecOptions wrong = opts;
    wrong.memory_free_kb = 140'000;
    wrong.expected_job_kb = 1'000;
    Executor exec(topo, jobs, wrong);
    const WaveStats s = exec.run_wave({4, 1}, all_ids(jobs), "test");
    CHECK(s.succeeded == 4 && s.failed == 0);
    CHECK(s.paused_for_use >= 1);
  }
  {
    // One large job among many small ones holds the others back while it runs, and not
    // after: one at a time, the small ones alone would take 3.6 s.
    JobSet jobs;
    jobs.name = "test";
    for (int i = 0; i < 13; ++i) {
      const std::string command = i == 0 ? kBigJob : std::string("sleep 0.3");
      jobs.jobs.push_back(Job{{"/bin/sh", "-c", command}, command});
    }
    ExecOptions tight = opts;
    tight.memory_free_kb = 60'000;
    Executor exec(topo, jobs, tight);
    const WaveStats s = exec.run_wave({4, 1}, all_ids(jobs), "test");
    CHECK(s.succeeded == 13 && s.failed == 0);
    CHECK(exec.largest_job_kb() >= 30'000 && exec.typical_job_kb() < 15'000);
    CHECK(exec.memory_fit() >= 3);
    CHECK(s.wall_s < 3.6);
  }
  {
    // Large jobs among small ones that are started together, because nothing told them
    // apart: those that do not fit are paused, and all of them finish.
    JobSet jobs;
    jobs.name = "test";
    for (int i = 0; i < 11; ++i) {
      const std::string command = i >= 5 && i < 8 ? kLongBigJob : std::string("sleep 0.1");
      jobs.jobs.push_back(Job{{"/bin/sh", "-c", command}, command});
    }
    ExecOptions tight = opts;
    tight.memory_free_kb = 60'000;
    Executor exec(topo, jobs, tight);
    const WaveStats s = exec.run_wave({4, 1}, all_ids(jobs), "test");
    CHECK(s.succeeded == 11 && s.failed == 0);
    CHECK(s.paused_for_use >= 1);
  }
  {
    // With the same room and plenty of it, nothing waits and nothing is paused.
    const JobSet jobs = sleep_jobs(4, kLongBigJob);
    ExecOptions roomy = opts;
    roomy.memory_free_kb = 8'000'000;
    Executor exec(topo, jobs, roomy);
    const WaveStats s = exec.run_wave({4, 1}, all_ids(jobs), "test");
    CHECK(s.succeeded == 4 && s.paused_for_use == 0 && s.memory_fit == 0);
    CHECK(s.wall_s < 6.0);  // one at a time they would take more than 8 s
  }
}

TEST(job_use_from_proc) {
  // A made-up /proc. Job 100 is a shell (its name chosen to confuse) with a child, a
  // grandchild that left the process group, and one that lost its parent but not its
  // group; job 200 is a single process; 300 is someone else's.
  TempDir tmp;
  const auto process = [&](int pid, const std::string& name, int parent, int group, int ticks, long anon_kb,
                           long swap_kb, long share_kb) {
    const std::string dir = std::to_string(pid) + "/";
    tmp.write(dir + "stat", std::format("{} ({}) S {} {} {} 0 -1 4194304 1 2 3 4 {} 1 900 900 20 0 1 0 5", pid, name,
                                        parent, group, group, ticks));
    tmp.write(dir + "status", std::format("Name:\t{}\nVmRSS:\t  999999 kB\nRssAnon:\t  {} kB\nRssFile:\t  5000 kB\n"
                                          "RssShmem:\t  10 kB\nVmSwap:\t  {} kB", name, anon_kb, swap_kb));
    if (share_kb >= 0) {
      tmp.write(dir + "smaps_rollup", std::format("5500-7fff ---p 0 00:00 0 [rollup]\nRss: 999999 kB\nPss: 999999 kB\n"
                                                  "Pss_Anon: {} kB\nPss_Shmem: 0 kB\nSwapPss: 5 kB", share_kb));
    }
  };
  process(1, "init", 0, 1, 7, 100, 0, -1);
  process(100, "sh) S 1 (x", 1, 100, 9, 500, 0, -1);
  process(101, "python3", 100, 100, 19, 100'000, 0, 40'000);
  process(102, "worker", 101, 102, 29, 100'000, 20, 40'000);
  process(103, "stray", 1, 100, 39, 200, 0, -1);
  process(200, "solo", 1, 200, 49, 300'000, 1'000, 1);
  process(300, "other", 1, 300, 59, 700'000, 0, -1);
  const std::string proc = tmp.path.string();
  const auto use = read_job_use({100, 200, 400}, proc);
  CHECK(use.size() == 2 && use.contains(100) && use.contains(200));
  if (use.size() == 2) {
    // The two sizeable ones at their share, the small ones at their own figure.
    CHECK(use.at(100).processes == 4);
    CHECK(use.at(100).memory_kb == 510 + 40'005 + 40'005 + 210);
    const long hz = sysconf(_SC_CLK_TCK);
    CHECK(use.at(100).cpu_usec == 100LL * 1'000'000 / hz);
    // One process shares with nobody: its own figure, swap included.
    CHECK(use.at(200).processes == 1 && use.at(200).memory_kb == 301'010);
  }
  CHECK(read_job_use({100}, proc + "/absent").empty());
  CHECK(read_job_use({}, proc).empty());

  // For real: this process counts itself, and has used some CPU time or none.
  const pid_t group = getpgrp();
  const auto real = read_job_use({group});
  CHECK(real.contains(group) && real.at(group).memory_kb > 0 && real.at(group).processes >= 1);
}

TEST(executor_measures_running_jobs_without_groups) {
  const Topology topo = discover_topology();
  ExecOptions opts;
  opts.progress = false;
  check_running_jobs_are_measured(topo, opts);
  {
    // One process holding 40 MB and three forked from it, which share it: 40 MB, not 160.
    const JobSet jobs = sleep_jobs(1, "x=$(head -c 40000000 /dev/zero | tr '\\0' a); "
                                      "(sleep 0.5; :) & (sleep 0.5; :) & (sleep 0.5; :) & wait");
    ExecOptions roomy = opts;
    roomy.memory_free_kb = 8'000'000;
    Executor exec(topo, jobs, roomy);
    CHECK(exec.run_wave({1, 1}, all_ids(jobs), "test").succeeded == 1);
    CHECK(exec.largest_job_kb() >= 30'000 && exec.largest_job_kb() < 100'000);
  }
  {
    // Two processes of 40 MB each that share nothing: a job of 80 MB, though no process
    // of it was larger than 40.
    const JobSet jobs = sleep_jobs(1, "sh -c \"$BIG_JOB\" & sh -c \"$BIG_JOB\" & wait");
    ExecOptions roomy = opts;
    roomy.memory_free_kb = 8'000'000;
    setenv("BIG_JOB", kBigJob.c_str(), 1);
    Executor exec(topo, jobs, roomy);
    const WaveStats s = exec.run_wave({1, 1}, all_ids(jobs), "test");
    unsetenv("BIG_JOB");
    CHECK(s.succeeded == 1 && s.max_rss_kb >= 70'000);
  }
}

// Needs a control group that is ours to divide: run inside
// `systemd-run --user --scope -p Delegate=yes`, as scripts/e2e.sh does. Elsewhere it says
// so and checks nothing.
TEST(cgroup_jobs_are_paused_and_stopped_whole) {
  const std::string path = own_cgroup_path();
  const std::string base = "/sys/fs/cgroup" + (path == "/" ? std::string() : path);
  if (path.empty() || !cgroup_is_delegated(base)) {
    std::printf("     (not in a delegated control group: nothing checked)\n");
    return;
  }
  const Topology topo = discover_topology();
  TempDir tmp;
  std::string sweep_dir;
  {
    std::string why;
    const auto group = SweepCgroup::create(base, &why);
    CHECK(group != nullptr);
    if (!group) {
      std::printf("     %s\n", why.c_str());
      return;
    }
    sweep_dir = group->dir();
    CHECK(own_cgroup_path() == path + "/" + std::filesystem::path(sweep_dir).filename().string() + "/supervisor");
    CHECK(std::filesystem::exists(group->jobs_dir() + "/cgroup.kill"));

    ExecOptions opts;
    opts.progress = false;
    opts.cgroup = group.get();
    {
      // A job that starts a process outside its process group, then outstays its timeout.
      // Signals to the job's process group would miss that process; killing its control
      // group does not.
      const std::string pid_file = (tmp.path / "escaped").string();
      const JobSet jobs = sleep_jobs(1, "setsid sleep 300 & echo $! > " + pid_file + "; sleep 300");
      ExecOptions timed = opts;
      timed.timeout_s = 0.3;
      Executor exec(topo, jobs, timed);
      const WaveStats s = exec.run_wave({1, 1}, all_ids(jobs), "test");
      CHECK(s.failed == 1 && s.succeeded == 0);
      std::ifstream in(pid_file);
      long escaped = 0;
      in >> escaped;
      CHECK(escaped > 1);
      bool gone = false;
      for (int i = 0; i < 50 && !gone; ++i) {
        gone = escaped > 1 && kill(static_cast<pid_t>(escaped), 0) != 0;
        if (!gone) usleep(20'000);
      }
      CHECK(gone);
      if (!gone && escaped > 1) kill(static_cast<pid_t>(escaped), SIGKILL);  // ours: do not leave it
    }
    {
      // Paused under (stand-in) memory pressure by freezing, and continued: nothing lost.
      const std::string psi = (tmp.path / "psi").string();
      std::filesystem::create_directories(psi);
      tmp.write("psi/memory", "some avg10=0.00 avg60=0.00 avg300=0.00 total=0");
      const JobSet jobs = sleep_jobs(
          8, "printf 'some avg10=0.00 avg60=0.00 avg300=0.00 total=%s\\n' $(($(date +%s%N) / 1000)) > " + psi +
                 "/memory.$$ && mv " + psi + "/memory.$$ " + psi + "/memory; sleep 0.4");
      ExecOptions pressed = opts;
      pressed.pressure_dir = psi;
      pressed.pressure.interval_s = 0.1;
      Executor exec(topo, jobs, pressed);
      const WaveStats s = exec.run_wave({4, 1}, all_ids(jobs), "test");
      CHECK(s.succeeded == 8 && s.failed == 0);
      CHECK(s.paused >= 1 && s.fewest_at_once >= 1 && s.fewest_at_once <= 3);
    }
    // A job's memory, read from its group while it runs.
    CHECK(group->accounts_memory());
    check_running_jobs_are_measured(topo, opts);
    {
      // A hard limit on each job: the two that need more are killed, alone.
      JobSet jobs;
      jobs.name = "test";
      for (const std::string& command : {kBigJob, std::string("true"), kBigJob, std::string("sleep 0.1")}) {
        jobs.jobs.push_back(Job{{"/bin/sh", "-c", command}, command});
      }
      ExecOptions limited = opts;
      limited.job_memory_limit_kb = 16'000;
      Executor exec(topo, jobs, limited);
      const WaveStats s = exec.run_wave({2, 1}, all_ids(jobs), "test");
      CHECK(s.succeeded == 2 && s.failed == 2 && s.over_memory == 2);
      for (const JobResult& r : exec.results()) {
        const bool greedy = r.job == 0 || r.job == 2;
        CHECK(r.over_memory == greedy && r.ok() == !greedy);
      }
    }
    {
      // With no stand-in, pressure is read from the jobs' own group.
      const JobSet jobs = sleep_jobs(2, "sleep 0.05");
      Executor exec(topo, jobs, opts);
      CHECK(exec.pressure_source().memory == group->jobs_dir() + "/memory.pressure");
      CHECK(read_memory_reading(exec.pressure_source()).has_value());
      const WaveStats s = exec.run_wave({2, 1}, all_ids(jobs), "test");
      CHECK(s.succeeded == 2);
    }
  }
  // Afterwards we are back where we were and the sweep's groups are gone.
  CHECK(own_cgroup_path() == path);
  CHECK(!std::filesystem::exists(sweep_dir));
}

TEST(jobs_that_fit_in_memory) {
  CHECK(jobs_that_fit(0, 300) == 0);     // free memory unknown
  CHECK(jobs_that_fit(1000, 0) == 0);    // no job has finished yet
  CHECK(jobs_that_fit(1000, 300) == 2);  // 850 of the 1000 may be used
  CHECK(jobs_that_fit(1000, 425) == 2);
  CHECK(jobs_that_fit(1000, 426) == 1);
  CHECK(jobs_that_fit(1000, 5000) == 1); // never none
  CHECK(jobs_that_fit(800 * 1024, 300 * 1024) == 2);

  // The size to expect: three quarters of the jobs were no larger.
  CHECK(typical_job_size({}) == 0);
  CHECK(typical_job_size({300}) == 300);
  CHECK(typical_job_size({600, 50}) == 600);          // too few to say which is usual
  CHECK(typical_job_size({600, 50, 50, 50}) == 50);
  CHECK(typical_job_size({50, 600, 50, 600}) == 600);  // large ones are common
  CHECK(typical_job_size({5, 3, 8, 1, 7, 2, 6, 4}) == 6);
}

TEST(executor_starts_no_more_jobs_than_fit) {
  const Topology topo = discover_topology();
  const JobSet jobs = sleep_jobs(6, "sleep 0.2");
  const auto ids = all_ids(jobs);
  ExecOptions opts;
  opts.progress = false;
  opts.heed_memory_pressure = false;
  opts.memory_free_kb = 1;  // room for one job, whatever its size
  {
    // One starts, nothing being known, and there is no room for a second beside it: all
    // six run one at a time.
    Executor exec(topo, jobs, opts);
    CHECK(exec.memory_fit() == 0);
    const WaveStats s = exec.run_wave({3, 1}, ids, "test");
    CHECK(s.succeeded == 6 && s.failed == 0);
    CHECK(s.memory_fit == 1 && s.paused == 0);
    CHECK(s.wall_s > 0.75);
    CHECK(exec.largest_job_kb() > 0 && exec.memory_fit() == 1);
    // The next wave starts one at a time from its first job.
    const WaveStats again = exec.run_wave({3, 1}, std::span(ids).first(3), "test");
    CHECK(again.succeeded == 3 && again.memory_fit == 1 && again.wall_s > 0.55);
  }
  {
    // A size remembered from an earlier sweep stands in until a job has finished here.
    ExecOptions told = opts;
    told.expected_job_kb = 50'000;
    Executor exec(topo, jobs, told);
    CHECK(exec.memory_fit() == 1);
    const WaveStats s = exec.run_wave({3, 1}, std::span(ids).first(3), "test");
    CHECK(s.succeeded == 3 && s.memory_fit == 1 && s.wall_s > 0.55);
  }
  {
    // Told not to, it keeps three at once, though it still knows how many fit.
    ExecOptions loose = opts;
    loose.fit_to_memory = false;
    Executor exec(topo, jobs, loose);
    const WaveStats s = exec.run_wave({3, 1}, ids, "test");
    CHECK(s.succeeded == 6 && s.memory_fit == 0);
    CHECK(exec.memory_fit() == 1);
  }
  {
    // Plenty of room: nothing is held back.
    ExecOptions roomy = opts;
    roomy.memory_free_kb = uint64_t{1} << 40;
    Executor exec(topo, jobs, roomy);
    const WaveStats s = exec.run_wave({3, 1}, ids, "test");
    CHECK(s.succeeded == 6 && s.memory_fit == 0);
  }
}

TEST(executor_runs_fewer_jobs_under_memory_pressure) {
  const Topology topo = discover_topology();
  TempDir tmp;
  const std::string dir = tmp.path.string();
  const std::string calm = "some avg10=0.00 avg60=0.00 avg300=0.00 total=0";
  tmp.write("memory", calm);
  // Every job, as it starts, writes the time into the stand-in pressure file, as
  // microseconds of stall: while jobs keep starting, the stall grows as fast as time passes.
  const JobSet jobs = sleep_jobs(
      12, "printf 'some avg10=0.00 avg60=0.00 avg300=0.00 total=%s\\n' $(($(date +%s%N) / 1000)) > " + dir +
              "/memory.$$ && mv " + dir + "/memory.$$ " + dir + "/memory; sleep 0.4");
  const auto ids = all_ids(jobs);
  ExecOptions opts;
  opts.progress = false;
  opts.pressure_dir = dir;
  opts.pressure.interval_s = 0.1;
  {
    Executor exec(topo, jobs, opts);
    const WaveStats s = exec.run_wave({4, 1}, ids, "test");
    CHECK(s.succeeded == 12 && s.failed == 0 && s.unfinished.empty());  // slower, but nothing is lost
    CHECK(s.fewest_at_once >= 1 && s.fewest_at_once <= 3);
    CHECK(s.memory_stall > 0.5);
    CHECK(s.paused >= 1);  // four had started together: one of them had to wait
  }
  {
    // Told not to heed it, the same wave keeps four at once.
    tmp.write("memory", calm);
    ExecOptions deaf = opts;
    deaf.heed_memory_pressure = false;
    Executor exec(topo, jobs, deaf);
    const WaveStats s = exec.run_wave({4, 1}, ids, "test");
    CHECK(s.succeeded == 12 && s.fewest_at_once == 0 && s.paused == 0);
  }
  {
    // No pressure file at all (an old kernel): nothing changes.
    ExecOptions none = opts;
    none.pressure_dir = dir + "/absent";
    const JobSet quick = sleep_jobs(4, "sleep 0.05");
    Executor exec2(topo, quick, none);
    const WaveStats s = exec2.run_wave({4, 1}, all_ids(quick), "test");
    CHECK(s.succeeded == 4 && s.fewest_at_once == 0);
  }
}

TEST(executor_stops_early_on_request) {
  const Topology topo = discover_topology();
  const JobSet jobs = sleep_jobs(10, "sleep 0.1");
  ExecOptions opts;
  opts.progress = false;
  Executor exec(topo, jobs, opts);
  const auto ids = all_ids(jobs);
  WaveOptions wave;
  wave.stop_early = [](const WaveStats& s, double) { return s.succeeded >= 4; };
  const WaveStats s = exec.run_wave({2, 1}, ids, "test", wave);
  CHECK(s.stopped_early && !s.abandoned);
  // Jobs already running finish; nothing is killed, and the rest are handed back.
  CHECK(s.failed == 0);
  CHECK(s.succeeded >= 4 && s.succeeded <= 5);
  CHECK(s.succeeded + s.unfinished.size() == 10);
}

TEST(replacing_thin_evidence_changes_the_choice) {
  SuccessiveHalving::Params p;
  p.total_jobs = 100;
  SuccessiveHalving search({{8, 1}, {1, 4}}, p);
  search.report({1, 4}, 1, 1, 0.1);   // one lucky job: 10 jobs/s
  search.report({8, 1}, 8, 8, 1.0);   // 8 jobs/s
  CHECK(search.best() == (ExecConfig{1, 4}));
  const Arm* rival = search.rival({1, 4});
  CHECK(rival && rival->cfg == (ExecConfig{8, 1}) && !rival->solid());  // one wave is thin evidence
  search.replace({1, 4}, 4, 2.0);     // a longer run shows it is really 2 jobs/s
  CHECK(search.best() == (ExecConfig{8, 1}));
  rival = search.rival({8, 1});
  CHECK(rival && rival->cfg == (ExecConfig{1, 4}) && rival->solid());
  CHECK(search.rival({9, 9}) != nullptr);
}

TEST(executor_stops_whole_job_trees_on_hangup) {
  TempDir dir;
  const std::string marker = (dir.path / "pid").string();
  const Topology topo = discover_topology();
  // The job starts a grandchild, then hangs up on the executor (its parent), the way a
  // closed terminal would. The grandchild shares the job's process group.
  const JobSet jobs = sleep_jobs(1, "sleep 30 & echo $! > " + marker + "; kill -HUP $PPID; wait");
  ExecOptions opts;
  opts.progress = false;
  Executor exec(topo, jobs, opts);
  const auto ids = all_ids(jobs);
  const WaveStats s = exec.run_wave({1, 1}, ids, "test");
  CHECK(exec.interrupted());
  CHECK(s.succeeded == 0);
  CHECK(s.wall_s < 5.0);
  const auto pid = parse_int(read_text(marker).value_or(""));
  CHECK(pid.has_value());
  if (pid) {
    usleep(200'000);
    CHECK(kill(static_cast<pid_t>(*pid), 0) != 0);  // the grandchild is gone too
  }
}

TEST(executor_kills_background_children_that_ignore_the_interrupt) {
  TempDir dir;
  const std::string marker = (dir.path / "pid").string();
  const Topology topo = discover_topology();
  // A shell starts background commands with SIGINT ignored. The job's shell dies on the
  // interrupt, its background sleep does not, and must not be left running.
  const JobSet jobs = sleep_jobs(1, "sleep 30 & echo $! > " + marker + "; kill -INT $PPID; wait");
  ExecOptions opts;
  opts.progress = false;
  Executor exec(topo, jobs, opts);
  const auto ids = all_ids(jobs);
  const WaveStats s = exec.run_wave({1, 1}, ids, "test");
  CHECK(exec.interrupted());
  CHECK(s.wall_s < 5.0);
  const auto pid = parse_int(read_text(marker).value_or(""));
  CHECK(pid.has_value());
  if (pid) {
    usleep(200'000);
    CHECK(kill(static_cast<pid_t>(*pid), 0) != 0);
  }
}

TEST(executor_stops_on_sigterm) {
  const Topology topo = discover_topology();
  const JobSet jobs = sleep_jobs(4, "sleep 30");
  ExecOptions opts;
  opts.progress = false;
  Executor exec(topo, jobs, opts);
  // The signal is blocked by the executor, so it waits in the signalfd until the loop runs.
  kill(getpid(), SIGTERM);
  const auto ids = all_ids(jobs);
  const WaveStats s = exec.run_wave({2, 1}, ids, "test");
  CHECK(exec.interrupted());
  CHECK(s.launched == 2 && s.succeeded == 0);  // the other two were never started
  CHECK(s.unfinished.size() == 2);
  CHECK(s.wall_s < 5.0);
}

}  // namespace

int main(int argc, char** argv) {
  const std::string filter = argc > 1 ? argv[1] : "";
  int ran = 0, failed_tests = 0;
  for (const auto& test : registry()) {
    if (!filter.empty() && std::string(test.name).find(filter) == std::string::npos) continue;
    const int before = g_failures;
    try {
      test.fn();
    } catch (const std::exception& e) {
      ++g_failures;
      std::fprintf(stderr, "  unexpected exception: %s\n", e.what());
    }
    const bool ok = g_failures == before;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", test.name);
    ++ran;
    failed_tests += ok ? 0 : 1;
  }
  std::printf("\n%d tests, %d checks, %d failed\n", ran, g_checks, failed_tests);
  return failed_tests == 0 ? 0 : 1;
}
