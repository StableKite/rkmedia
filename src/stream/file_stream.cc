// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "stream.h"

#include <errno.h>
#include <stdio.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#endif

#include "media_type.h"
#include "utils.h"

namespace easymedia {

#ifdef _WIN32
// Allow ReName while the stream remains open. Translate the POSIX "e"
// modifier to non-inheritance without passing it to the Windows CRT.
static FILE *OpenMediaFile(const char *path, const std::string &mode) {
  const char operation = mode.front();
  const bool update = mode.find('+') != std::string::npos;
  const bool text = mode.find('t') != std::string::npos;
  const bool exclusive = mode.find('x') != std::string::npos;
  if (mode.find_first_not_of("+btex", 1) != std::string::npos ||
      (exclusive && operation != 'w') ||
      (text && mode.find('b') != std::string::npos)) {
    errno = EINVAL;
    return nullptr;
  }
  const DWORD access = update ? GENERIC_READ | GENERIC_WRITE
                              : operation == 'r' ? GENERIC_READ : GENERIC_WRITE;
  const DWORD create = exclusive ? CREATE_NEW : operation == 'r' ? OPEN_EXISTING
                                   : operation == 'a' ? OPEN_ALWAYS : CREATE_ALWAYS;
  HANDLE h = CreateFileA(path, access,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, create, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    const DWORD error = GetLastError();
    errno = error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
                ? ENOENT : error == ERROR_FILE_EXISTS ? EEXIST : EACCES;
    return nullptr;
  }
  int flags = _O_NOINHERIT | (text ? _O_TEXT : _O_BINARY);
  if (operation == 'a')
    flags |= _O_APPEND;
  const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), flags);
  if (fd < 0) {
    CloseHandle(h);
    return nullptr;
  }
  const char crt_mode[] = {operation, text ? 't' : 'b', update ? '+' : '\0', '\0'};
  FILE *file = _fdopen(fd, crt_mode);
  if (!file)
    _close(fd);
  return file;
}
#endif

class FileStream : public Stream {
public:
  FileStream(const char *param, bool writing) : output(writing) {
    std::map<std::string, std::string> params;
    if (!parse_media_param_map(param, params))
      return;
    path = params[KEY_PATH];
    open_mode = params[KEY_OPEN_MODE];
    open_late = output && params[KEY_SAVE_MODE] == KEY_SAVE_MODE_SINGLE;
  }

  ~FileStream() override {
    if (file)
      Close();
  }

  size_t Read(void *ptr, size_t size, size_t count) final {
    if (!size || !count)
      return 0;
    if (!CheckTransfer(ptr, size, count, Readable()))
      return SIZE_MAX;
    return fread(ptr, size, count, file);
  }

  int Seek(int64_t offset, int whence) final {
    if (!file || !Seekable()) {
      errno = EBADF;
      return -1;
    }
#ifdef _WIN32
    return _fseeki64(file, offset, whence);
#else
    const auto position = static_cast<off_t>(offset);
    if (position != offset) {
      errno = EOVERFLOW;
      return -1;
    }
    return fseeko(file, position, whence);
#endif
  }

  long Tell() final {
    if (!file) {
      errno = EBADF;
      return -1;
    }
    return ftell(file);
  }

  size_t Write(const void *ptr, size_t size, size_t count) final {
    if (!size || !count)
      return 0;
    if (!CheckTransfer(ptr, size, count, Writeable()))
      return SIZE_MAX;
    return fwrite(ptr, size, count, file);
  }

  size_t WriteAndClose(const void *ptr, size_t size, size_t count) final {
    if (!file || !Writeable()) {
      errno = EBADF;
      return SIZE_MAX;
    }
    errno = 0;
    const auto written = Write(ptr, size, count);
    const bool failed = written != count || ferror(file);
    const int saved_errno = errno;
    const int ret = Close();
    if (failed) {
      errno = saved_errno ? saved_errno : EIO;
      return SIZE_MAX;
    }
    return ret == 0 ? 0 : SIZE_MAX;
  }

  bool Eof() final { return !file || feof(file); }

  int NewStream(std::string new_path) final {
    if (file && Close() != 0)
      return -1;
    path = std::move(new_path);
    return Open();
  }

  int ReName(std::string old_path, std::string new_path) final {
    if (file && old_path != path) {
      errno = EINVAL;
      return -1;
    }
    // POSIX rename keeps the file open. Reopening with "w" would truncate it.
    if (file && Writeable() && fflush(file) != 0)
      return -1;
    if (rename(old_path.c_str(), new_path.c_str()) != 0)
      return -1;
    path = std::move(new_path);
    return 0;
  }

  int Open() final {
    if (open_mode.empty() || (!output && open_mode.front() != 'r') ||
        (output && open_mode.front() != 'w' && open_mode.front() != 'a' &&
         !(open_mode.front() == 'r' &&
           open_mode.find('+') != std::string::npos))) {
      errno = EINVAL;
      return -1;
    }
    if (open_late) {
      open_late = false;
      return 0;
    }
    if (path.empty()) {
      errno = EINVAL;
      return -1;
    }
#ifdef _WIN32
    file = OpenMediaFile(path.c_str(), open_mode);
#else
    file = fopen(path.c_str(), open_mode.c_str());
#endif
    if (!file)
      return -1;
    SetReadable(!output);
    SetWriteable(output);
    SetSeekable(true);
    return 0;
  }

  int Close() final {
    if (!file) {
      errno = EBADF;
      return EOF;
    }
    FILE *closing = file;
    file = nullptr;
    Stream::Close();
    return fclose(closing);
  }

private:
  bool CheckTransfer(const void *ptr, size_t size, size_t count, bool allowed) {
    if (!file || !allowed)
      errno = EBADF;
    else if (!ptr)
      errno = EINVAL;
    else if (count > SIZE_MAX / size)
      errno = EOVERFLOW;
    else
      return true;
    return false;
  }

  std::string path;
  std::string open_mode;
  FILE *file = nullptr;
  bool open_late = false;
  const bool output;
};

// FileWriteStream
class FileWriteStream : public FileStream {
public:
  explicit FileWriteStream(const char *param) : FileStream(param, true) {}
  static const char *GetStreamName() { return "file_write_stream"; }
};

DEFINE_STREAM_FACTORY(FileWriteStream, Stream)

const char *FACTORY(FileWriteStream)::ExpectedInputDataType() {
  return TYPE_ANYTHING;
}

const char *FACTORY(FileWriteStream)::OutPutDataType() { return STREAM_FILE; }

// FileReadStream
class FileReadStream : public FileStream {
public:
  explicit FileReadStream(const char *param) : FileStream(param, false) {}
  static const char *GetStreamName() { return "file_read_stream"; }
};

DEFINE_STREAM_FACTORY(FileReadStream, Stream)

const char *FACTORY(FileReadStream)::ExpectedInputDataType() {
  return STREAM_FILE;
}

const char *FACTORY(FileReadStream)::OutPutDataType() { return TYPE_ANYTHING; }

} // namespace easymedia
