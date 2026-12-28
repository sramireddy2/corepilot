// burn: a synthetic workload for trying CorePilot out.
//
//   burn [--mode cpu|omp|mem] [--work UNITS] [--serial FRACTION] [--mem-mb MB]
//
// Does a fixed amount of work, split over as many threads as OMP_NUM_THREADS says (or
// every CPU if it is unset, like most numerical libraries).
//
//   cpu  arithmetic that stays in registers and L1; scales with cores. --serial sets the
//        share of the work that cannot be parallelised (Amdahl's law).
//   omp  the same arithmetic as thousands of short OpenMP parallel loops, the way tree
//        boosting and BLAS use threads. Threads meet at a barrier after every loop, so
//        running more threads than CPUs hurts far more than it does in cpu mode.
//   mem  streams over arrays far larger than the caches; limited by memory bandwidth.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr uint64_t kIterationsPerUnit = 40'000'000;       // cpu mode
constexpr uint64_t kElementsPerUnit = 48'000'000;         // mem mode: array elements touched
constexpr uint64_t kIterationsPerRegion = 400'000;        // omp mode: one short parallel loop

double cpu_kernel(uint64_t iterations, uint64_t seed) {
  uint64_t x = seed * 2654435761ULL + 1;
  double acc = 0;
  for (uint64_t i = 0; i < iterations; ++i) {
    x = x * 6364136223846793005ULL + 1442695040888963407ULL;
    acc += static_cast<double>(x >> 40) * 1e-9;
  }
  return acc;
}

// Many short parallel regions with an implicit barrier after each one.
double omp_kernel(uint64_t iterations) {
  const auto regions = static_cast<long>(iterations / kIterationsPerRegion);
  double total = 0;
  for (long r = 0; r < regions; ++r) {
    double acc = 0;
#pragma omp parallel for schedule(static) reduction(+ : acc)
    for (long i = 0; i < static_cast<long>(kIterationsPerRegion); ++i) {
      uint64_t x = static_cast<uint64_t>(i + r) * 6364136223846793005ULL + 1442695040888963407ULL;
      x ^= x >> 29;
      x *= 0x9E3779B97F4A7C15ULL;
      acc += static_cast<double>(x >> 40) * 1e-9;
    }
    total += acc;
  }
  return total;
}

double mem_kernel(size_t elements, uint64_t passes) {
  std::vector<double> a(elements, 1.0), b(elements, 2.0), c(elements, 0.5);
  for (uint64_t p = 0; p < passes; ++p) {
    const double scale = 1.0 + 1e-9 * static_cast<double>(p);
    for (size_t i = 0; i < elements; ++i) a[i] = b[i] + scale * c[i];
    std::swap(a, b);
  }
  return a[elements / 2] + b[elements / 3];
}

int thread_count() {
  if (const char* env = std::getenv("OMP_NUM_THREADS")) {
    const int n = std::atoi(env);
    if (n > 0) return n;
  }
  return static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
}

}  // namespace

int main(int argc, char** argv) {
  std::string mode = "cpu";
  double work = 4.0, serial = 0.0;
  long mem_mb = 256;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto value = [&]() -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "burn: %s needs a value\n", arg.c_str());
        std::exit(2);
      }
      return argv[++i];
    };
    if (arg == "--mode") mode = value();
    else if (arg == "--work") work = std::atof(value());
    else if (arg == "--serial") serial = std::atof(value());
    else if (arg == "--mem-mb") mem_mb = std::atol(value());
    else {
      std::fprintf(stderr, "usage: burn [--mode cpu|omp|mem] [--work UNITS] [--serial FRACTION] [--mem-mb MB]\n");
      return 2;
    }
  }
  if ((mode != "cpu" && mode != "omp" && mode != "mem") || work <= 0 || serial < 0 || serial > 1 || mem_mb < 3) {
    std::fprintf(stderr, "burn: invalid arguments\n");
    return 2;
  }
  if (serial > 0 && mode != "cpu") {
    std::fprintf(stderr, "burn: --serial works with --mode cpu only\n");
    return 2;
  }

  const int threads = thread_count();
  std::vector<double> results(static_cast<size_t>(threads), 0.0);
  std::vector<std::thread> pool;
  double checksum = 0;

  if (mode == "cpu") {
    const auto total = static_cast<uint64_t>(work * static_cast<double>(kIterationsPerUnit));
    const auto serial_part = static_cast<uint64_t>(serial * static_cast<double>(total));
    checksum += cpu_kernel(serial_part, 0);
    const uint64_t each = (total - serial_part) / static_cast<uint64_t>(threads);
    for (int t = 0; t < threads; ++t) {
      pool.emplace_back([&, t] { results[static_cast<size_t>(t)] = cpu_kernel(each, static_cast<uint64_t>(t) + 1); });
    }
  } else if (mode == "omp") {
#ifdef _OPENMP
    // libgomp reads OMP_NUM_THREADS itself.
    checksum += omp_kernel(static_cast<uint64_t>(work * static_cast<double>(kIterationsPerUnit)));
#else
    std::fprintf(stderr, "burn: built without OpenMP, --mode omp is unavailable\n");
    return 2;
#endif
  } else {
    // Three arrays of doubles share the memory budget, split evenly between threads.
    const size_t elements_total = static_cast<size_t>(mem_mb) * 1024 * 1024 / (3 * sizeof(double));
    const size_t elements = std::max<size_t>(elements_total / static_cast<size_t>(threads), 1024);
    const auto touched = static_cast<uint64_t>(work * static_cast<double>(kElementsPerUnit));
    const uint64_t passes = std::max<uint64_t>(touched / elements_total, 1);
    for (int t = 0; t < threads; ++t) {
      pool.emplace_back([&, t] { results[static_cast<size_t>(t)] = mem_kernel(elements, passes); });
    }
  }

  for (auto& th : pool) th.join();
  for (double r : results) checksum += r;
  std::printf("burn mode=%s work=%.2f threads=%d checksum=%.6f\n", mode.c_str(), work, threads, checksum);
  return 0;
}
