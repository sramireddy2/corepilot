#pragma once
// A small JSON reader, enough for job files. No external dependency.

#include <string>
#include <string_view>
#include <vector>

namespace corepilot {

struct Json {
  enum class Type { Null, Bool, Number, String, Array, Object };

  Type type = Type::Null;
  bool boolean = false;
  double number = 0;
  std::string string;
  std::vector<Json> items;        // array elements, or object values
  std::vector<std::string> keys;  // object keys, parallel to items

  // Throws Error with line and column on malformed input.
  static Json parse(std::string_view text);

  bool is(Type t) const { return type == t; }
  const Json* find(std::string_view key) const;  // object member, or nullptr
};

// Text with JSON string escaping applied, without the surrounding quotes.
std::string json_escape(std::string_view s);

}  // namespace corepilot
