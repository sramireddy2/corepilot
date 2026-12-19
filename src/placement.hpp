#pragma once
// Where each job's threads go: turns a (workers x threads) shape into one CPU set per job.
//
// The rules, in the order they are applied:
//   1. A physical core is worth more than a second hardware thread on a busy core, so
//      every usable core gets one thread before any core gets two.
//   2. Performance cores are used before efficiency cores.
//   3. A job's threads stay together: on the same L2 cache if they can, else under the same
//      last-level cache, else on the same NUMA node, and on one kind of core. Threads of
//      one job share data, so they gain from a shared cache; unrelated jobs only evict
//      each other's data from it.
//   4. Jobs are spread out: each new job starts in the cache domain with the most free
//      cores, so two jobs do not crowd one socket or one L2 while another sits idle.
//   5. When a core must carry two threads, both go to the same job if the job needs two.

#include <string>
#include <vector>

#include "config.hpp"
#include "topology.hpp"

namespace corepilot {

struct Placement {
  std::vector<std::vector<int>> cpus;  // one CPU set per worker slot; empty when jobs are not confined
  bool oversubscribed = false;         // more threads than usable CPUs: left to the kernel
  int cores_used = 0;
  int smt_cores = 0;         // cores that carry more than one thread
  int efficiency_cores = 0;  // efficiency cores among those used
  int domains_used = 0;      // last-level cache domains with at least one job
  int split_jobs = 0;        // jobs whose threads could not all share one cache domain
  std::string summary;       // one line for the user

  bool confined() const { return !cpus.empty(); }
};

Placement plan_placement(const Topology& topo, ExecConfig cfg);

}  // namespace corepilot
