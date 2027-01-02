// File handling shared by the MPP command-line examples.
#pragma once

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace sample {

struct CloseInput {
  void operator()(FILE *file) const { fclose(file); }
};
using Input = std::unique_ptr<FILE, CloseInput>;

inline Input OpenInput(const std::string &path) {
  return Input(fopen(path.c_str(), "rb"));
}

// Publish only a complete output. Failed commands leave a previous recording
// intact. Never unlink the input, follow output symlinks or replace devices.
class Output {
public:
  Output() = default;
  Output(const Output &) = delete;
  Output &operator=(const Output &) = delete;
  ~Output() {
    if (fd >= 0)
      close(fd);
    if (!pending.empty())
      unlink(pending.c_str());
  }

  bool AcceptInput(FILE *input) const {
    struct stat src;
    return !exists || (fstat(fileno(input), &src) == 0 &&
                       (src.st_dev != dest.st_dev || src.st_ino != dest.st_ino));
  }

  bool Open(const std::string &name, FILE *input) {
    exists = lstat(name.c_str(), &dest) == 0;
    if (exists) {
      if (!S_ISREG(dest.st_mode) || (input && !AcceptInput(input)))
        return false;
    } else if (errno != ENOENT) {
      return false;
    }
    target = name;
    const auto pattern = name + ".XXXXXX";
    std::vector<char> temp(pattern.begin(), pattern.end());
    temp.push_back(0);
    fd = mkstemp(temp.data());
    if (fd < 0)
      return false;
    pending = temp.data();
    return true;
  }

  bool Write(const void *data, size_t size) {
    auto ptr = static_cast<const unsigned char *>(data);
    while (size) {
      const ssize_t count = write(fd, ptr, size);
      if (count < 0 && errno == EINTR)
        continue;
      if (count <= 0)
        return false;
      ptr += count;
      size -= count;
    }
    return true;
  }

  bool Finish() {
    if (fd < 0)
      return true;
    const bool synced = fsync(fd) == 0;
    const bool closed = close(fd) == 0;
    fd = -1;
    if (!synced || !closed || rename(pending.c_str(), target.c_str()))
      return false;
    pending.clear();
    return true;
  }

  bool Enabled() const { return fd >= 0; }

private:
  std::string target, pending;
  struct stat dest = {};
  bool exists = false;
  int fd = -1;
};

} // namespace sample
