// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <assert.h>

#include "../parse_number.h"
#include "buffer.h"
#include "filter.h"
#include "flow.h"
#include "image.h"
#include "key_string.h"
#include "mixer_luma.h"
#ifdef RKMEDIA_RGA_EMULATOR
#include "../rkrga/regions.h"
#endif

namespace easymedia {

static bool do_filters(Flow *f, MediaBufferVector &input_vector);

class FilterFlow : public Flow {
public:
  FilterFlow(const char *param);
  virtual ~FilterFlow() {
    AutoPrintLine apl(__func__);
    StopAllThread();
  }
  static const char *GetFlowName() { return "filter"; }
  virtual int Control(unsigned long int request, ...) final {
    va_list vl;
    va_start(vl, request);
    if (request == S_ALLOW_THROUGH_COUNT) {
      int *count = va_arg(vl, int *);
      va_end(vl);
      if (!count || filters.empty())
        return -EINVAL;
      int ret = 0;
      for (auto &filter : filters)
        ret |= filter->IoCtrl(request, count);
      return ret;
    }
    void *arg = request == S_RGA_STOP_LUMA ? nullptr : va_arg(vl, void *);
    va_end(vl);
    if ((!arg && request != S_RGA_STOP_LUMA) || filters.empty())
      return -EINVAL;

    int index;
    switch (request) {
    case kMixerReadLuma:
      index = static_cast<MixerLuma *>(arg)->region.priv;
      break;
    case G_RGA_REGION_LUMA:
      index = static_cast<ImageRegionLuma *>(arg)->priv;
      break;
    case S_RGA_OSD_INFO:
    case G_RGA_OSD_INFO:
      index = static_cast<ImageOsd *>(arg)->priv;
      break;
    case S_RGA_SHOW:
    case S_RGA_HIDE:
    case kMixerCancelLuma:
      index = *static_cast<int *>(arg);
      break;
    case S_RGA_LINE_INFO:
    case G_RGA_LINE_INFO:
      index = static_cast<ImageBorder *>(arg)->priv;
      break;
    default: {
      int ret = 0;
      for (auto &filter : filters)
        ret |= filter->IoCtrl(request, arg);
      return ret;
    }
    }
    if (index < 0 || static_cast<size_t>(index) >= filters.size())
      return -EINVAL;
    return filters[index]->IoCtrl(request, arg);
  }

private:
  std::vector<std::shared_ptr<Filter>> filters;
  bool support_async;
  bool mixer = false;
  MediaBuffer::MemType output_memory = MediaBuffer::MemType::MEM_HARD_WARE;
  PixelFormat input_pix_fmt; // a hack for rga copy yuyv, by set fake rgb565
  ImageInfo out_img_info = {};
  std::shared_ptr<BufferPool> buffer_pool;

  friend bool do_filters(Flow *f, MediaBufferVector &input_vector);
};

FilterFlow::FilterFlow(const char *param)
    : support_async(true),
      input_pix_fmt(PIX_FMT_NONE) {
  memset(&out_img_info, 0, sizeof(out_img_info));
  out_img_info.pix_fmt = PIX_FMT_NONE;
  std::list<std::string> separate_list;
  std::map<std::string, std::string> params;
  if (!ParseWrapFlowParams(param, params, separate_list)) {
    SetError(-EINVAL);
    return;
  }
  std::string &name = params[KEY_NAME];
  const char *filter_name = name.c_str();
  // check input/output type
  std::string &&rule = gen_datatype_rule(params);
  if (!rule.empty()) {
    if (!REFLECTOR(Filter)::IsMatch(filter_name, rule.c_str())) {
      RKMEDIA_LOGI("Unsupport for filter %s : [%s]\n", filter_name,
                   rule.c_str());
      SetError(-EINVAL);
      return;
    }
  }
  input_pix_fmt = StringToPixFmt(params[KEY_INPUTDATATYPE].c_str());
  SlotMap sm;
  int input_maxcachenum = 2;
  ParseParamToSlotMap(params, sm, input_maxcachenum);
  if (sm.thread_model == Model::NONE)
    sm.thread_model =
        !params[KEY_FPS].empty() ? Model::ASYNCATOMIC : Model::SYNC;
  if (sm.mode_when_full == InputMode::NONE)
    sm.mode_when_full = InputMode::DROPCURRENT;
  int input_idx = 0;
  for (auto &param_str : separate_list) {
    auto filter =
        REFLECTOR(Filter)::Create<Filter>(filter_name, param_str.c_str());
    if (!filter) {
      RKMEDIA_LOGI("Fail to create filter %s<%s>\n", filter_name,
                   param_str.c_str());
      SetError(-EINVAL);
      return;
    }
    filters.push_back(filter);
    sm.input_slots.push_back(input_idx++);
    sm.input_maxcachenum.push_back(input_maxcachenum);
  }
  sm.output_slots.push_back(0);
  auto &hold = params[KEY_OUTPUT_HOLD_INPUT];
  if (filters.empty()) {
    SetError(-EINVAL);
    return;
  }
  mixer = filters.size() > 1 && name == "rkrga";
#ifdef RKMEDIA_RGA_EMULATOR
  if (name == "rkrga" && RgaDeviceStatus() == -ENODEV)
    output_memory = MediaBuffer::MemType::MEM_COMMON;
#endif
  if (!hold.empty()) {
    int value;
    if (!ParseInt(hold, value) || value < 0 ||
        value > static_cast<int>(HoldInputMode::INHERIT_FORM_INPUT)) {
      SetError(-EINVAL);
      return;
    }
    sm.hold_input.push_back(static_cast<HoldInputMode>(value));
  }

  sm.process = do_filters;
  std::string tag = "FilterFlow:";
  tag.append(filter_name);
  errno = 0;
  if (filters[0]->SendInput(nullptr) == -1 && errno == ENOSYS) {
    support_async = false;
    if (input_pix_fmt != PIX_FMT_NONE &&
        !ParseImageInfoFromMap(params, out_img_info, false)) {
      if (filters.size() > 1) {
        RKMEDIA_LOGI("missing out image info for multi filters\n");
        SetError(-EINVAL);
        return;
      }
    }
    // Create buffer pool with vir_height and vir_width.
    std::string &mem_type = params[KEY_MEM_TYPE];
    std::string &mem_cnt = params[KEY_MEM_CNT];
    if ((input_pix_fmt != PIX_FMT_NONE) && (out_img_info.vir_height > 0) &&
        (out_img_info.vir_width > 0) && (!mem_type.empty()) &&
        (!mem_cnt.empty())) {
      RKMEDIA_LOGI("%s: Enable BufferPool! memtype:%s, memcnt:%s\n",
                   tag.c_str(), mem_type.c_str(), mem_cnt.c_str());

      int m_cnt;
      if (!ParseInt(mem_cnt, m_cnt) || m_cnt <= 0) {
        RKMEDIA_LOGE("%s: mem_cnt %s invalid!\n", tag.c_str(), mem_cnt.c_str());
        SetError(-EINVAL);
        return;
      }
      //if downflow is jpeg encoder, need 16bypte align
      const int m_size = CalPixFmtSize(out_img_info, 16);
      if (m_size <= 0) {
        SetError(-EINVAL);
        return;
      }
      const auto m_type = (mem_type == KEY_MEM_HARDWARE &&
                           output_memory == MediaBuffer::MemType::MEM_COMMON)
                              ? output_memory
                              : StringToMemType(mem_type.c_str());

      buffer_pool = std::make_shared<BufferPool>(m_cnt, m_size, m_type);
      if (!buffer_pool->IsValid()) {
        SetError(-ENOMEM);
        return;
      }
    }
  }
  if (!InstallSlotMap(sm, tag, -1)) {
    RKMEDIA_LOGI("Fail to InstallSlotMap for %s\n", tag.c_str());
    SetError(-EINVAL);
    return;
  }
  SetFlowTag(tag);
}

// A recycled composite may still contain pixels from a disconnected input.
// Only clear partial mixes. Complete mixes stay on the normal DMA path.
static bool ClearMixerFrame(MediaBuffer &out, const ImageInfo &info) {
  const int bytes = CalPixFmtSize(info);
  if (bytes <= 0 || size_t(bytes) > out.GetSize() || !out.GetPtr())
    return false;
  auto *data = static_cast<unsigned char *>(out.GetPtr());
  out.BeginCPUAccess(false);
  switch (info.pix_fmt) {
  case PIX_FMT_YUV420P:
  case PIX_FMT_NV12:
  case PIX_FMT_NV21:
  case PIX_FMT_YUV422P:
  case PIX_FMT_NV16:
  case PIX_FMT_NV61: {
    const size_t y = size_t(info.vir_width) * info.vir_height;
    memset(data, 16, y);
    memset(data + y, 128, bytes - y);
    break;
  }
  case PIX_FMT_YUYV422:
  case PIX_FMT_UYVY422: {
    const bool y_first = info.pix_fmt == PIX_FMT_YUYV422;
    for (int i = 0; i < bytes; i += 2) {
      data[i] = y_first ? 16 : 128;
      data[i + 1] = y_first ? 128 : 16;
    }
    break;
  }
  default:
    memset(data, 0, bytes);
    break;
  }
  out.EndCPUAccess(false);
  return true;
}

bool do_filters(Flow *f, MediaBufferVector &input_vector) {
  FilterFlow *flow = static_cast<FilterFlow *>(f);
  int i = 0;
  size_t inputs = 0;
  bool emitted = false;
  assert(flow->filters.size() == input_vector.size());
  for (const auto &in : input_vector)
    if (in)
      ++inputs;
  if (!inputs)
    return false;
  std::shared_ptr<MediaBuffer> out_buffer;
  if (!flow->support_async) {
    const auto &info = flow->out_img_info;
    if (info.pix_fmt == PIX_FMT_NONE) {
      out_buffer = std::make_shared<MediaBuffer>();
    } else {
      if (info.vir_width > 0 && info.vir_height > 0) {
        if (flow->buffer_pool) {
          auto mb = flow->buffer_pool->GetBuffer(false);
          if (!mb) {
            RKMEDIA_LOGE("%s: buffer_pool get null buffer!\n",
                         flow->GetFlowTag());
            return false;
          }
          out_buffer = std::make_shared<ImageBuffer>(*(mb.get()), info);
        } else {
          //if downflow is jpeg encoder, need 16bypte align
          const int size = CalPixFmtSize(info, 16);
          if (size <= 0)
            return false;
          auto mb = MediaBuffer::Alloc2(size, flow->output_memory);
          if (!mb.GetSize())
            return false;
          out_buffer = std::make_shared<ImageBuffer>(mb, info);
        }
      } else {
        auto ib = std::make_shared<ImageBuffer>();
        if (ib) {
          ib->GetImageInfo().pix_fmt = info.pix_fmt;
          out_buffer = ib;
        }
      }
    }
  }
  if (flow->mixer && inputs < input_vector.size() &&
      (!out_buffer || !ClearMixerFrame(*out_buffer, flow->out_img_info)))
    return false;
  for (auto &filter : flow->filters) {
    auto &in = input_vector[i];
    if (!in) {
      i++;
      continue;
    }
    if (flow->support_async) {
      auto drain = [&] {
        bool progress = false;
        while (auto out = filter->FetchOutput()) {
          progress = true;
          if (flow->SetOutput(out, 0))
            emitted = true;
        }
        return progress;
      };
      // SendInput on this flow would reacquire the synchronous input lock.
      // Free queue space in the filter itself and retry once after progress.
      int ret = filter->SendInput(in);
      if (ret == -EAGAIN && drain())
        ret = filter->SendInput(in);
      if (!ret)
        drain();
      else
        RKMEDIA_LOGE("Filter input %d failed: %d\n", i, ret);
    } else {
      if (filter->Process(in, out_buffer))
        return false;
#ifdef RKMEDIA_TIMESTAMP_DEBUG
      // Pass TsNodeInfo to new buffer.
      if (in && out_buffer)
        out_buffer->TimeStampCopy(in);
#endif // RKMEDIA_TIMESTAMP_DEBUG
    }
    i++;
  }
  return flow->support_async ? emitted : flow->SetOutput(out_buffer, 0);
}

DEFINE_FLOW_FACTORY(FilterFlow, Flow)
// TODO!
const char *FACTORY(FilterFlow)::ExpectedInputDataType() { return ""; }
// TODO!
const char *FACTORY(FilterFlow)::OutPutDataType() { return ""; }

} // namespace easymedia
