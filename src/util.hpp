#pragma once
// Small shared helpers: RAII file descriptors, sysfs-style parsing, formatting.

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

namespace corepilot {

struct Error : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// Builds an Error from `what` plus the current errno text.
Error errno_error(std::string_view what);

// Owns a file descriptor and closes it on destruction.
class UniqueFd {
 public:
  UniqueFd() = default;
  explicit UniqueFd(int fd) : fd_(fd) {}
  UniqueFd(const UniqueFd&) = delete;
  UniqueFd& operator=(const UniqueFd&) = delete;
  UniqueFd(UniqueFd&& other) noexcept : fd_(other.release()) {}
  UniqueFd& operator=(UniqueFd&& other) noexcept {
    if (this != &other) reset(other.release());
    return *this;
  }
  ~UniqueFd() { reset(); }

  int get() const { return fd_; }
  bool valid() const { return fd_ >= 0; }
  int release() {
    int fd = fd_;
    fd_ = -1;
    return fd;
  }
  void reset(int fd = -1) {
    if (fd_ >= 0) ::close(fd_);
    fd_ = fd;
  }

 private:
  int fd_ = -1;
};

std::string trim(std::string_view s);
std::vector<std::string> split(std::string_view s, char sep);

// Whole file, trimmed. nullopt if it cannot be opened.
std::optional<std::string> read_text(const std::string& path);

std::optional<long long> parse_int(std::string_view s);
std::optional<double> parse_double(std::string_view s);

// Kernel cpulist format: "0-3,8,10-11". Returns sorted unique ids. Throws Error on bad input.
std::vector<int> parse_cpu_list(std::string_view s);

// Kernel cpumask format: "00000000,0000ff0f", 32 CPUs per group in hexadecimal, the highest
// CPUs first. Returns sorted ids. Throws Error on bad input.
std::vector<int> parse_cpu_mask(std::string_view s);
std::string format_cpu_list(std::vector<int> cpus);

// sysfs cache sizes: "48K", "12288K", "2M". Returns bytes.
std::optional<uint64_t> parse_size(std::string_view s);

std::string human_bytes(uint64_t bytes);
std::string human_duration(double seconds);

uint64_t fnv1a(std::string_view s);
std::string hex(uint64_t v);

double monotonic_seconds();

}  // namespace corepilot
