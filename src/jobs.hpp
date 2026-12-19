#pragma once
// Job files: the list of independent commands a sweep runs.
//
//   {
//     "name": "xgb-sweep",                 optional; keys the stored profile
//     "cwd": "experiments",                optional working directory for every job
//     "env": {"PYTHONUNBUFFERED": "1"},    optional extra environment
//     "thread_env": ["MY_APP_THREADS"],    optional extra variables set to the thread count
//     "jobs": [
//       "python backtest.py --alpha 0.1",                  run through /bin/sh -c
//       ["python", "backtest.py", "--alpha", "0.2"],       run directly
//       {"cmd": "python fit.py --nthread {threads}", "repeat": 3}
//     ]
//   }
//
// A bare array of jobs is also accepted. In any command, {threads} becomes the thread
// count CorePilot chose and {index} the job's position in the list.

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace corepilot {

struct Job {
  std::vector<std::string> argv;
  std::string display;  // the command as the user wrote it
};

struct JobSet {
  std::string name;
  std::string cwd;
  std::vector<std::pair<std::string, std::string>> env;
  std::vector<std::string> thread_env;
  std::vector<Job> jobs;
};

JobSet parse_jobs(std::string_view json_text, const std::string& default_name);
JobSet load_jobs(const std::string& path);

// The job's argv with {threads} and {index} filled in.
std::vector<std::string> materialize_argv(const Job& job, int threads, size_t index);

}  // namespace corepilot
