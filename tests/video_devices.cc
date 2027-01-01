#include "buffer.h"
#include "check.h"
#include "flow.h"
#include "rkmedia_api.h"
#include "stream.h"

#include <atomic>
#include <chrono>
#include <climits>
#include <cstring>
#include <future>

namespace easymedia {

namespace {
std::atomic<int> writes{0};
std::atomic<bool> pause_capture{false};
}

class DeviceProbe : public Stream {
public:
  explicit DeviceProbe(const char *args) {
    std::map<std::string, std::string> params;
    CHECK(parse_media_param_map(args, params));
    device = params[KEY_DEVICE];
  }
  int Open() override { return device == "probe" ? 0 : -EINVAL; }
  int Close() override { return 0; }
  long Tell() override { return -1; }
  int Seek(int64_t, int) override { return -1; }
  size_t Read(void *, size_t, size_t) override { return 0; }
  size_t Write(const void *, size_t, size_t) override { return 0; }
  bool Write(std::shared_ptr<MediaBuffer> frame) override {
    CHECK(frame && frame->GetUSTimeStamp() == 567);
    ++writes;
    return true;
  }

private:
  std::string device;
};

class VideoInputProbe : public DeviceProbe {
public:
  using DeviceProbe::DeviceProbe;
  using DeviceProbe::Read;
  static const char *GetStreamName() { return "v4l2_capture_stream"; }
  std::shared_ptr<MediaBuffer> Read() override {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    if (pause_capture) {
      paused = true;
      return nullptr;
    }
    const ImageInfo info = {PIX_FMT_NV12, 128, 64, 144, 64};
    auto memory = MediaBuffer::Alloc(CalPixFmtSize(info));
    CHECK(memory);
    auto image = std::make_shared<ImageBuffer>(*memory, info);
    auto *p = static_cast<unsigned char *>(image->GetPtr());
    memset(p, 0, image->GetSize());
    std::lock_guard<std::mutex> guard(mutex);
    for (int y = 0; y < 64; ++y)
      memset(p + 144 * y, active ? picture[0] : 17 + y, 128);
    return image;
  }
  int IoCtrl(unsigned long request, ...) override {
    std::lock_guard<std::mutex> guard(mutex);
    if (request == S_STREAM_OFF)
      return 0;
    if (request == S_ENABLE_USER_PICTURE || request == S_DISABLE_USER_PICTURE) {
      if (request == S_ENABLE_USER_PICTURE && picture.empty())
        return -EINVAL;
      active = request == S_ENABLE_USER_PICTURE;
      return 0;
    }
    va_list vl;
    va_start(vl, request);
    void *arg = va_arg(vl, void *);
    va_end(vl);
    if (request == S_INSERT_USER_PICTURE) {
      auto pic = static_cast<UserPicArg *>(arg);
      CHECK(pic && pic->size == 128 * 64 * 3 / 2 && pic->data);
      auto *p = static_cast<unsigned char *>(pic->data);
      picture.assign(p, p + pic->size);
      return 0;
    }
    if (request == S_RGA_LINE_INFO || request == S_RGA_OSD_INFO)
      return arg ? 0 : -EINVAL;
    return -ENOSYS;
  }

  static std::atomic<bool> paused;

private:
  std::mutex mutex;
  bool active = false;
  std::vector<unsigned char> picture;
};
std::atomic<bool> VideoInputProbe::paused{false};

class VideoOutputProbe : public DeviceProbe {
public:
  using DeviceProbe::DeviceProbe;
  int IoCtrl(unsigned long request, ...) override {
    return request == S_STREAM_OFF ? 0 : -EINVAL;
  }
  static const char *GetStreamName() { return "v4l2_output_stream"; }
};

class DisplayProbe : public DeviceProbe {
public:
  using DeviceProbe::DeviceProbe;
  static const char *GetStreamName() { return "drm_output_stream"; }
  int IoCtrl(unsigned long request, ...) override {
    va_list vl;
    va_start(vl, request);
    void *arg = va_arg(vl, void *);
    va_end(vl);
    CHECK(arg);
    auto *rect = static_cast<ImageRect *>(arg);
    switch (request) {
    case G_PLANE_IMAGE_INFO:
      *static_cast<ImageInfo *>(arg) = {PIX_FMT_NV12, 128, 64, 128, 64};
      break;
    case G_SRC_DST_RECT:
      rect[0] = src;
      rect[1] = dst;
      break;
    case S_SOURCE_RECT:
      src = *rect;
      break;
    case S_DESTINATION_RECT:
      dst = *rect;
      break;
    case S_SRC_DST_RECT:
      src = rect[0];
      dst = rect[1];
      break;
    default:
      return -EINVAL;
    }
    return 0;
  }

private:
  ImageRect src{0, 0, 128, 64}, dst{0, 0, 128, 64};
};

DEFINE_STREAM_FACTORY(VideoInputProbe, Stream)
const char *FACTORY(VideoInputProbe)::ExpectedInputDataType() { return nullptr; }
const char *FACTORY(VideoInputProbe)::OutPutDataType() { return ""; }
DEFINE_STREAM_FACTORY(VideoOutputProbe, Stream)
const char *FACTORY(VideoOutputProbe)::ExpectedInputDataType() { return ""; }
const char *FACTORY(VideoOutputProbe)::OutPutDataType() { return nullptr; }
DEFINE_STREAM_FACTORY(DisplayProbe, Stream)
const char *FACTORY(DisplayProbe)::ExpectedInputDataType() { return ""; }
const char *FACTORY(DisplayProbe)::OutPutDataType() { return nullptr; }
} // namespace easymedia

using namespace easymedia;

static void Capture() {
  char node[] = "probe";
  VI_CHN_ATTR_S attr = {node, 128, 64, IMAGE_TYPE_NV12, 3,
                        VI_CHN_BUF_TYPE_MMAP, VI_WORK_MODE_NORMAL};
  const int input = VI_MAX_CHN_NUM - 1;
  CHECK(RK_MPI_VI_EnableChn(0, input) != 0);
  CHECK(RK_MPI_VI_SetChnAttr(0, input, nullptr) != 0);
  CHECK(RK_MPI_VI_GetChnAttr(0, input, &attr) != 0);
  CHECK(RK_MPI_VI_StartRegionLuma(input) != 0);
  CHECK(RK_MPI_VI_StopRegionLuma(input) != 0);
  CHECK(RK_MPI_VI_StartStream(0, input) != 0);
  CHECK(!RK_MPI_VI_SetChnAttr(0, input, &attr));
  node[0] = 'x';
  VI_CHN_ATTR_S result = {};
  CHECK(!RK_MPI_VI_GetChnAttr(0, input, &result));
  CHECK(!strcmp(result.pcVideoNode, "probe"));
  CHECK(!RK_MPI_VI_EnableChn(0, input));
  CHECK(RK_MPI_VI_EnableChn(0, input) != 0);
  CHECK(!RK_MPI_VI_StartRegionLuma(input));
  RECT_S rect = {16, 8, 24, 2};
  VIDEO_REGION_INFO_S regions = {1, &rect};
  RK_U64 sum = 0;
  CHECK(RK_MPI_VI_GetChnRegionLuma(0, input, &regions, &sum, 5) ==
        -RK_ERR_VI_TIMEOUT);
  CHECK(!RK_MPI_SYS_SetMediaBufferDepth(RK_ID_VI, input, 0));
  CHECK(!RK_MPI_VI_StartStream(0, input));
  CHECK(!RK_MPI_VI_GetChnRegionLuma(0, input, &regions, &sum, 1000));
  CHECK(sum == (25 + 26) * 24);
  rect.u32Width = UINT_MAX;
  CHECK(RK_MPI_VI_GetChnRegionLuma(0, input, &regions, &sum, 0) != 0);
  rect.u32Width = 24;
  CHECK(RK_MPI_VI_EnableUserPic(input) != 0);
  unsigned char data[128 * 64 * 3 / 2];
  memset(data, 109, sizeof(data));
  VI_USERPIC_ATTR_S picture = {IMAGE_TYPE_NV12, 128, 64, data};
  CHECK(RK_MPI_VI_SetUserPic(input, nullptr) != 0);
  CHECK(!RK_MPI_VI_SetUserPic(input, &picture));
  memset(data, 0, sizeof(data));
  CHECK(!RK_MPI_VI_EnableUserPic(input));
  for (int i = 0; i < 4; ++i)
    CHECK(!RK_MPI_VI_GetChnRegionLuma(0, input, &regions, &sum, 1000));
  CHECK(sum == 109 * 24 * 2);
  CHECK(!RK_MPI_VI_DisableUserPic(input));
  OSD_REGION_INFO_S r = {REGION_ID_1, 0, 0, 32, 32, 0, 1};
  COVER_INFO_S color = {PIXEL_FORMAT_ARGB_8888, 0xffffffffu};
  BITMAP_S bitmap = {PIXEL_FORMAT_ARGB_8888, 32, 32, data};
  CHECK(RK_MPI_VI_RGN_SetCover(0, input, &r, nullptr) != 0);
  CHECK(RK_MPI_VI_RGN_SetBitMap(0, input, &r, nullptr) != 0);
  CHECK(!RK_MPI_VI_RGN_SetCover(0, input, &r, &color));
  CHECK(!RK_MPI_VI_RGN_SetBitMap(0, input, &r, &bitmap));
  r.u8Enable = 0;
  CHECK(!RK_MPI_VI_RGN_SetCover(0, input, &r, nullptr));
  CHECK(!RK_MPI_VI_RGN_SetBitMap(0, input, &r, nullptr));
  pause_capture = true;
  for (int i = 0; i < 1000 && !VideoInputProbe::paused; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  CHECK(VideoInputProbe::paused);
  CHECK(!RK_MPI_VI_StopRegionLuma(input));
  for (bool close : {false, true}) {
    auto waiter = std::async(std::launch::async, [&] {
      return RK_MPI_VI_GetChnRegionLuma(0, input, &regions, &sum, -1);
    });
    CHECK(waiter.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
    if (close)
      CHECK(!RK_MPI_VI_DisableChn(0, input));
    else
      CHECK(!RK_MPI_VI_StopRegionLuma(input));
    CHECK(waiter.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(waiter.get() != 0);
  }
  pause_capture = false;
  CHECK(!RK_MPI_VI_DisableChn(0, input));
}

static void Output() {
  char node[] = "probe";
  VP_CHN_ATTR_S attr = {node, 128, 64, IMAGE_TYPE_NV12, 3,
                        VP_CHN_BUF_TYPE_DMA, VP_WORK_MODE_NORMAL};
  const int output = VP_MAX_CHN_NUM - 1;
  CHECK(RK_MPI_VP_SetChnAttr(0, output, nullptr) != 0);
  CHECK(RK_MPI_VP_EnableChn(0, output) != 0);
  CHECK(!RK_MPI_VP_SetChnAttr(0, output, &attr));
  node[0] = 'x';
  CHECK(!RK_MPI_VP_EnableChn(0, output));
  node[0] = 'p';
  VO_CHN_ATTR_S display = {};
  display.pcDevNode = node;
  display.enImgType = IMAGE_TYPE_NV12;
  const int plane = VO_MAX_CHN_NUM - 1;
  CHECK(RK_MPI_VO_SetChnAttr(plane, &display) != 0);
  CHECK(RK_MPI_VO_GetChnAttr(plane, &display) != 0);
  CHECK(RK_MPI_VO_CreateChn(plane, nullptr) != 0);
  CHECK(!RK_MPI_VO_CreateChn(plane, &display));
  node[0] = 'x';
  CHECK(!RK_MPI_VO_GetChnAttr(plane, &display));
  CHECK(!strcmp(display.pcDevNode, "probe"));
  CHECK(display.u32Width == 128 && display.u32Height == 64);
  display.stImgRect = {8, 0, 80, 48};
  display.stDispRect = {16, 0, 80, 48};
  CHECK(!RK_MPI_VO_SetChnAttr(plane, &display));
  display.stImgRect.u32Width = UINT_MAX;
  CHECK(RK_MPI_VO_SetChnAttr(plane, &display) != 0);
  CHECK(!RK_MPI_VO_GetChnAttr(plane, &display));
  CHECK(display.stImgRect.u32Width == 80 && display.stDispRect.s32X == 16);
  MB_IMAGE_INFO_S info = {128, 64, 128, 64, IMAGE_TYPE_NV12};
  auto frame = RK_MPI_MB_CreateImageBuffer(&info, RK_FALSE, 0);
  CHECK(frame && !RK_MPI_MB_SetTimestamp(frame, 567));
  CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_VP, output, frame));
  CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_VO, plane, frame));
  CHECK(!RK_MPI_MB_ReleaseBuffer(frame));
  for (int i = 0; i < 1000 && writes != 2; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  CHECK(writes == 2);
  CHECK(!RK_MPI_VP_DisableChn(0, output));
  CHECK(!RK_MPI_VO_DestroyChn(plane));
  CHECK(RK_MPI_VO_DestroyChn(-1) != 0);
  CHECK(RK_MPI_VP_DisableChn(0, VP_MAX_CHN_NUM) != 0);
}

int main() {
  CHECK(!RK_MPI_SYS_Init());
  Capture();
  Output();
}
