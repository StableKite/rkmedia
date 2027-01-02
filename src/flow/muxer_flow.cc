// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <inttypes.h>
#include <sstream>

#include "buffer.h"
#include "codec.h"
#include "flow.h"
#include "muxer.h"
#include "muxer_flow.h"
#include "../parse_number.h"
#include "../platform.h"
#include "utils.h"

namespace easymedia {

#if DEBUG_MUXER_OUTPUT_BUFFER
static thread_local unsigned sg_buffer_size = 0;
static thread_local int64_t sg_last_time = 0;
static thread_local unsigned sg_buffer_count = 0;
#endif

static int muxer_buffer_callback(void *handler, uint8_t *buf, int buf_size) {
  MuxerFlow *f = (MuxerFlow *)handler;
  if (!f || !buf || buf_size <= 0)
    return -EINVAL;
  auto media_buffer = MediaBuffer::Alloc(buf_size);
  if (!media_buffer || !media_buffer->GetPtr())
    return -ENOMEM;
  memcpy(media_buffer->GetPtr(), buf, buf_size);
  media_buffer->SetValidSize(buf_size);
  media_buffer->SetUSTimeStamp(easymedia::gettimeofday());
  if (!f->SetOutput(media_buffer, 0))
    return -EIO;
#if DEBUG_MUXER_OUTPUT_BUFFER
  int64_t cur_time = easymedia::gettimeofday();
  sg_buffer_size += buf_size;
  sg_buffer_count++;
  if ((cur_time - sg_last_time) / 1000 > 1000) {
    RKMEDIA_LOGI(
        "MUXER:: one second output buffer size = %u, count = %u, last_size = "
        "%u, \n",
        sg_buffer_size, sg_buffer_count, buf_size);
    sg_buffer_size = 0;
    sg_last_time = cur_time;
    sg_buffer_count = 0;
  }
#endif
  return buf_size;
}

MuxerFlow::MuxerFlow(const char *param)
    : video_recorder(nullptr), video_in(false), audio_in(false),
      file_duration(-1), real_file_duration(-1), file_index(-1), last_ts(0),
      file_time_en(false), enable_streaming(true), file_name_cb(nullptr),
      file_name_handle(nullptr), muxer_id(0),
      manual_split_record(false), manual_split_file_duration(0),
      pre_record_time(0), pre_record_cache_time(0)
{
  std::list<std::string> separate_list;
  std::map<std::string, std::string> params;

  if (!ParseWrapFlowParams(param, params, separate_list)) {
    SetError(-EINVAL);
    return;
  }

  std::string &muxer_name = params[KEY_NAME];
  if (muxer_name.empty()) {
    RKMEDIA_LOGE("%s: missing muxer name\n", __func__);
    SetError(-EINVAL);
    return;
  }

  file_path = params[KEY_PATH];
  if (!file_path.empty()) {
    RKMEDIA_LOGI("Muxer will use internal path\n");
    is_use_customio = false;
  } else {
    is_use_customio = true;
    RKMEDIA_LOGI("Muxer:: file_path is null, will use CustomeIO.\n");
  }

  file_prefix = params[KEY_FILE_PREFIX];
  if (file_prefix.empty()) {
    RKMEDIA_LOGI("Muxer will use default prefix\n");
  }

  auto number = [&](const char *key, int &value, int minimum) {
    auto it = params.find(key);
    return it == params.end() || it->second.empty() ||
           (ParseInt(it->second, value) && value >= minimum);
  };
  int with_time = 0, index = -1, duration = -1, pre = 0, cache = 0, id = 0;
  if (!number(KEY_FILE_TIME, with_time, 0) || with_time > 1 ||
      !number(KEY_FILE_INDEX, index, -1) ||
      !number(KEY_FILE_DURATION, duration, -1) ||
      !number(KEY_PRE_RECORD_TIME, pre, 0) ||
      !number(KEY_PRE_RECORD_CACHE_TIME, cache, 0) ||
      !number(KEY_MUXER_ID, id, 0)) {
    SetError(-EINVAL);
    return;
  }
  file_time_en = with_time != 0;
  file_index = index;
  file_duration = duration;
  pre_record_time = pre;
  pre_record_cache_time = cache;
  muxer_id = id;

  output_format = params[KEY_OUTPUTDATATYPE];
  if (output_format.empty() && is_use_customio) {
    RKMEDIA_LOGI("Muxer: output_data_type is null, no use customio.\n");
    is_use_customio = false;
  }

  std::string enable_streaming_s = params[KEY_ENABLE_STREAMING];
  if (!enable_streaming_s.empty()) {
    if (!enable_streaming_s.compare("false"))
      enable_streaming = false;
    else
      enable_streaming = true;
  }
  RKMEDIA_LOGI("Muxer:: enable_streaming is %d\n", enable_streaming.load());

  ffmpeg_avdictionary = params[KEY_MUXER_FFMPEG_AVDICTIONARY];

  for (auto param_str : separate_list) {
    MediaConfig enc_config = {};
    std::map<std::string, std::string> enc_params;
    if (!parse_media_param_map(param_str.c_str(), enc_params)) {
      continue;
    }

    if (!ParseMediaConfigFromMap(enc_params, enc_config)) {
      continue;
    }

    if (enc_config.type == Type::Video) {
      vid_enc_config = enc_config;
      video_in = true;
      RKMEDIA_LOGI("Found video encode config!\n");
    } else if (enc_config.type == Type::Audio) {
      aud_enc_config = enc_config;
      audio_in = true;
      RKMEDIA_LOGI("Found audio encode config!\n");
    }
  }

  std::string token;
  std::istringstream tokenStream(param);
  std::getline(tokenStream, token, FLOW_PARAM_SEPARATE_CHAR);
  muxer_param = token;

  SlotMap sm;
  sm.input_slots.push_back(0);
  sm.input_slots.push_back(1);
  // A control slot lets the worker finish queued audio and video before
  // closing, including when a source has already stopped sending frames.
  sm.input_slots.push_back(2);
  if (is_use_customio)
    sm.output_slots.push_back(0);
  sm.thread_model = Model::ASYNCCOMMON;
  sm.mode_when_full = InputMode::DROPFRONT;
  sm.input_maxcachenum.push_back(10);
  sm.input_maxcachenum.push_back(20);
  sm.input_maxcachenum.push_back(21);
  sm.fetch_block.push_back(false);
  sm.fetch_block.push_back(false);
  sm.fetch_block.push_back(false);
  sm.process = save_buffer;

  if (!InstallSlotMap(sm, "MuxerFlow", 0)) {
    SetError(-EINVAL);
    RKMEDIA_LOGI("Fail to InstallSlotMap for MuxerFlow\n");
    return;
  }
  SetFlowTag("MuxerFlow");
}

MuxerFlow::~MuxerFlow() {
  // StreamStop followed by Disable must not discard the final packets.
  // Joining happens after releasing the queue lock, including if a callback
  // queries the flow during trailer output.
  {
    AutoLockMutex guard(cond_mtx);
    while (IsEnable() && v_input.size() > 2 &&
           !v_input[2].cached_buffers.empty())
      cond_mtx.wait();
  }
  StopAllThread();
  if (!enable_streaming)
    StopStream();
  video_recorder = nullptr;
  video_extra = nullptr;
  vid_cached_buffers.clear();
  aud_cached_buffers.clear();
}

std::shared_ptr<VideoRecorder> MuxerFlow::NewRecorder(const char *path) {
  std::string param = std::string(muxer_param);
  std::shared_ptr<VideoRecorder> vrecorder = nullptr;
  PARAM_STRING_APPEND(param, KEY_OUTPUTDATATYPE, output_format.c_str());
  PARAM_STRING_APPEND(param, KEY_PATH, path);
  PARAM_STRING_APPEND(param, KEY_MUXER_FFMPEG_AVDICTIONARY,
                      ffmpeg_avdictionary);

  if (is_use_customio) {
    vrecorder = std::make_shared<VideoRecorder>(param.c_str(), this, path, 1);
    RKMEDIA_LOGI("use customio, output foramt is %s.\n", output_format.c_str());
  } else {
    vrecorder = std::make_shared<VideoRecorder>(param.c_str(), this, path, 0);
  }

  if (!vrecorder || !vrecorder->Ready()) {
    RKMEDIA_LOGI("Create video recoder failed, path:[%s]\n", path);
    return nullptr;
  } else {
    RKMEDIA_LOGI("Ready to recod new video file path:[%s]\n", path);
  }

  return vrecorder;
}

std::string MuxerFlow::GenFilePath() {
  std::ostringstream ostr;

  std::string path, prefix;
  GET_FILE_NAMES_CB callback;
  void *handle;
  {
    std::lock_guard<std::mutex> lock(settings_mutex);
    path = file_path;
    prefix = file_prefix;
    callback = file_name_cb;
    handle = file_name_handle;
  }
  if (callback) {
    char name[MUXER_FLOW_FILE_NAME_LEN] = {};
    if (callback(handle, name, muxer_id) || !*name ||
        !memchr(name, '\0', sizeof(name))) {
      RKMEDIA_LOGE("Invalid muxer file name callback result\n");
      return {};
    }
    return name;
  }
  if (!path.empty() && prefix.empty() && file_index < 0 && !file_time_en)
    return path;
  if (!path.empty())
    ostr << path << "/";
  ostr << prefix;

  if (file_time_en) {
    time_t t = time(NULL);
    struct tm tm = {};
    if (!LocalTime(t, tm))
      return {};
    char time_str[128] = {0};

    snprintf(time_str, 128, "_%d%02d%02d%02d%02d%02d", tm.tm_year + 1900,
             tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);

    ostr << time_str;
  }

  if (file_index >= 0) {
    ostr << "_" << file_index;
    if (file_index < INT64_MAX)
      ++file_index;
  }

  ostr << (output_format == "mpegts" ? ".ts" : ".mp4");

  return ostr.str();
}

int MuxerFlow::GetVideoExtradata(std::shared_ptr<MediaBuffer> vid_buffer) {
  CodecType c_type = vid_enc_config.vid_cfg.image_cfg.codec_type;
  int extra_size = 0;
  void *extra_ptr = NULL;

  if (c_type == CODEC_TYPE_H264)
    extra_ptr = GetSpsPpsFromBuffer(vid_buffer, extra_size, c_type);
  else if (c_type == CODEC_TYPE_H265)
    extra_ptr = GetVpsSpsPpsFromBuffer(vid_buffer, extra_size, c_type);

  if (extra_ptr && (extra_size > 0)) {
    video_extra = MediaBuffer::Alloc(extra_size);
    if (!video_extra || !video_extra->GetPtr()) {
      video_extra.reset();
      LOG_NO_MEMORY();
      return -1;
    }
    memcpy(video_extra->GetPtr(), extra_ptr, extra_size);
    video_extra->SetValidSize(extra_size);
  } else {
    RKMEDIA_LOGE("Muxer Flow: Intra Frame without sps pps\n");
  }

  return 0;
}

int MuxerFlow::Control(unsigned long int request, ...) {
  int ret = 0;
  va_list vl;
  va_start(vl, request);

  switch (request) {
  case S_START_SRTEAM: {
    StartStream();
  } break;
  case S_STOP_SRTEAM: {
    RequestStop();
  } break;
  case S_MANUAL_SPLIT_STREAM: {
    int duration = va_arg(vl, int);
    AutoLockMutex guard(cond_mtx);
    if (duration > 0 && enable_streaming) {
      RKMEDIA_LOGI("Muxer: manual split file duration = %d\n", duration);
      split_request = duration;
    }
  } break;
  case G_MUXER_GET_STATUS: {
    int *value = va_arg(vl, int *);
    if (value)
      *value = enable_streaming ? 1 : 0;
  } break;
  case S_MUXER_FILE_DURATION: {
    int duration = va_arg(vl, int);
    RKMEDIA_LOGI("Muxer:: file_duration is %d\n", duration);
    if (duration)
      file_duration = duration;
  } break;
  case S_MUXER_FILE_PATH: {
    std::lock_guard<std::mutex> lock(settings_mutex);
    const char *path = va_arg(vl, const char *);
    RKMEDIA_LOGI("Muxer:: file_path is %s\n", path ? path : "(null)");
    if (path && *path)
      file_path = path;
  } break;
  case S_MUXER_FILE_PREFIX: {
    std::lock_guard<std::mutex> lock(settings_mutex);
    const char *prefix = va_arg(vl, const char *);
    RKMEDIA_LOGI("Muxer:: file_prefix is %s\n", prefix ? prefix : "(null)");
    if (prefix && *prefix)
      file_prefix = prefix;
  } break;
  case S_MUXER_FILE_NAME_CB: {
    std::lock_guard<std::mutex> lock(settings_mutex);
    file_name_cb = va_arg(vl, GET_FILE_NAMES_CB);
    file_name_handle = va_arg(vl, void *);
  } break;
  default:
    ret = -1;
    break;
  }

  va_end(vl);
  return ret;
}

void MuxerFlow::StartStream() {
  {
    AutoLockMutex guard(cond_mtx);
    if (enable_streaming.exchange(true))
      return;
  }
  {
    MuxerEvent muxer_event;
    memset(&muxer_event, 0, sizeof(MuxerEvent));
    muxer_event.type = MUX_EVENT_STREAM_START;
    DispatchEvent(&muxer_event);
  }
}

void MuxerFlow::RequestStop() {
  AutoLockMutex guard(cond_mtx);
  if (!enable_streaming.exchange(false) || !IsEnable())
    return;
  split_request = 0;
  // ASYNCCOMMON consumes at most one element per slot in each iteration.
  // Position this marker after all current input, without taking space from
  // either media queue. Repeated stops at the same position coalesce.
  const auto rounds = std::max(v_input[0].cached_buffers.size(),
                               v_input[1].cached_buffers.size());
  auto &control = v_input[2].cached_buffers;
  if (control.size() <= rounds)
    control.resize(rounds + 1);
  control[rounds] = stop_marker;
  cond_mtx.notify();
}

bool MuxerFlow::Recording() {
  AutoLockMutex guard(cond_mtx);
  return enable_streaming || !v_input[2].cached_buffers.empty();
}

void MuxerFlow::StopStream() {
  if (video_recorder) {
    video_recorder.reset();
    video_extra = nullptr;

    // Send Stream Stop event
    {
      MuxerEvent muxer_event;
      memset(&muxer_event, 0, sizeof(MuxerEvent));
      muxer_event.type = MUX_EVENT_STREAM_STOP;
      DispatchEvent(&muxer_event);
    }
  }

  manual_split_record = false;
  vid_cached_buffers.clear();
  aud_cached_buffers.clear();
  AutoLockMutex guard(cond_mtx);
  cond_mtx.notify();
}

void MuxerFlow::CheckRecordEnd(int64_t duration_us,
                               std::shared_ptr<MediaBuffer> vid_buffer) {
  if (duration_us <= 0 || last_ts == 0)
    return;

  if (!video_in || video_recorder == nullptr || vid_buffer == nullptr)
    return;

  if (!(vid_buffer->GetUserFlag() & MediaBuffer::kIntra))
    return;

  const int64_t current = vid_buffer->GetUSTimeStamp();
  if (current < last_ts)
    return;
  const uint64_t elapsed = uint64_t(current) - uint64_t(last_ts);
  if (elapsed >= uint64_t(duration_us) * 1000000) {
    real_file_duration = std::min<uint64_t>(INT_MAX, elapsed / 1000);
    video_recorder.reset();
    video_extra = nullptr;

    manual_split_record = false;
  }
}

void MuxerFlow::ManualSplit() {
  if (video_recorder) {
    video_recorder.reset();
    video_extra = nullptr;
  }

  manual_split_record = true;
}

void MuxerFlow::Cache(std::deque<std::shared_ptr<MediaBuffer>> &frames,
                      const std::shared_ptr<MediaBuffer> &buffer) {
  const int64_t now = buffer->GetUSTimeStamp();
  if (!frames.empty() && now <= frames.back()->GetUSTimeStamp())
    frames.clear();
  const auto span = uint64_t(pre_record_cache_time) * 1000000;
  while (!frames.empty() &&
         uint64_t(now) - uint64_t(frames.front()->GetUSTimeStamp()) >= span)
    frames.pop_front();
  frames.push_back(buffer);
}

bool MuxerFlow::PreRecordWrite(int64_t timestamp) {
  if (!manual_split_record || !video_in || !pre_record_time ||
      pre_record_cache_time < pre_record_time || vid_cached_buffers.empty())
    return true;

  // Choose the closest preceding keyframe, or the first available one
  // inside the requested window. Timestamps also work with variable FPS.
  const auto window = uint64_t(pre_record_time) * 1000000;
  const auto span = uint64_t(pre_record_cache_time) * 1000000;
  auto first = vid_cached_buffers.end();
  for (auto it = vid_cached_buffers.begin(); it != vid_cached_buffers.end(); ++it) {
    const auto &frame = *it;
    const auto pts = frame->GetUSTimeStamp();
    if (pts >= timestamp)
      break;
    const uint64_t age = uint64_t(timestamp) - uint64_t(pts);
    if (age > span || !(frame->GetUserFlag() & MediaBuffer::kIntra))
      continue;
    if (age >= window || first == vid_cached_buffers.end())
      first = it;
    if (age <= window)
      break;
  }
  if (first == vid_cached_buffers.end() || GetVideoExtradata(*first) ||
      !video_extra)
    return true;

  last_ts = (*first)->GetUSTimeStamp();
  auto audio = aud_cached_buffers.begin();
  while (audio != aud_cached_buffers.end() && (*audio)->GetUSTimeStamp() < last_ts)
    ++audio;
  for (auto it = first; it != vid_cached_buffers.end(); ++it) {
    if ((*it)->GetUSTimeStamp() >= timestamp)
      break;
    if (!video_recorder->Write(this, *it))
      return false;
    auto next = it + 1;
    const int64_t end = next == vid_cached_buffers.end()
                            ? timestamp
                            : std::min(timestamp, (*next)->GetUSTimeStamp());
    while (audio != aud_cached_buffers.end() && (*audio)->GetUSTimeStamp() < end) {
      if (!video_recorder->Write(this, *audio++))
        return false;
    }
  }
  return true;
}

bool save_buffer(Flow *f, MediaBufferVector &input) {
  auto *flow = static_cast<MuxerFlow *>(f);
  if (input[2] == flow->stop_marker)
    flow->StopStream();

  const auto &video = input[0];
  const auto &audio = input[1];
  if (!video && !audio)
    return true;
  if (!flow->Recording())
    return true;

  auto &recorder = flow->video_recorder;
  const auto fail = [&]() {
    recorder.reset();
    flow->video_extra.reset();
    flow->enable_streaming = false;
    flow->manual_split_record = false;
    flow->split_request = 0;
    return false;
  };
  if (video) {
    const int duration = flow->split_request.exchange(0);
    if (duration > 0) {
      flow->manual_split_file_duration = duration;
      flow->ManualSplit();
    }
  }
  const int64_t duration = flow->manual_split_record
                               ? flow->manual_split_file_duration
                               : flow->file_duration.load();
  flow->CheckRecordEnd(duration, video);
  if (!recorder) {
    const auto name = flow->GenFilePath();
    if (name.empty() && !flow->is_use_customio) {
      MuxerEvent event = {};
      event.type = MUX_EVENT_ERR_CREATE_FILE_FAIL;
      event.value = -EINVAL;
      flow->DispatchEvent(&event);
      return fail();
    }
    recorder = flow->NewRecorder(name.c_str());
    flow->last_ts = 0;
    flow->real_file_duration = 0;
    if (!recorder || (video && !flow->PreRecordWrite(video->GetUSTimeStamp())))
      return fail();
  }

  // Write the current packet only once, after replaying earlier packets.
  if (flow->video_in && video) {
    if (!flow->video_extra && (video->GetUserFlag() & MediaBuffer::kIntra) &&
        flow->GetVideoExtradata(video))
      return fail();
    if (!recorder->Write(flow, video))
      return fail();
    if (!flow->last_ts || video->GetUSTimeStamp() < flow->last_ts)
      flow->last_ts = video->GetUSTimeStamp();
  }
  if (flow->audio_in && audio && !recorder->Write(flow, audio))
    return fail();
  if (flow->pre_record_time && flow->pre_record_cache_time >= flow->pre_record_time) {
    if (flow->video_in && video)
      flow->Cache(flow->vid_cached_buffers, video);
    if (flow->audio_in && audio)
      flow->Cache(flow->aud_cached_buffers, audio);
  }
  return true;
}

DEFINE_FLOW_FACTORY(MuxerFlow, Flow)
const char *FACTORY(MuxerFlow)::ExpectedInputDataType() { return nullptr; }
const char *FACTORY(MuxerFlow)::OutPutDataType() { return ""; }

VideoRecorder::VideoRecorder(const char *param, Flow *f, const char *rpath,
                             int customio)
    : vid_stream_id(-1), aud_stream_id(-1), muxer_flow(f), record_path(rpath) {
  muxer =
      easymedia::REFLECTOR(Muxer)::Create<easymedia::Muxer>("ffmpeg", param);
  if (!muxer || !muxer_flow) {
    RKMEDIA_LOGE("Create muxer ffmpeg failed\n");
    ProcessEvent(MUX_EVENT_ERR_CREATE_FILE_FAIL, -1);
    return;
  }
  if (customio && !muxer->SetWriteCallback(muxer_flow, &muxer_buffer_callback)) {
    muxer.reset();
    ProcessEvent(MUX_EVENT_ERR_CREATE_FILE_FAIL, -1);
    return;
  }

  MuxerFlow *muxer_flow_ptr = static_cast<MuxerFlow *>(muxer_flow);
  if (muxer_flow_ptr->manual_split_record)
    ProcessEvent(MUX_EVENT_FILE_BEGIN,
                 (int)muxer_flow_ptr->manual_split_file_duration);
  else
    ProcessEvent(MUX_EVENT_FILE_BEGIN, (int)muxer_flow_ptr->file_duration.load());
}

VideoRecorder::~VideoRecorder() {
  if (!muxer || !muxer_flow)
    return;
  if (vid_stream_id != -1) {
    if (!muxer->Write(nullptr, vid_stream_id))
      ProcessEvent(MUX_EVENT_ERR_WRITE_FILE_FAIL, -1);
  }

  MuxerFlow *muxer_flow_ptr = static_cast<MuxerFlow *>(muxer_flow);
  if (muxer_flow_ptr->manual_split_record) {
    ProcessEvent(MUX_EVENT_MANUAL_SPLIT_END,
                 (int)muxer_flow_ptr->real_file_duration);
  } else {
    ProcessEvent(MUX_EVENT_FILE_END, (int)muxer_flow_ptr->real_file_duration);
  }

  if (muxer) {
    muxer.reset();
  }
}

void VideoRecorder::ProcessEvent(MuxerEventType event_type, int value) {
  if (muxer_flow) {
    MuxerEvent muxer_event;
    memset(&muxer_event, 0, sizeof(MuxerEvent));
    muxer_event.type = event_type;
    if (strlen(record_path.c_str())) {
      record_path.copy(muxer_event.file_name, sizeof(muxer_event.file_name) - 1);
      muxer_event.value = value;
    }
    muxer_flow->DispatchEvent(&muxer_event);
  }
}

void VideoRecorder::ClearStream() {
  vid_stream_id = -1;
  aud_stream_id = -1;
}

bool VideoRecorder::Write(MuxerFlow *f, std::shared_ptr<MediaBuffer> buffer) {
  if (!muxer || !f)
    return false;
  MuxerFlow *flow = static_cast<MuxerFlow *>(f);
  if (flow->video_in && flow->video_extra && vid_stream_id == -1) {
    if (!muxer->NewMuxerStream(flow->vid_enc_config, flow->video_extra,
                               vid_stream_id)) {
      RKMEDIA_LOGE("NewMuxerStream failed for video\n");
      ProcessEvent(MUX_EVENT_ERR_CREATE_FILE_FAIL, -1);
      return false;
    } else {
      RKMEDIA_LOGI("Video: create video stream finished!\n");
    }

    if (flow->audio_in) {
      if (!muxer->NewMuxerStream(flow->aud_enc_config, nullptr,
                                 aud_stream_id)) {
        RKMEDIA_LOGE("NewMuxerStream failed for audio\n");
        ProcessEvent(MUX_EVENT_ERR_CREATE_FILE_FAIL, -2);
        ClearStream();
        return false;
      } else {
        RKMEDIA_LOGI("Audio: create audio stream finished!\n");
      }
    }

    auto header = muxer->WriteHeader(vid_stream_id);
    if (!header) {
      RKMEDIA_LOGI("WriteHeader on video stream return nullptr\n");
      ClearStream();
      ProcessEvent(MUX_EVENT_ERR_WRITE_FILE_FAIL, 0);
      return false;
    }
  }

  if (buffer->GetType() == Type::Video && vid_stream_id != -1) {
    if (nullptr == muxer->Write(buffer, vid_stream_id)) {
      RKMEDIA_LOGE("Write on video stream return nullptr\n");
      ClearStream();
      ProcessEvent(MUX_EVENT_ERR_WRITE_FILE_FAIL, -1);
      return false;
    }
  } else if (buffer->GetType() == Type::Audio && aud_stream_id != -1) {
    if (nullptr == muxer->Write(buffer, aud_stream_id)) {
      RKMEDIA_LOGE("Write on audio stream return nullptr\n");
      ClearStream();
      ProcessEvent(MUX_EVENT_ERR_WRITE_FILE_FAIL, -2);
      return false;
    }
  }

  return true;
}

} // namespace easymedia
