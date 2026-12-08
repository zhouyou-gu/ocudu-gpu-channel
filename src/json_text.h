#pragma once
// Text helpers for the JSON that the emulator writes: replies to channel
// update requests and telemetry frames.

#include <sstream>
#include <string>

namespace ocg {

inline std::string json_escape(const std::string& s)
{
  std::string out;
  out.reserve(s.size() + 2);
  for (char c : s) {
    if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
    else if (c == '\n') { out += "\\n"; }
    else out.push_back(c);
  }
  return out;
}

inline std::string format_double(double v)
{
  std::ostringstream o;
  o.precision(15);
  o << v;
  return o.str();
}

} // namespace ocg
