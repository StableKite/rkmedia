// Internal parameter conversion. Stream factories report malformed input by
// returning an error, including in builds with C++ exceptions disabled.
#ifndef EASYMEDIA_PARSE_NUMBER_H_
#define EASYMEDIA_PARSE_NUMBER_H_

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <string>

namespace easymedia {

inline bool ParsedEntireValue(const std::string &text, const char *end) {
  return end != text.c_str() &&
         text.find_first_not_of(" \t\r\n", end - text.c_str()) ==
             std::string::npos;
}

inline bool ParseInt(const std::string &text, int &result) {
  char *end;
  errno = 0;
  const long value = std::strtol(text.c_str(), &end, 10);
  if (errno || value < INT_MIN || value > INT_MAX ||
      !ParsedEntireValue(text, end))
    return false;
  result = static_cast<int>(value);
  return true;
}

} // namespace easymedia
#endif
