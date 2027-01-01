#include "apps.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>

#include <elf.h>

#include "util.hpp"

namespace fs = std::filesystem;

namespace corepilot {

namespace {

// ------------------------------------------------------------------ catalogue

struct RuntimeInfo {
  const char* id;
  const char* title;
  const char* control;  // what CorePilot does for it
};

constexpr RuntimeInfo kRuntimes[] = {
    {"openmp", "OpenMP", "OMP_NUM_THREADS, and passive waiting whenever threads may have to share a CPU"},
    {"blas", "BLAS (NumPy, SciPy, pandas)", "OPENBLAS_NUM_THREADS, MKL_NUM_THREADS, BLIS_NUM_THREADS, NUMEXPR_NUM_THREADS"},
    {"xgboost", "XGBoost", "OMP_NUM_THREADS: XGBoost uses at most that many threads, and an nthread or n_jobs in the script can only lower it"},
    {"lightgbm", "LightGBM", "OMP_NUM_THREADS for the native API; LOKY_MAX_CPU_COUNT caps the default of the scikit-learn wrapper"},
    {"catboost", "CatBoost", "not steerable from outside: pass thread_count from COREPILOT_THREADS or {threads}"},
    {"sklearn", "scikit-learn", "LOKY_MAX_CPU_COUNT caps n_jobs=-1; OMP_NUM_THREADS and the BLAS variables cap native code"},
    {"joblib", "joblib", "LOKY_MAX_CPU_COUNT caps n_jobs=-1; joblib then divides the job's threads among its workers"},
    {"torch", "PyTorch", "OMP_NUM_THREADS and MKL_NUM_THREADS size the intra-op pool; the inter-op pool needs torch.set_num_interop_threads"},
    {"tensorflow", "TensorFlow", "TF_NUM_INTRAOP_THREADS and TF_NUM_INTEROP_THREADS"},
    {"polars", "Polars", "POLARS_MAX_THREADS"},
    {"numba", "Numba", "NUMBA_NUM_THREADS"},
    {"duckdb", "DuckDB", "not steerable from outside: run SET threads with COREPILOT_THREADS"},
    {"procpool", "Python process pool", "PYTHON_CPU_COUNT caps default pool sizes on Python 3.13 and newer"},
    {"python", "Python without a threaded library", "nothing to set: each job uses one core"},
    {"julia", "Julia", "JULIA_NUM_THREADS"},
    {"go", "Go", "GOMAXPROCS"},
    {"java", "JVM", "JAVA_TOOL_OPTIONS=-XX:ActiveProcessorCount"},
    {"r", "R", "OMP and BLAS variables, R_DATATABLE_NUM_THREADS, MC_CORES"},
    {"make", "make", "MAKEFLAGS=-jN"},
    {"cmake", "CMake build", "CMAKE_BUILD_PARALLEL_LEVEL"},
    {"cargo", "Cargo", "CARGO_BUILD_JOBS"},
    {"rayon", "Rayon (Rust)", "RAYON_NUM_THREADS"},
    {"tbb", "oneTBB", "no variable exists: it sizes itself from the CPUs the job is confined to"},
    {"mpi", "MPI", "not steered: the MPI launcher places its own processes"},
    {"cluster", "Dask or Ray", "not steered: it brings its own scheduler"},
};

const RuntimeInfo* find_runtime(std::string_view id) {
  for (const auto& r : kRuntimes) {
    if (id == r.id) return &r;
  }
  return nullptr;
}

// Python modules whose presence says something about threading.
struct PyModule {
  const char* module;
  const char* runtime;
};

constexpr PyModule kPyModules[] = {
    {"numpy", "blas"},        {"scipy", "blas"},         {"pandas", "blas"},      {"statsmodels", "blas"},
    {"numexpr", "blas"},      {"bottleneck", "blas"},    {"sklearn", "sklearn"},  {"xgboost", "xgboost"},
    {"lightgbm", "lightgbm"}, {"catboost", "catboost"},  {"torch", "torch"},      {"torchvision", "torch"},
    {"transformers", "torch"},{"tensorflow", "tensorflow"}, {"keras", "tensorflow"}, {"polars", "polars"},
    {"numba", "numba"},       {"duckdb", "duckdb"},      {"joblib", "joblib"},    {"faiss", "openmp"},
    {"multiprocessing", "procpool"}, {"concurrent", "procpool"}, {"dask", "cluster"}, {"ray", "cluster"},
    {"mpi4py", "mpi"},
};

// Standard-library modules that never run Python code on a second core.
constexpr const char* kPyStdlib[] = {
    "__future__", "abc", "argparse", "array", "ast", "base64", "bisect", "builtins", "bz2", "calendar",
    "cmath", "collections", "configparser", "contextlib", "copy", "csv", "dataclasses", "datetime", "decimal",
    "difflib", "enum", "errno", "fnmatch", "fractions", "functools", "gc", "getopt", "getpass", "glob", "gzip",
    "hashlib", "heapq", "hmac", "html", "http", "importlib", "inspect", "io", "ipaddress", "itertools", "json",
    "keyword", "linecache", "locale", "logging", "lzma", "math", "mimetypes", "numbers", "operator", "os",
    "pathlib", "pickle", "platform", "pprint", "queue", "random", "re", "sched", "secrets", "shelve", "shlex",
    "shutil", "signal", "socket", "sqlite3", "ssl", "stat", "statistics", "string", "struct", "sys", "tarfile",
    "tempfile", "textwrap", "time", "timeit", "tomllib", "traceback", "types", "typing", "unittest", "urllib",
    "uuid", "warnings", "weakref", "xml", "zipfile", "zlib", "zoneinfo", "typing_extensions",
};

// ------------------------------------------------------------------ small helpers

std::string basename_of(const std::string& path) {
  const auto slash = path.rfind('/');
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool is_python(const std::string& name) {
  return name.starts_with("python") || name.starts_with("pypy") || name == "ipython";
}

bool is_identifier(std::string_view s) {
  if (s.empty() || (!std::isalpha(static_cast<unsigned char>(s[0])) && s[0] != '_')) return false;
  return std::all_of(s.begin(), s.end(),
                     [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
}

std::optional<std::string> read_file(const std::string& path, size_t limit) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  std::string out(limit, '\0');
  in.read(out.data(), static_cast<std::streamsize>(limit));
  out.resize(static_cast<size_t>(in.gcount()));
  return out;
}

// ------------------------------------------------------------------ shell parsing

using Env = std::vector<std::pair<std::string, std::string>>;

std::optional<std::string> lookup(const Env& env, const std::string& name) {
  for (auto it = env.rbegin(); it != env.rend(); ++it) {
    if (it->first == name) return it->second;
  }
  if (const char* v = std::getenv(name.c_str())) return std::string(v);
  return std::nullopt;
}

// Splits shell text into simple commands (at ; & | and newlines), each a list of words.
// Quotes are honoured, $NAME / ${NAME} / ${NAME:-default} are expanded, and redirections
// are dropped. Command substitutions are left as an unresolvable word. Good enough to find
// out which programs a command line runs; it does not try to be a shell.
std::vector<std::vector<std::string>> shell_commands(std::string_view text, const Env& env) {
  std::vector<std::vector<std::string>> commands(1);
  std::string word;
  bool in_word = false, skip_next_word = false;

  const auto end_word = [&] {
    if (!in_word) return;
    if (skip_next_word) skip_next_word = false;
    else commands.back().push_back(word);
    word.clear();
    in_word = false;
  };
  const auto end_command = [&] {
    end_word();
    skip_next_word = false;
    if (!commands.back().empty()) commands.emplace_back();
  };
  const auto expand = [&](size_t& i) {  // text[i] == '$'
    in_word = true;
    if (i + 1 >= text.size()) {
      word += '$';
      return;
    }
    const char next = text[i + 1];
    if (next == '(') {  // command substitution: skip to the matching parenthesis
      int depth = 0;
      size_t j = i + 1;
      for (; j < text.size(); ++j) {
        if (text[j] == '(') ++depth;
        else if (text[j] == ')' && --depth == 0) break;
      }
      word += "$(...)";
      i = std::min(j, text.size() - 1);
      return;
    }
    std::string name, fallback;
    bool has_fallback = false;
    if (next == '{') {
      const size_t close = text.find('}', i + 2);
      if (close == std::string_view::npos) {
        word += '$';
        return;
      }
      const std::string_view inner = text.substr(i + 2, close - i - 2);
      size_t cut = inner.find(":-");
      size_t skip = 2;
      if (cut == std::string_view::npos) {
        cut = inner.find('-');
        skip = 1;
      }
      name = std::string(inner.substr(0, cut));
      if (cut != std::string_view::npos) {
        fallback = std::string(inner.substr(cut + skip));
        has_fallback = true;
      }
      i = close;
    } else {
      size_t j = i + 1;
      while (j < text.size() && (std::isalnum(static_cast<unsigned char>(text[j])) || text[j] == '_')) ++j;
      if (j == i + 1) {
        word += '$';
        return;
      }
      name = std::string(text.substr(i + 1, j - i - 1));
      i = j - 1;
    }
    if (const auto value = lookup(env, name); value && !(has_fallback && value->empty())) word += *value;
    else word += fallback;
  };

  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '\'') {
      in_word = true;
      const size_t close = text.find('\'', i + 1);
      const size_t stop = close == std::string_view::npos ? text.size() : close;
      word += text.substr(i + 1, stop - i - 1);
      i = stop;
    } else if (c == '"') {
      in_word = true;
      for (++i; i < text.size() && text[i] != '"'; ++i) {
        if (text[i] == '\\' && i + 1 < text.size()) word += text[++i];
        else if (text[i] == '$') expand(i);
        else word += text[i];
      }
    } else if (c == '\\' && i + 1 < text.size()) {
      in_word = true;
      if (text[i + 1] != '\n') word += text[i + 1];
      ++i;
    } else if (c == '$') {
      expand(i);
    } else if (c == '#' && !in_word) {
      while (i < text.size() && text[i] != '\n') ++i;
      end_command();
    } else if (c == ' ' || c == '\t') {
      end_word();
    } else if (c == ';' || c == '|' || c == '&' || c == '\n' || c == '(' || c == ')') {
      // "2>&1" and ">&2" are redirections, not command separators.
      if (c == '&' && i > 0 && text[i - 1] == '>') {
        skip_next_word = false;  // the target is the descriptor number that follows, not a word
        while (i + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[i + 1]))) ++i;
        continue;
      }
      end_command();
    } else if (c == '>' || c == '<') {
      // Drop a file-descriptor number glued to the operator ("2>file") and the target word.
      if (in_word && std::all_of(word.begin(), word.end(), [](char d) { return std::isdigit(static_cast<unsigned char>(d)); })) {
        word.clear();
        in_word = false;
      }
      end_word();
      while (i + 1 < text.size() && text[i + 1] == c) ++i;
      skip_next_word = true;
    } else {
      in_word = true;
      word += c;
    }
  }
  end_command();
  if (commands.back().empty()) commands.pop_back();
  return commands;
}

// Removes leading NAME=value assignments and wrapper commands (env, taskset, uv run, ...).
std::vector<std::string> strip_wrappers(std::vector<std::string> words) {
  const auto is_assignment = [](const std::string& w) {
    const auto eq = w.find('=');
    return eq != std::string::npos && eq > 0 && is_identifier(std::string_view(w).substr(0, eq));
  };
  const auto drop = [&](size_t count) {
    words.erase(words.begin(), words.begin() + static_cast<std::ptrdiff_t>(std::min(count, words.size())));
  };
  const auto drop_options = [&](std::initializer_list<const char*> with_value) {
    while (!words.empty() && words.front().starts_with("-") && words.front() != "--") {
      const std::string opt = words.front();
      drop(1);
      for (const char* v : with_value) {
        if (opt == v) drop(1);
      }
    }
    if (!words.empty() && words.front() == "--") drop(1);
  };

  for (int guard = 0; guard < 16 && !words.empty(); ++guard) {
    while (!words.empty() && is_assignment(words.front())) drop(1);
    if (words.empty()) break;
    const std::string name = basename_of(words.front());
    if (name == "env") {
      drop(1);
      drop_options({"-u", "-C", "-S"});
    } else if (name == "exec" || name == "command" || name == "time" || name == "nohup" || name == "setsid" ||
               name == "sudo" || name == "caffeinate" || name == "unbuffer") {
      drop(1);
      drop_options({});
    } else if (name == "nice" || name == "ionice" || name == "chrt" || name == "stdbuf") {
      drop(1);
      drop_options({"-n", "-c", "-p"});
      if (name == "chrt" && !words.empty() && parse_int(words.front())) drop(1);
    } else if (name == "taskset") {
      drop(1);
      drop_options({});
      drop(1);  // the CPU list or mask
    } else if (name == "numactl") {
      drop(1);
      drop_options({"-C", "-N", "-m", "-i", "-p"});
    } else if (name == "timeout") {
      drop(1);
      drop_options({"-s", "-k"});
      drop(1);  // the duration
    } else if ((name == "uv" || name == "poetry" || name == "pipenv" || name == "pdm" || name == "hatch" ||
                name == "conda" || name == "mamba" || name == "micromamba" || name == "pixi") &&
               words.size() > 1 && words[1] == "run") {
      drop(2);
      drop_options({"-n", "-p", "--name", "--prefix", "--with", "--python", "-e", "--env", "--project"});
    } else {
      break;
    }
  }
  return words;
}

constexpr const char* kShellBuiltins[] = {
    "cd",   "export", "echo", "set",   "source", ".",    "ulimit", "mkdir", "test", "[",    "true", "false",
    "wait", "sleep",  "if",   "then",  "else",   "elif", "fi",     "for",   "do",   "done", "while", "case",
    "esac", "unset",  "pushd", "popd", "printf", "rm",   "cp",     "mv",    "touch", "cat", "ls",   "date",
    "umask", "trap",  "read", "shift", "return", "exit", "local",  "{",     "}",    "module", "tee", "grep",
};

// ------------------------------------------------------------------ detection

class Detector {
 public:
  Detector(std::string cwd, Env env) : cwd_(std::move(cwd)), env_(std::move(env)) {}

  void command(const std::vector<std::string>& argv) { program(strip_wrappers(argv), 0); }

  AppReport finish() {
    AppReport r = report_;
    r.commands = programs_;
    r.single_threaded = programs_ > 0 && unknown_ == 0 && threaded_ == 0;
    if (r.single_threaded) {
      r.add_runtime("python", "only single-threaded Python was found");
    }
    return r;
  }

 private:
  std::string resolve(const std::string& path) const {
    if (path.empty() || path.front() == '/') return path;
    return (fs::path(cwd_.empty() ? "." : cwd_) / path).lexically_normal().string();
  }

  std::string find_program(const std::string& name) const {
    if (name.find('/') != std::string::npos) return resolve(name);
    const std::string path = lookup(env_, "PATH").value_or("/usr/local/bin:/usr/bin:/bin");
    for (const auto& dir : split(path, ':')) {
      if (dir.empty()) continue;
      const std::string candidate = dir + "/" + name;
      std::error_code ec;
      if (fs::is_regular_file(candidate, ec)) return candidate;
    }
    return "";
  }

  void threaded(const std::string& runtime, const std::string& why) {
    report_.add_runtime(runtime, why);
    ++threaded_;
  }

  void shell_text(std::string_view text, int depth) {
    for (auto& words : shell_commands(text, env_)) {
      words = strip_wrappers(std::move(words));
      if (words.empty()) continue;
      const std::string name = basename_of(words.front());
      if (std::any_of(std::begin(kShellBuiltins), std::end(kShellBuiltins),
                      [&](const char* b) { return name == b; })) {
        continue;
      }
      program(words, depth);
    }
  }

  void program(const std::vector<std::string>& words, int depth) {
    if (words.empty()) return;
    const std::string name = basename_of(words.front());

    // sh -c "..." and friends: look inside.
    if (name == "sh" || name == "bash" || name == "dash" || name == "zsh" || name == "ksh") {
      for (size_t i = 1; i < words.size(); ++i) {
        if (words[i] == "-c" && i + 1 < words.size()) {
          if (depth < 3) shell_text(words[i + 1], depth + 1);
          return;
        }
        if (!words[i].starts_with("-")) {
          shell_script(resolve(words[i]), depth);
          return;
        }
      }
      return;
    }

    ++programs_;
    if (is_python(name)) return python_command(words);
    if (name == "pytest" || name == "py.test" || name == "jupyter" || name == "papermill" || name == "streamlit") {
      ++unknown_;
      return;
    }
    if (name == "Rscript" || name == "R") return threaded("r", name + " runs R");
    if (name == "julia") return threaded("julia", "the command runs julia");
    if (name == "java" || name == "scala" || name == "kotlin" || name == "gradle" || name == "mvn" ||
        name == "sbt" || name == "spark-submit") {
      return threaded("java", name + " runs on the JVM");
    }
    if (name == "make" || name == "gmake") return threaded("make", "the command runs make");
    if (name == "cmake" || name == "ctest") return threaded("cmake", "the command runs " + name);
    if (name == "cargo") return threaded("cargo", "the command runs cargo");
    if (name == "mpirun" || name == "mpiexec" || name == "srun") {
      report_.warn(name + " starts its own processes on CPUs of its choosing; run it with --pin off and "
                          "let it own the machine, or give it the job's thread count as its process count");
      return threaded("mpi", "the command starts with " + name);
    }

    const std::string path = find_program(name == words.front() ? name : words.front());
    if (path.empty()) {
      ++unknown_;
      return;
    }
    const auto head = read_file(path, 256);
    if (!head) {
      ++unknown_;
      return;
    }
    if (head->starts_with("\x7f" "ELF")) return elf(path, name);
    if (head->starts_with("#!")) {
      const std::string line = head->substr(2, head->find('\n') - 2);
      auto interp = strip_wrappers(shell_commands(line, env_).empty() ? std::vector<std::string>{}
                                                                      : shell_commands(line, env_).front());
      const std::string interp_name = interp.empty() ? "" : basename_of(interp.front());
      if (is_python(interp_name)) return python_file(path, 0, true);
      if (interp_name == "sh" || interp_name == "bash" || interp_name == "dash" || interp_name == "zsh") {
        --programs_;  // the script is only a wrapper; count what it runs
        return shell_script(path, depth);
      }
      if (interp_name == "Rscript") return threaded("r", basename_of(path) + " is an R script");
      if (interp_name == "julia") return threaded("julia", basename_of(path) + " is a Julia script");
    }
    ++unknown_;
  }

  void shell_script(const std::string& path, int depth) {
    if (depth >= 3 || !visited_.insert(path).second) return;
    const auto text = read_file(path, 256 * 1024);
    if (!text) {
      ++programs_;
      ++unknown_;
      return;
    }
    const size_t before = programs_;
    shell_text(*text, depth + 1);
    if (programs_ == before) {  // nothing recognisable inside
      ++programs_;
      ++unknown_;
    }
  }

  // python [options] script.py | -m module | -c code
  void python_command(const std::vector<std::string>& words) {
    for (size_t i = 1; i < words.size(); ++i) {
      const std::string& w = words[i];
      if (w == "-m" && i + 1 < words.size()) return python_import(words[i + 1], cwd_.empty() ? "." : cwd_, 0, "the command");
      if (w == "-c" && i + 1 < words.size()) return python_text(words[i + 1], cwd_.empty() ? "." : cwd_, "the -c code", 0);
      if (w == "-X" || w == "-W") {
        ++i;
        continue;
      }
      if (w.starts_with("-")) continue;
      return python_file(resolve(w), 0, true);
    }
    ++unknown_;  // interactive, or reading the program from stdin
  }

  void python_file(const std::string& path, int depth, bool is_entry) {
    if (!visited_.insert(path).second) return;
    const auto text = read_file(path, 2 * 1024 * 1024);
    if (!text) {
      if (is_entry) ++unknown_;
      return;
    }
    python_text(*text, fs::path(path).parent_path().string(), basename_of(path), depth);
  }

  void python_text(const std::string& text, const std::string& dir, const std::string& label, int depth) {
    std::istringstream lines(text);
    for (std::string raw; std::getline(lines, raw);) {
      std::string line = trim(raw.substr(0, raw.find('#')));
      if (line.starts_with("import ")) {
        for (auto part : split(line.substr(7), ',')) {
          part = trim(part);
          python_import(part.substr(0, part.find(' ')), dir, depth, label);
        }
      } else if (line.starts_with("from ")) {
        const auto rest = trim(line.substr(5));
        const auto space = rest.find(' ');
        if (space == std::string::npos || !trim(rest.substr(space)).starts_with("import")) continue;
        std::string module = rest.substr(0, space);
        if (module.starts_with(".")) {
          // Relative import: a sibling module of this file.
          module.erase(0, module.find_first_not_of('.'));
          if (!module.empty()) python_local(module, dir, depth);
          continue;
        }
        python_import(module, dir, depth, label);
        // "from pkg import sub" may name a submodule.
        const auto names = trim(trim(rest.substr(space)).substr(6));
        for (auto name : split(names, ',')) {
          name = trim(name);
          name = name.substr(0, name.find(' '));
          if (is_identifier(name)) python_local(module + "." + name, dir, depth);
        }
      }
    }
    python_patterns(text, label);
  }

  void python_import(const std::string& dotted, const std::string& dir, int depth, const std::string& label) {
    const std::string top = dotted.substr(0, dotted.find('.'));
    if (!is_identifier(top)) return;
    if (dotted == "concurrent.futures" || top == "multiprocessing") {
      report_.add_runtime("procpool", label + " imports " + dotted);
      ++threaded_;
      return;
    }
    for (const auto& m : kPyModules) {
      if (top == m.module) {
        if (top == "concurrent") return;  // other concurrent.* is harmless
        threaded(m.runtime, label + " imports " + top);
        if (top == "catboost") {
          report_.warn("CatBoost sizes its thread pool from the machine, not from any variable. Pass "
                       "thread_count=int(os.environ[\"COREPILOT_THREADS\"]), or {threads} on the command line.");
        } else if (top == "duckdb") {
          report_.warn("DuckDB has no thread variable. Run SET threads with the value of COREPILOT_THREADS.");
        }
        return;
      }
    }
    if (std::any_of(std::begin(kPyStdlib), std::end(kPyStdlib), [&](const char* s) { return top == s; })) return;
    if (top == "threading" || top == "asyncio" || top == "subprocess" || top == "_thread") return;  // GIL-bound or external
    if (python_local(dotted, dir, depth)) return;
    // A third-party package this table does not know: it may or may not use threads.
    if (unknown_imports_.insert(top).second) ++unknown_;
  }

  // Scans a module that lives next to the script (or in the working directory). Returns
  // whether such a module exists.
  bool python_local(const std::string& dotted, const std::string& dir, int depth) {
    std::string rel = dotted;
    std::replace(rel.begin(), rel.end(), '.', '/');
    const std::string top = dotted.substr(0, dotted.find('.'));
    for (const std::string& base : {dir, cwd_.empty() ? std::string(".") : cwd_, (cwd_.empty() ? std::string(".") : cwd_) + "/src"}) {
      std::error_code ec;
      const bool top_exists = fs::is_regular_file(base + "/" + top + ".py", ec) || fs::is_directory(base + "/" + top, ec);
      if (!top_exists) continue;
      if (depth < 4 && visited_.size() < 200) {
        for (const std::string& file : {base + "/" + rel + ".py", base + "/" + rel + "/__init__.py",
                                        base + "/" + top + "/__init__.py"}) {
          if (fs::is_regular_file(file, ec)) python_file(file, depth + 1, false);
        }
      }
      return true;
    }
    return false;
  }

  void python_patterns(const std::string& text, const std::string& label) {
    // n_jobs=-1 (or below) asks joblib for a pool of worker processes.
    static const std::regex pool(R"(\bn_jobs\s*=\s*-\d+)");
    if (std::regex_search(text, pool)) {
      report_.nested_pools = true;
      report_.add_runtime("joblib", label + " passes a negative n_jobs");
      ++threaded_;
    }
    static const std::regex fixed(R"(\b(n_jobs|nthread|nthreads|num_threads|thread_count|num_workers|max_workers|processes)\s*=\s*(\d+)\b)");
    for (auto it = std::sregex_iterator(text.begin(), text.end(), fixed); it != std::sregex_iterator(); ++it) {
      const auto count = parse_int((*it)[2].str());
      if (!count || *count < 2) continue;
      report_.warn(std::format("{} hard-codes {}={}: the job's thread count is then fixed by the script, not by the "
                               "shape CorePilot is measuring. Read os.environ[\"COREPILOT_THREADS\"] instead, or pass "
                               "{{threads}} on the command line.",
                               label, (*it)[1].str(), *count));
      if ((*it)[1].str() == "n_jobs") report_.nested_pools = true;
      ++threaded_;
    }
    static const std::regex set_threads(R"(set_num_threads\(\s*(\d+)\s*\))");
    std::smatch m;
    if (std::regex_search(text, m, set_threads)) {
      report_.warn(std::format("{} calls set_num_threads({}), which overrides the thread count CorePilot chooses. "
                               "Use int(os.environ[\"COREPILOT_THREADS\"]).", label, m[1].str()));
      ++threaded_;
    }
    static const std::regex cpu_count(R"(\bcpu_count\(\))");
    if (std::regex_search(text, cpu_count)) {
      report_.warn(label + " sizes something from cpu_count(). CorePilot sets PYTHON_CPU_COUNT, which Python 3.13 "
                           "and newer obey; older versions see every CPU, so prefer COREPILOT_THREADS.");
      ++threaded_;
    }
  }

  // Shared libraries a native binary links against.
  void elf(const std::string& path, const std::string& name) {
    auto cached = elf_cache_.find(path);
    if (cached == elf_cache_.end()) cached = elf_cache_.emplace(path, read_elf(path)).first;
    const auto& [needed, is_go] = cached->second;
    bool found = false;
    for (const auto& lib : needed) {
      const auto has = [&](const char* s) { return lib.find(s) != std::string::npos; };
      if (has("libgomp") || has("libomp.") || has("libiomp")) {
        threaded("openmp", name + " links " + lib);
        found = true;
      } else if (has("openblas") || has("libmkl") || has("libblis") || has("libblas") || has("liblapack") ||
                 has("flexiblas")) {
        threaded("blas", name + " links " + lib);
        found = true;
      } else if (has("libtbb")) {
        threaded("tbb", name + " links " + lib);
        found = true;
      } else if (has("libmpi")) {
        threaded("mpi", name + " links " + lib);
        found = true;
      }
    }
    if (is_go) {
      threaded("go", name + " is a Go binary");
      found = true;
    }
    if (!found) ++unknown_;  // may still use plain threads
  }

  static std::pair<std::vector<std::string>, bool> read_elf(const std::string& path) {
    std::pair<std::vector<std::string>, bool> out{{}, false};
    std::ifstream in(path, std::ios::binary);
    const auto read_at = [&](uint64_t offset, void* buf, size_t size) {
      in.clear();
      in.seekg(static_cast<std::streamoff>(offset));
      in.read(static_cast<char*>(buf), static_cast<std::streamsize>(size));
      return static_cast<size_t>(in.gcount()) == size;
    };
    Elf64_Ehdr eh{};
    if (!in || !read_at(0, &eh, sizeof eh)) return out;
    if (std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 || eh.e_ident[EI_CLASS] != ELFCLASS64 ||
        eh.e_ident[EI_DATA] != ELFDATA2LSB) {
      return out;
    }

    // Program headers: the dynamic section and the mapping from addresses to file offsets.
    std::vector<Elf64_Phdr> phdrs(std::min<size_t>(eh.e_phnum, 256));
    if (!phdrs.empty() && eh.e_phentsize == sizeof(Elf64_Phdr) &&
        read_at(eh.e_phoff, phdrs.data(), phdrs.size() * sizeof(Elf64_Phdr))) {
      const auto to_offset = [&](uint64_t vaddr) -> std::optional<uint64_t> {
        for (const auto& ph : phdrs) {
          if (ph.p_type == PT_LOAD && vaddr >= ph.p_vaddr && vaddr < ph.p_vaddr + ph.p_filesz) {
            return vaddr - ph.p_vaddr + ph.p_offset;
          }
        }
        return std::nullopt;
      };
      for (const auto& ph : phdrs) {
        if (ph.p_type != PT_DYNAMIC) continue;
        std::vector<Elf64_Dyn> dyn(std::min<size_t>(ph.p_filesz / sizeof(Elf64_Dyn), 4096));
        if (dyn.empty() || !read_at(ph.p_offset, dyn.data(), dyn.size() * sizeof(Elf64_Dyn))) break;
        uint64_t strtab = 0, strsz = 0;
        std::vector<uint64_t> names;
        for (const auto& d : dyn) {
          if (d.d_tag == DT_NULL) break;
          if (d.d_tag == DT_NEEDED) names.push_back(d.d_un.d_val);
          else if (d.d_tag == DT_STRTAB) strtab = d.d_un.d_ptr;
          else if (d.d_tag == DT_STRSZ) strsz = d.d_un.d_val;
        }
        const auto offset = to_offset(strtab);
        if (!offset || strsz == 0 || strsz > (1u << 22)) break;
        std::string table(strsz, '\0');
        if (!read_at(*offset, table.data(), table.size())) break;
        for (uint64_t n : names) {
          if (n < table.size()) out.first.emplace_back(table.c_str() + n);
        }
        break;
      }
    }

    // Section names: Go binaries carry a .go.buildinfo section.
    std::vector<Elf64_Shdr> shdrs(std::min<size_t>(eh.e_shnum, 4096));
    if (!shdrs.empty() && eh.e_shentsize == sizeof(Elf64_Shdr) && eh.e_shstrndx < shdrs.size() &&
        read_at(eh.e_shoff, shdrs.data(), shdrs.size() * sizeof(Elf64_Shdr))) {
      const auto& names = shdrs[eh.e_shstrndx];
      if (names.sh_size > 0 && names.sh_size < (1u << 20)) {
        std::string table(names.sh_size, '\0');
        if (read_at(names.sh_offset, table.data(), table.size())) {
          for (const auto& sh : shdrs) {
            if (sh.sh_name < table.size() && std::strcmp(table.c_str() + sh.sh_name, ".go.buildinfo") == 0) {
              out.second = true;
            }
          }
        }
      }
    }
    return out;
  }

  std::string cwd_;
  Env env_;
  AppReport report_;
  std::set<std::string> visited_, unknown_imports_;
  std::map<std::string, std::pair<std::vector<std::string>, bool>> elf_cache_;
  size_t programs_ = 0;  // programs looked at
  size_t unknown_ = 0;   // of which nothing could be said
  size_t threaded_ = 0;  // signs that more than one core may be used
};

}  // namespace

// ------------------------------------------------------------------ report

bool AppReport::has(std::string_view id) const {
  return std::find(runtimes.begin(), runtimes.end(), id) != runtimes.end();
}

void AppReport::add_runtime(const std::string& id, const std::string& why) {
  if (!has(id)) runtimes.push_back(id);
  if (!why.empty() && std::find(evidence.begin(), evidence.end(), why) == evidence.end() && evidence.size() < 12) {
    evidence.push_back(why);
  }
}

void AppReport::warn(const std::string& text) {
  if (std::find(warnings.begin(), warnings.end(), text) == warnings.end() && warnings.size() < 8) {
    warnings.push_back(text);
  }
}

AppReport detect_command(const std::vector<std::string>& argv, const std::string& cwd, const Env& env) {
  Detector d(cwd, env);
  d.command(argv);
  return d.finish();
}

AppReport detect_jobs(const JobSet& jobs) {
  Detector d(jobs.cwd, jobs.env);
  // Jobs of a sweep usually share one program; a few thousand are plenty to see them all.
  const size_t limit = std::min<size_t>(jobs.jobs.size(), 5000);
  for (size_t i = 0; i < limit; ++i) d.command(materialize_argv(jobs.jobs[i], 1, i));
  return d.finish();
}

AppReport report_for(const std::vector<std::string>& runtime_ids) {
  AppReport r;
  for (const auto& id : runtime_ids) r.add_runtime(id, "named with --app");
  r.single_threaded = runtime_ids.size() == 1 && runtime_ids.front() == "python";
  r.commands = 1;
  return r;
}

bool known_runtime(std::string_view id) { return find_runtime(id) != nullptr; }

std::string known_runtime_list() {
  std::string out;
  for (const auto& r : kRuntimes) out += std::string(out.empty() ? "" : ", ") + r.id;
  return out;
}

std::string runtime_title(std::string_view id) {
  const auto* r = find_runtime(id);
  return r ? r->title : std::string(id);
}

std::string runtime_control(std::string_view id) {
  const auto* r = find_runtime(id);
  return r ? r->control : "";
}

// ------------------------------------------------------------------ environment

bool needs_confining(const AppReport& apps) { return apps.has("tbb"); }

bool wants_passive_waiting(const EnvContext& ctx) {
  // An idle OpenMP thread normally spins for a while before sleeping. That is the faster
  // choice only when the thread owns its CPU. A spinning thread that shares one keeps
  // the thread it is waiting for from running.
  if (ctx.oversubscribed) return true;                    // more threads than CPUs
  if (ctx.virtualized) return true;                       // the host can take a virtual CPU away
  if (!ctx.confined && ctx.cfg.workers > 1) return true;  // jobs are free to land on each other's CPUs
  return false;
}

std::vector<EnvVar> runtime_environment(const AppReport& apps, const std::vector<std::string>& extra_thread_vars,
                                        const EnvContext& ctx) {
  // Read by one runtime each and ignored by everything else, so they are always set.
  static constexpr const char* kThreadVars[] = {
      "OMP_NUM_THREADS",        // OpenMP: XGBoost, LightGBM, scikit-learn, PyTorch, FAISS, ...
      "OPENBLAS_NUM_THREADS",   // OpenBLAS (NumPy and SciPy wheels)
      "MKL_NUM_THREADS",        // Intel MKL
      "BLIS_NUM_THREADS",       // BLIS
      "NUMEXPR_NUM_THREADS",    // numexpr (used by pandas)
      "VECLIB_MAXIMUM_THREADS", // Apple Accelerate
      "NUMBA_NUM_THREADS",      // Numba parallel regions
      "POLARS_MAX_THREADS",     // Polars
      "RAYON_NUM_THREADS",      // Rust programs built on Rayon
      "LOKY_MAX_CPU_COUNT",     // joblib and scikit-learn: what n_jobs=-1 resolves to
      "TF_NUM_INTRAOP_THREADS", // TensorFlow
      "JULIA_NUM_THREADS",      // Julia
      "GOMAXPROCS",             // Go
      "PYTHON_CPU_COUNT",       // Python 3.13+: os.cpu_count() and default pool sizes
      "R_DATATABLE_NUM_THREADS",// R data.table
      "MC_CORES",               // R parallel::mclapply
      "COREPILOT_THREADS",      // for the job's own use
  };
  // joblib gives each of its worker processes (job's CPUs / workers) native threads, but
  // only for variables that are not already set: an exported OMP_NUM_THREADS=T is
  // inherited by all T workers, T x T threads in total. When the job is confined to its
  // own CPUs, the native runtimes size themselves from the affinity mask anyway, so the
  // variables joblib manages are left unset and joblib does the division.
  static constexpr const char* kJoblibManaged[] = {
      "OMP_NUM_THREADS", "OPENBLAS_NUM_THREADS", "MKL_NUM_THREADS", "BLIS_NUM_THREADS",
      "VECLIB_MAXIMUM_THREADS", "NUMBA_NUM_THREADS",
  };
  // Unconfined, leaving them unset would let native code outside the workers use every
  // CPU of the machine, so they are set to 1: the job's parallelism is then its workers.
  const std::string threads = std::to_string(std::max(ctx.cfg.threads, 1));
  std::vector<EnvVar> env;
  for (const char* name : kThreadVars) {
    const bool managed = std::any_of(std::begin(kJoblibManaged), std::end(kJoblibManaged),
                                     [&](const char* m) { return std::strcmp(m, name) == 0; });
    if (apps.nested_pools && managed) {
      if (!ctx.confined) env.push_back({name, "1", false});
      continue;
    }
    env.push_back({name, threads, false});
  }
  for (const auto& name : extra_thread_vars) env.push_back({name, threads, false});

  // Only for the programs they belong to: these would be visible noise or wrong elsewhere.
  if (apps.has("tensorflow")) env.push_back({"TF_NUM_INTEROP_THREADS", threads, false});
  if (apps.has("java")) {
    std::string options;
    if (const char* existing = std::getenv("JAVA_TOOL_OPTIONS")) options = std::string(existing) + " ";
    env.push_back({"JAVA_TOOL_OPTIONS", options + "-XX:ActiveProcessorCount=" + threads, false});
  }
  if (apps.has("make")) env.push_back({"MAKEFLAGS", "-j" + threads, false});
  if (apps.has("cmake")) env.push_back({"CMAKE_BUILD_PARALLEL_LEVEL", threads, false});
  if (apps.has("cargo")) env.push_back({"CARGO_BUILD_JOBS", threads, false});

  if (wants_passive_waiting(ctx)) {
    env.push_back({"OMP_WAIT_POLICY", "passive", true});  // GNU, LLVM and Intel OpenMP
    env.push_back({"KMP_BLOCKTIME", "0", true});          // LLVM and Intel OpenMP (MKL uses the latter)
    // OpenBLAS built on pthreads (the NumPy and SciPy wheels) has its own spin loop,
    // 2^n timer ticks long; 4 is the shortest it accepts.
    env.push_back({"OPENBLAS_THREAD_TIMEOUT", "4", true});
  }
  return env;
}

}  // namespace corepilot
