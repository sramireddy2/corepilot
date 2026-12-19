#pragma once
// An execution configuration: how many jobs run at once, and how many threads each may use.

#include <compare>
#include <string>

namespace corepilot {

struct ExecConfig {
  int workers = 1;
  int threads = 1;

  auto operator<=>(const ExecConfig&) const = default;

  int total_threads() const { return workers * threads; }
  std::string str() const { return std::to_string(workers) + "x" + std::to_string(threads); }
};

}  // namespace corepilot
