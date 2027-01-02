// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <chrono>
#include <sstream>

#include "../parse_number.h"
#include "buffer.h"
#include "flow.h"
#include "stream.h"
#include "../platform.h"
#include "utils.h"

namespace easymedia {

class FileReadFlow : public Flow {
public:
  FileReadFlow(const char *param);
  virtual ~FileReadFlow();
  static const char *GetFlowName() { return "file_read_flow"; }

private:
  void ReadThreadRun();

  std::shared_ptr<Stream> fstream;
  MediaBuffer::MemType mtype;
  size_t read_size;
  ImageInfo info = {};
  std::chrono::nanoseconds interval{0};
  int loop_time;
  std::atomic<bool> loop;
  std::thread read_thread;
};

FileReadFlow::FileReadFlow(const char *param)
    : mtype(MediaBuffer::MemType::MEM_COMMON), read_size(0), loop_time(0),
      loop(false) {
  info.pix_fmt = PIX_FMT_NONE;
  std::map<std::string, std::string> params;
  if (!parse_media_param_map(param, params)) {
    SetError(-EINVAL);
    return;
  }
  const auto &size = params[KEY_MEM_SIZE_PERTIME];
  if (size.empty()) {
    if (!ParseImageInfoFromMap(params, info) || !CalPixFmtSize(info, 16)) {
      SetError(-EINVAL);
      return;
    }
  } else {
    int count;
    if (!ParseInt(size, count) || count <= 0) {
      SetError(-EINVAL);
      return;
    }
    read_size = count;
  }
  const auto &fps = params[KEY_FPS];
  if (!fps.empty()) {
    const auto slash = fps.find('/');
    int num, den = 1;
    if (!ParseInt(fps.substr(0, slash), num) || num < 0 ||
        (slash != std::string::npos && !ParseInt(fps.substr(slash + 1), den)) ||
        den <= 0) {
      SetError(-EINVAL);
      return;
    }
    if (num > 0)
      interval = std::chrono::nanoseconds(1000000000LL * den / num);
  }
  const auto &loops = params[KEY_LOOP_TIME];
  if (!loops.empty() && (!ParseInt(loops, loop_time) || loop_time < 0)) {
    SetError(-EINVAL);
    return;
  }
  const auto &memory = params[KEY_MEM_TYPE];
  if (!memory.empty())
    mtype = StringToMemType(memory.c_str());
  fstream = REFLECTOR(Stream)::Create<Stream>("file_read_stream", param);
  if (!fstream) {
    SetError(-EINVAL);
    return;
  }
  if (!SetAsSource(std::vector<int>({0}), void_transaction00, "FileReadFlow")) {
    SetError(-EINVAL);
    return;
  }
  SetFlowTag("FileReadFlow");
  loop = true;
  read_thread = std::thread(&FileReadFlow::ReadThreadRun, this);
}

FileReadFlow::~FileReadFlow() {
  loop = false;
  if (read_thread.joinable()) {
    {
      AutoLockMutex guard(*source_start_cond_mtx);
      source_start_cond_mtx->notify();
    }
    read_thread.join();
  }
  StopAllThread();
}

void FileReadFlow::ReadThreadRun() {
  {
    AutoLockMutex guard(*source_start_cond_mtx);
    while (loop && waite_down_flow && down_flow_num == 0 && IsEnable())
      source_start_cond_mtx->wait();
  }

  const size_t capacity = read_size ? read_size : CalPixFmtSize(info, 16);
  bool produced = false;
  auto deadline = std::chrono::steady_clock::now();
  while (loop && IsEnable()) {
    auto storage = MediaBuffer::Alloc2(capacity, mtype);
    if (!storage.GetPtr()) {
      LOG_NO_MEMORY();
      break;
    }

    std::shared_ptr<MediaBuffer> buffer;
    if (read_size) {
      storage.BeginCPUAccess(false);
      const auto count = fstream->Read(storage.GetPtr(), 1, read_size);
      storage.EndCPUAccess(false);
      if (count > read_size || (count != read_size && !fstream->Eof()))
        break;
      if (count) {
        storage.SetValidSize(count);
        buffer = std::make_shared<MediaBuffer>(storage);
      }
    } else {
      // File input has no virtual padding. Do not expose stale padding from
      // reusable allocations when the requested buffer has a larger stride.
      storage.BeginCPUAccess(false);
      if (info.vir_width != info.width || info.vir_height != info.height)
        memset(storage.GetPtr(), 0, capacity);
      const bool complete = fstream->ReadImage(storage.GetPtr(), info);
      storage.EndCPUAccess(false);
      if (complete) {
        buffer = std::make_shared<ImageBuffer>(storage, info);
        if (info.pix_fmt == PIX_FMT_FBC0 || info.pix_fmt == PIX_FMT_FBC2)
          buffer->SetValidSize(
              CalPixFmtSize(info.pix_fmt, info.width, info.height));
      }
    }

    if (!buffer) {
      if (!fstream->Eof())
        break;
      if (!produced || !loop_time) {
        NotifyToEventHandler(MSG_FLOW_EVENT_INFO_EOS);
        return;
      }
      if (fstream->Seek(0, SEEK_SET) != 0)
        break;
      --loop_time;
      produced = false;
      continue;
    }

    produced = true;
    buffer->SetUSTimeStamp(gettimeofday());
    SendInput(buffer, 0);
    if (interval.count() > 0) {
      deadline += interval;
      AutoLockMutex guard(*source_start_cond_mtx);
      source_start_cond_mtx->wait_until(
          deadline, [this] { return !loop || !IsEnable(); });
    }
  }
  if (loop && IsEnable()) {
    SetDisable();
    NotifyToEventHandler(MSG_FLOW_EVENT_ERROR_UNKNOW);
  }
}

DEFINE_FLOW_FACTORY(FileReadFlow, Flow)
const char *FACTORY(FileReadFlow)::ExpectedInputDataType() { return nullptr; }
const char *FACTORY(FileReadFlow)::OutPutDataType() { return ""; }

static bool save_buffer(Flow *f, MediaBufferVector &input_vector);

class FileWriteFlow : public Flow {
public:
  FileWriteFlow(const char *param);
  virtual ~FileWriteFlow();
  static const char *GetFlowName() { return "file_write_flow"; }

private:
  friend bool save_buffer(Flow *f, MediaBufferVector &input_vector);
  std::string GenFilePath();
  std::shared_ptr<Stream> fstream;
  bool single_frame = false;
  std::string file_path;
  std::string file_prefix;
  std::string file_suffix;
  size_t file_index;
};

std::string FileWriteFlow::GenFilePath() {
  std::ostringstream ostr;

  if (!file_path.empty()) {
    ostr << file_path;
    ostr << "/";
  }

  if (!file_prefix.empty()) {
    ostr << file_prefix;
  }

  const auto now = time(nullptr);
  struct tm local;
  char time_str[32];
  if (!LocalTime(now, local) ||
      !strftime(time_str, sizeof(time_str), "_%Y%m%d_%H%M%S", &local))
    return {};

  ostr << time_str;

  ostr << "_" << file_index;
  file_index++;

  if (!file_suffix.empty()) {
    ostr << file_suffix;
  }

  return ostr.str();
}

FileWriteFlow::FileWriteFlow(const char *param) : file_index(0) {
  std::map<std::string, std::string> params;
  if (!parse_media_param_map(param, params)) {
    SetError(-EINVAL);
    return;
  }
  file_prefix = params[KEY_FILE_PREFIX];
  file_suffix = params[KEY_FILE_SUFFIX];
  file_path = params[KEY_PATH];
  single_frame = params[KEY_SAVE_MODE] == KEY_SAVE_MODE_SINGLE;
  if (file_path.empty() && file_prefix.empty()) {
    SetError(-EINVAL);
    return;
  }
  std::string s;
  if (single_frame) {
    PARAM_STRING_APPEND(s, KEY_SAVE_MODE, KEY_SAVE_MODE_SINGLE);
  } else {
    const auto path = file_prefix.empty() ? file_path : GenFilePath();
    PARAM_STRING_APPEND(s, KEY_PATH, path);
  }
  PARAM_STRING_APPEND(s, KEY_OPEN_MODE, params[KEY_OPEN_MODE]);
  fstream = REFLECTOR(Stream)::Create<Stream>("file_write_stream", s.c_str());
  if (!fstream) {
    fprintf(stderr, "Create stream file_write_stream failed\n");
    SetError(-EINVAL);
    return;
  }

  SlotMap sm;
  sm.input_slots.push_back(0);
  sm.thread_model = Model::ASYNCCOMMON;
  sm.mode_when_full = InputMode::DROPFRONT;
  sm.input_maxcachenum.push_back(0);
  sm.process = save_buffer;

  if (!InstallSlotMap(sm, "FileWriteFlow", 0)) {
    SetError(-EINVAL);
    return;
  }
  SetFlowTag("FileWriteFlow");
}

FileWriteFlow::~FileWriteFlow() {
  StopAllThread();
  fstream.reset();
}

bool save_buffer(Flow *f, MediaBufferVector &input_vector) {
  FileWriteFlow *flow = static_cast<FileWriteFlow *>(f);
  auto &buffer = input_vector[0];
  if (!buffer)
    return true;

  const auto bytes = buffer->GetValidSize();
  if (!bytes)
    return true;
  if (!buffer->GetPtr() || bytes > buffer->GetSize() ||
      (flow->single_frame &&
       flow->fstream->NewStream(flow->GenFilePath()) != 0)) {
    flow->NotifyToEventHandler(MSG_FLOW_EVENT_ERROR_UNKNOW);
    return false;
  }
  buffer->BeginCPUAccess(true);
  const bool saved =
      flow->single_frame
          ? flow->fstream->WriteAndClose(buffer->GetPtr(), 1, bytes) == 0
          : flow->fstream->Write(buffer->GetPtr(), 1, bytes) == bytes;
  buffer->EndCPUAccess(true);
  if (!saved)
    flow->NotifyToEventHandler(MSG_FLOW_EVENT_ERROR_UNKNOW);
  return saved;
}

DEFINE_FLOW_FACTORY(FileWriteFlow, Flow)
const char *FACTORY(FileWriteFlow)::ExpectedInputDataType() { return nullptr; }
const char *FACTORY(FileWriteFlow)::OutPutDataType() { return ""; }

} // namespace easymedia
