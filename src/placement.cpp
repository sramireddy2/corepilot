#include "placement.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <set>
#include <tuple>

namespace corepilot {

Placement plan_placement(const Topology& topo, ExecConfig cfg) {
  const int workers = std::max(cfg.workers, 1);
  const int threads = std::max(cfg.threads, 1);
  const long need = static_cast<long>(workers) * threads;
  const auto& cores = topo.cores;
  const int n = static_cast<int>(cores.size());
  const int logical = topo.logical_count();

  Placement p;
  if (n == 0) return p;
  if (need > logical) {
    p.oversubscribed = true;
    p.summary = std::format("{} threads on {} CPUs: oversubscribed, left to the kernel scheduler", need, logical);
    return p;
  }

  // How many threads each core carries. One each; only when that is not enough do cores
  // take a second (third, ...) thread, fast cores first, dealt round-robin across cache
  // domains so the doubled-up cores are not all under one cache.
  std::vector<int> load(static_cast<size_t>(n), 1);
  long extra = need - n;
  for (int level = 2; extra > 0; ++level) {
    std::vector<std::tuple<int, int, int, int>> order;  // slow?, rank within its domain, domain, core
    std::map<int, int> seen;
    for (int c = 0; c < n; ++c) {
      const auto& core = cores[static_cast<size_t>(c)];
      if (static_cast<int>(core.cpus.size()) < level) continue;
      order.emplace_back(core.fast() ? 0 : 1, seen[core.llc]++, core.llc, c);
    }
    if (order.empty()) break;
    std::sort(order.begin(), order.end());
    for (const auto& entry : order) {
      if (extra == 0) break;
      ++load[static_cast<size_t>(std::get<3>(entry))];
      --extra;
    }
  }

  std::vector<int> free = load;
  if (need < n) {
    // Not every core is needed. Efficiency cores are the first to be left out.
    long fast = 0;
    for (const auto& core : cores) fast += core.fast() ? 1 : 0;
    if (need <= fast) {
      for (int c = 0; c < n; ++c) {
        if (!cores[static_cast<size_t>(c)].fast()) free[static_cast<size_t>(c)] = 0;
      }
    }
  }

  const auto free_cores = [&](auto&& match) {
    int count = 0;
    for (int c = 0; c < n; ++c) {
      if (free[static_cast<size_t>(c)] > 0 && match(cores[static_cast<size_t>(c)])) ++count;
    }
    return count;
  };

  std::vector<int> used_threads(static_cast<size_t>(n), 0);
  std::set<int> domains;
  p.cpus.resize(static_cast<size_t>(workers));

  for (int w = 0; w < workers; ++w) {
    int remaining = threads;
    int anchor = -1;
    std::set<int> job_domains;
    auto& set = p.cpus[static_cast<size_t>(w)];

    // Cores that carry more than one thread are shared out evenly between the jobs still
    // to be placed, so that one job is not squeezed onto half as many cores as the next.
    long doubled_left = 0;
    for (int c = 0; c < n; ++c) doubled_left += std::max(free[static_cast<size_t>(c)] - 1, 0);
    const long share = (doubled_left + (workers - w) - 1) / (workers - w);
    long job_doubled = 0;

    while (remaining > 0) {
      int best = -1;
      std::tuple<int, int, int, int, int, int, int> best_key;
      for (int c = 0; c < n; ++c) {
        if (free[static_cast<size_t>(c)] == 0) continue;
        const auto& core = cores[static_cast<size_t>(c)];
        // Taking a whole core leaves no hardware thread of it for another job to share.
        const int whole = free[static_cast<size_t>(c)] <= remaining ? 1 : 0;
        const int doubled = std::max(std::min(free[static_cast<size_t>(c)], remaining) - 1, 0);
        const int in_share = job_doubled + doubled <= share ? 1 : 0;
        std::tuple<int, int, int, int, int, int, int> key;
        if (anchor < 0) {
          // First core of a job: fast, then the emptiest cache domain, then the emptiest L2,
          // then the emptiest NUMA node (a node can hold several cache domains).
          const int in_domain = free_cores(
              [&](const PhysicalCore& o) { return o.llc == core.llc && o.fast() == core.fast(); });
          const int in_l2 = free_cores([&](const PhysicalCore& o) { return o.l2 == core.l2; });
          const int in_node = free_cores([&](const PhysicalCore& o) { return o.node == core.node; });
          key = {core.fast() ? 1 : 0, whole, in_domain, in_l2, in_share, in_node, -c};
        } else {
          // Further cores: as close to the first one as possible.
          const auto& first = cores[static_cast<size_t>(anchor)];
          key = {whole,
                 core.fast() == first.fast() ? 1 : 0,
                 core.l2 == first.l2 ? 1 : 0,
                 core.llc == first.llc ? 1 : 0,
                 core.node == first.node ? 1 : 0,
                 in_share,
                 -c};
        }
        if (best < 0 || key > best_key) {
          best = c;
          best_key = key;
        }
      }
      if (best < 0) break;  // cannot happen while need <= logical; kept as a guard

      const auto b = static_cast<size_t>(best);
      const int take = std::min(free[b], remaining);
      for (int k = 0; k < take; ++k) set.push_back(cores[b].cpus[static_cast<size_t>(used_threads[b]++)]);
      free[b] -= take;
      remaining -= take;
      job_doubled += std::max(take - 1, 0);
      if (anchor < 0) anchor = best;
      job_domains.insert(cores[b].llc);
      domains.insert(cores[b].llc);
    }
    std::sort(set.begin(), set.end());
    if (job_domains.size() > 1) ++p.split_jobs;
  }

  for (int c = 0; c < n; ++c) {
    const int used = used_threads[static_cast<size_t>(c)];
    if (used == 0) continue;
    ++p.cores_used;
    if (used > 1) ++p.smt_cores;
    if (!cores[static_cast<size_t>(c)].fast()) ++p.efficiency_cores;
  }
  p.domains_used = static_cast<int>(domains.size());

  if (p.smt_cores == 0) {
    p.summary = std::format("one thread per core on {} of {} cores", p.cores_used, n);
  } else if (p.smt_cores == p.cores_used) {
    p.summary = std::format("every hardware thread of {} of {} cores", p.cores_used, n);
  } else {
    p.summary = std::format("{} of {} cores, {} of them carrying two threads", p.cores_used, n, p.smt_cores);
  }
  if (topo.hybrid) {
    if (p.efficiency_cores == 0) p.summary += ", performance cores only";
    else if (p.efficiency_cores == p.cores_used) p.summary += ", efficiency cores only";
    else p.summary += std::format(", {} performance + {} efficiency", p.cores_used - p.efficiency_cores,
                                  p.efficiency_cores);
  }
  if (topo.llc_domains() > 1) {
    const std::string what = topo.domain_basis.empty() ? "cache domain" : topo.domain_basis;
    p.summary += std::format(", across {} of {} {}s", p.domains_used, topo.llc_domains(), what);
    if (p.split_jobs > 0) {
      p.summary += std::format(" ({} job{} more than one)", p.split_jobs, p.split_jobs == 1 ? " spans" : "s span");
    }
  }
  return p;
}

}  // namespace corepilot
