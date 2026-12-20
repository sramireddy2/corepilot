#include "profile_store.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>

#include "util.hpp"

namespace corepilot {

namespace {

// Fields are tab-separated, so tabs and newlines inside a field become spaces.
std::string clean(std::string s) {
  for (char& c : s) {
    if (c == '\t' || c == '\n' || c == '\r') c = ' ';
  }
  return s;
}

}  // namespace

std::string ProfileStore::default_dir() {
  if (const char* home = std::getenv("COREPILOT_HOME"); home && *home) return home;
  if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg) return std::string(xdg) + "/corepilot";
  if (const char* home = std::getenv("HOME"); home && *home) return std::string(home) + "/.local/share/corepilot";
  return ".corepilot";
}

ProfileStore::ProfileStore() : ProfileStore(default_dir()) {}

ProfileStore::ProfileStore(std::string dir) : dir_(std::move(dir)), path_(dir_ + "/profiles.tsv") {}

void ProfileStore::append(const ProfileRecord& r) const {
  std::error_code ec;
  std::filesystem::create_directories(dir_, ec);
  std::ofstream out(path_, std::ios::app);
  if (!out) throw Error("cannot write profile store '" + path_ + "'");
  out << std::format("{}\t{}\t{}\t{}\t{}\t{}\t{:.6f}\t{}\t{}\n", clean(r.kind), clean(r.workload), clean(r.machine),
                     r.cfg.workers, r.cfg.threads, r.jobs, r.wall_s, r.unix_time, std::max(r.max_rss_kb, 0L));
}

long ProfileStore::recent_job_kb(const std::string& kind, const std::string& workload) const {
  const std::string wanted = clean(workload);
  const auto records = all();
  long largest = 0;
  int seen = 0;
  for (auto it = records.rbegin(); it != records.rend() && seen < 8; ++it) {
    if (it->kind != kind || it->workload != wanted || it->max_rss_kb <= 0) continue;
    largest = std::max(largest, it->max_rss_kb);
    ++seen;
  }
  return largest;
}

std::vector<ProfileRecord> ProfileStore::all() const {
  std::vector<ProfileRecord> out;
  std::ifstream in(path_);
  for (std::string line; std::getline(in, line);) {
    const auto f = split(line, '\t');
    // Eight fields, or nine since the job's memory is recorded. Skip anything damaged.
    if (f.size() != 8 && f.size() != 9) continue;
    const auto workers = parse_int(f[3]), threads = parse_int(f[4]), jobs = parse_int(f[5]), when = parse_int(f[7]);
    const auto wall = parse_double(f[6]);
    if (!workers || !threads || !jobs || !wall || !when || *workers < 1 || *threads < 1 || *jobs < 0) continue;
    ProfileRecord r;
    r.kind = f[0];
    r.workload = f[1];
    r.machine = f[2];
    r.cfg = ExecConfig{static_cast<int>(*workers), static_cast<int>(*threads)};
    r.jobs = static_cast<size_t>(*jobs);
    r.wall_s = *wall;
    r.unix_time = *when;
    if (f.size() == 9) {
      if (const auto rss = parse_int(f[8]); rss && *rss > 0) r.max_rss_kb = static_cast<long>(*rss);
    }
    out.push_back(std::move(r));
  }
  return out;
}

std::vector<ProfileSummary> ProfileStore::summarize(const std::string& kind, const std::string& workload,
                                                    const std::string& machine) const {
  std::vector<ProfileSummary> out;
  const std::string wanted = clean(workload);
  for (const auto& r : all()) {
    if (r.kind != kind || r.workload != wanted || r.machine != machine) continue;
    auto it = std::find_if(out.begin(), out.end(), [&](const ProfileSummary& s) { return s.cfg == r.cfg; });
    if (it == out.end()) {
      out.push_back(ProfileSummary{r.cfg});
      it = out.end() - 1;
    }
    it->jobs += r.jobs;
    it->wall_s += r.wall_s;
    ++it->samples;
  }
  return out;
}

}  // namespace corepilot
