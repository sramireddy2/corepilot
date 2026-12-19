#include "jobs.hpp"

#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

#include "json.hpp"
#include "util.hpp"

namespace corepilot {

namespace {

std::string scalar_text(const Json& v, const std::string& where) {
  if (v.is(Json::Type::String)) return v.string;
  if (v.is(Json::Type::Number)) {
    if (v.number == std::floor(v.number) && std::fabs(v.number) < 1e15) {
      return std::to_string(static_cast<long long>(v.number));
    }
    return std::format("{}", v.number);
  }
  if (v.is(Json::Type::Bool)) return v.boolean ? "true" : "false";
  throw Error(where + " must be a string or number");
}

Job command_from(const Json& cmd, const std::string& where) {
  Job job;
  if (cmd.is(Json::Type::String)) {
    if (trim(cmd.string).empty()) throw Error(where + " is an empty command");
    job.argv = {"/bin/sh", "-c", cmd.string};
    job.display = cmd.string;
    return job;
  }
  if (cmd.is(Json::Type::Array)) {
    if (cmd.items.empty()) throw Error(where + " is an empty command");
    for (const auto& part : cmd.items) {
      job.argv.push_back(scalar_text(part, where + " argument"));
      if (!job.display.empty()) job.display += ' ';
      job.display += job.argv.back();
    }
    return job;
  }
  throw Error(where + " must be a command string or an array of arguments");
}

void replace_all(std::string& s, std::string_view from, const std::string& to) {
  for (size_t pos = s.find(from); pos != std::string::npos; pos = s.find(from, pos + to.size())) {
    s.replace(pos, from.size(), to);
  }
}

}  // namespace

JobSet parse_jobs(std::string_view json_text, const std::string& default_name) {
  const Json doc = Json::parse(json_text);
  JobSet set;
  set.name = default_name;

  const Json* list = nullptr;
  if (doc.is(Json::Type::Array)) {
    list = &doc;
  } else if (doc.is(Json::Type::Object)) {
    if (const Json* name = doc.find("name")) set.name = scalar_text(*name, "\"name\"");
    if (const Json* cwd = doc.find("cwd")) set.cwd = scalar_text(*cwd, "\"cwd\"");
    if (const Json* env = doc.find("env")) {
      if (!env->is(Json::Type::Object)) throw Error("\"env\" must be an object");
      for (size_t i = 0; i < env->keys.size(); ++i) {
        set.env.emplace_back(env->keys[i], scalar_text(env->items[i], "\"env\" value"));
      }
    }
    if (const Json* vars = doc.find("thread_env")) {
      if (!vars->is(Json::Type::Array)) throw Error("\"thread_env\" must be an array of names");
      for (const auto& v : vars->items) set.thread_env.push_back(scalar_text(v, "\"thread_env\" entry"));
    }
    list = doc.find("jobs");
    if (!list || !list->is(Json::Type::Array)) throw Error("job file needs a \"jobs\" array");
  } else {
    throw Error("job file must be an object with a \"jobs\" array, or an array of jobs");
  }

  for (size_t i = 0; i < list->items.size(); ++i) {
    const Json& item = list->items[i];
    const std::string where = std::format("job {}", i + 1);
    long long repeat = 1;
    const Json* cmd = &item;
    if (item.is(Json::Type::Object)) {
      cmd = item.find("cmd");
      if (!cmd) throw Error(where + " has no \"cmd\"");
      if (const Json* r = item.find("repeat")) {
        if (!r->is(Json::Type::Number) || r->number < 1 || r->number > 1e6 || r->number != std::floor(r->number)) {
          throw Error(where + ": \"repeat\" must be a positive whole number");
        }
        repeat = static_cast<long long>(r->number);
      }
    }
    const Job job = command_from(*cmd, where);
    for (long long r = 0; r < repeat; ++r) set.jobs.push_back(job);
  }
  return set;
}

JobSet load_jobs(const std::string& path) {
  std::ifstream in(path);
  if (!in) throw Error("cannot open job file '" + path + "'");
  std::ostringstream buf;
  buf << in.rdbuf();
  try {
    return parse_jobs(buf.str(), std::filesystem::path(path).stem().string());
  } catch (const Error& e) {
    throw Error(path + ": " + e.what());
  }
}

std::vector<std::string> materialize_argv(const Job& job, int threads, size_t index) {
  std::vector<std::string> argv = job.argv;
  for (auto& arg : argv) {
    replace_all(arg, "{threads}", std::to_string(threads));
    replace_all(arg, "{index}", std::to_string(index));
  }
  return argv;
}

}  // namespace corepilot
