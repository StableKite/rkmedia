// Internal parameter conversion. Stream factories report malformed input by
// returning an error, including in builds with C++ exceptions disabled.
#ifndef EASYMEDIA_PARSE_NUMBER_H_
#define EASYMEDIA_PARSE_NUMBER_H_

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <map>
#include <string>

namespace easymedia {

// Keep the public parser signatures but never insert absent optional keys.
// Several encoders may be reading the same configuration concurrently.
class ParameterView {
public:
  explicit ParameterView(const std::map<std::string, std::string> &values)
      : values_(values) {}
  const std::string &operator[](const std::string &key) const {
    const auto it = values_.find(key);
    static const std::string empty;
    return it == values_.end() ? empty : it->second;
  }

private:
  const std::map<std::string, std::string> &values_;
};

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
