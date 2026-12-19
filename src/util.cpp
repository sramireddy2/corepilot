#include "util.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstring>
#include <ctime>
#include <format>
#include <fstream>
#include <sstream>

namespace corepilot {

Error errno_error(std::string_view what) {
  return Error(std::string(what) + ": " + std::strerror(errno));
}

std::string trim(std::string_view s) {
  // Some sysfs files end in a NUL byte after the newline.
  constexpr std::string_view ws{" \t\r\n\0", 5};
  const auto begin = s.find_first_not_of(ws);
  if (begin == std::string_view::npos) return {};
  const auto end = s.find_last_not_of(ws);
  return std::string(s.substr(begin, end - begin + 1));
}

std::vector<std::string> split(std::string_view s, char sep) {
  std::vector<std::string> out;
  size_t start = 0;
  for (;;) {
    const auto pos = s.find(sep, start);
    if (pos == std::string_view::npos) {
      out.emplace_back(s.substr(start));
      return out;
    }
    out.emplace_back(s.substr(start, pos - start));
    start = pos + 1;
  }
}

std::optional<std::string> read_text(const std::string& path) {
  std::ifstream in(path);
  if (!in) return std::nullopt;
  std::ostringstream buf;
  buf << in.rdbuf();
  return trim(buf.str());
}

std::optional<long long> parse_int(std::string_view s) {
  const std::string t = trim(s);
  if (t.empty()) return std::nullopt;
  long long value = 0;
  const auto [ptr, ec] = std::from_chars(t.data(), t.data() + t.size(), value);
  if (ec != std::errc() || ptr != t.data() + t.size()) return std::nullopt;
  return value;
}

std::optional<double> parse_double(std::string_view s) {
  const std::string t = trim(s);
  if (t.empty()) return std::nullopt;
  double value = 0;
  const auto [ptr, ec] = std::from_chars(t.data(), t.data() + t.size(), value);
  if (ec != std::errc() || ptr != t.data() + t.size()) return std::nullopt;
  return value;
}

std::vector<int> parse_cpu_list(std::string_view s) {
  std::vector<int> out;
  for (const auto& raw : split(trim(s), ',')) {
    const std::string part = trim(raw);
    if (part.empty()) continue;
    const auto dash = part.find('-');
    const auto lo = parse_int(part.substr(0, dash));
    const auto hi = dash == std::string::npos ? lo : parse_int(part.substr(dash + 1));
    if (!lo || !hi || *lo < 0 || *hi < *lo || *hi > 65535) {
      throw Error("invalid CPU list '" + std::string(s) + "'");
    }
    for (long long c = *lo; c <= *hi; ++c) out.push_back(static_cast<int>(c));
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

std::vector<int> parse_cpu_mask(std::string_view s) {
  std::vector<int> out;
  const std::string text = trim(s);
  if (text.empty()) return out;
  const auto groups = split(text, ',');
  for (size_t g = 0; g < groups.size(); ++g) {
    const std::string group = trim(groups[groups.size() - 1 - g]);  // the last group holds CPUs 0-31
    uint32_t bits = 0;
    const auto [ptr, ec] = std::from_chars(group.data(), group.data() + group.size(), bits, 16);
    if (group.empty() || group.size() > 8 || ec != std::errc() || ptr != group.data() + group.size()) {
      throw Error("invalid CPU mask '" + std::string(s) + "'");
    }
    for (int bit = 0; bit < 32; ++bit) {
      if (!((bits >> bit) & 1u)) continue;
      if (g * 32 + static_cast<size_t>(bit) > 65535) throw Error("invalid CPU mask '" + std::string(s) + "'");
      out.push_back(static_cast<int>(g * 32) + bit);
    }
  }
  return out;
}

std::string format_cpu_list(std::vector<int> cpus) {
  std::sort(cpus.begin(), cpus.end());
  cpus.erase(std::unique(cpus.begin(), cpus.end()), cpus.end());
  std::string out;
  for (size_t i = 0; i < cpus.size();) {
    size_t j = i;
    while (j + 1 < cpus.size() && cpus[j + 1] == cpus[j] + 1) ++j;
    if (!out.empty()) out += ',';
    out += std::to_string(cpus[i]);
    if (j > i) out += '-' + std::to_string(cpus[j]);
    i = j + 1;
  }
  return out;
}

std::optional<uint64_t> parse_size(std::string_view s) {
  std::string t = trim(s);
  if (t.empty()) return std::nullopt;
  uint64_t mult = 1;
  switch (t.back()) {
    case 'K': case 'k': mult = 1024ULL; break;
    case 'M': case 'm': mult = 1024ULL * 1024; break;
    case 'G': case 'g': mult = 1024ULL * 1024 * 1024; break;
    default: break;
  }
  if (mult != 1) t.pop_back();
  const auto n = parse_int(t);
  if (!n || *n < 0) return std::nullopt;
  return static_cast<uint64_t>(*n) * mult;
}

std::string human_bytes(uint64_t bytes) {
  static constexpr const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
  double v = static_cast<double>(bytes);
  int u = 0;
  while (v >= 1024.0 && u < 4) {
    v /= 1024.0;
    ++u;
  }
  if (u == 0 || v == std::floor(v)) return std::format("{:.0f} {}", v, units[u]);
  return std::format("{:.1f} {}", v, units[u]);
}

std::string human_duration(double seconds) {
  if (seconds < 0) seconds = 0;
  if (seconds < 10) return std::format("{:.2f}s", seconds);
  if (seconds < 60) return std::format("{:.1f}s", seconds);
  const long total = std::lround(seconds);
  if (total < 3600) return std::format("{}m{:02}s", total / 60, total % 60);
  return std::format("{}h{:02}m", total / 3600, (total % 3600) / 60);
}

uint64_t fnv1a(std::string_view s) {
  uint64_t h = 1469598103934665603ULL;
  for (unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ULL;
  }
  return h;
}

std::string hex(uint64_t v) { return std::format("{:016x}", v); }

double monotonic_seconds() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

}  // namespace corepilot
