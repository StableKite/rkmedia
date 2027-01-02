#include "../src/c_api/osd/color_table.h"
#include "buffer.h"
#include "check.h"
#include "encoder.h"
#include "rkmedia_api.h"

#include <atomic>
#include <chrono>
#include <climits>
#include <cstring>
#include <future>
#ifdef _WIN32
#include <io.h>
#else
#include <poll.h>
#endif
#include <thread>

static int WaitForPacket(int fd, int timeout_ms) {
#ifdef _WIN32
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms);
  HANDLE pipe = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
  do {
    DWORD available = 0;
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr))
      return -1;
    if (available)
      return 1;
    std::this_thread::yield();
  } while (std::chrono::steady_clock::now() < deadline);
  return 0;
#else
  pollfd ready{fd, POLLIN, 0};
  return poll(&ready, 1, timeout_ms);
#endif
}

namespace easymedia {

// Keep the real channel table, queues, VideoEncoderFlow and controls. Only
// the MPP endpoint is replaced in a build without the vendor encoder.
class ChannelProbe final : public VideoEncoder {
public:
  explicit ChannelProbe(const char *) {}
  static const char *GetCodecName() { return "rkmpp"; }
  bool Init() override { return true; }
  bool InitConfig(const MediaConfig &cfg) override {
    SetConfig(cfg);
    return !reject;
  }
  int SendInput(const std::shared_ptr<MediaBuffer> &) override {
    return -ENOSYS;
  }
  std::shared_ptr<MediaBuffer> FetchOutput() override { return nullptr; }
  int Process(const std::shared_ptr<MediaBuffer> &in,
              std::shared_ptr<MediaBuffer> &out,
              std::shared_ptr<MediaBuffer>) override {
    while (HasChangeReq()) {
      auto item = PeekChange();
      CHECK(item.second);
      if (item.first == kOSDDataChange) {
        auto *region = static_cast<OsdRegionData *>(item.second->GetPtr());
        CHECK(region);
        const auto *pixels = region->buffer;
        if (!region->enable) {
          CHECK(!pixels && region->region_id == 4);
        } else if (region->region_id == 0) {
          CHECK(pixels && pixels[0] == 255 && !pixels[1] && !pixels[255]);
        } else if (region->region_id == 1) {
          CHECK(pixels && pixels[0] == 37 && pixels[255] == 38);
        } else if (region->region_id == 2) {
          CHECK(pixels && pixels[0] == 255 && pixels[255] == 255);
        } else if (region->region_id == 3) {
          CHECK(!pixels && region->region_type == REGION_TYPE_COVER_EX);
          CHECK(region->cover_color == 0xffffffffu);
        } else {
          CHECK(region->region_id == 5 && pixels && pixels[15] == 113);
          CHECK(region->region_type == REGION_TYPE_OVERLAY_EX);
        }
        seen_regions |= 1u << region->region_id;
      }
      if (item.first == kROICfgChange && item.second->GetSize()) {
        CHECK(item.second->GetSize() == sizeof(EncROIRegion));
        auto *r = static_cast<EncROIRegion *>(item.second->GetPtr());
        CHECK(r->qp_area_idx == 7 && r->quality == -4 && r->y == 256);
      }
      if (item.first == kUserDataChange) {
        CHECK(item.second->GetSize() == 4);
        auto *bytes = static_cast<unsigned char *>(item.second->GetPtr());
        CHECK(bytes && bytes[1] == 9 && bytes[3] == 7);
      }
      applied |= item.first;
    }
    out = MediaBuffer::Alloc(1);
    CHECK(out && out->GetPtr());
    out->SetValidSize(1);
    out->SetUSTimeStamp(in->GetUSTimeStamp());
    out->SetUserFlag(MediaBuffer::kIntra);
    return 0;
  }
  static bool reject;
  static std::atomic<uint32_t> seen_regions;
  static std::atomic<uint32_t> applied;
};

bool ChannelProbe::reject = false;
std::atomic<uint32_t> ChannelProbe::seen_regions{0};
std::atomic<uint32_t> ChannelProbe::applied{0};
DEFINE_VIDEO_ENCODER_FACTORY(ChannelProbe)
const char *FACTORY(ChannelProbe)::ExpectedInputDataType() {
  return IMAGE_NV12;
}
const char *FACTORY(ChannelProbe)::OutPutDataType() {
  return TYPENEAR(VIDEO_H264) TYPENEAR(VIDEO_H265) TYPENEAR(VIDEO_MJPEG)
      IMAGE_JPEG;
}

} // namespace easymedia

using namespace easymedia;
static const int id = VENC_MAX_CHN_NUM - 1;

static VENC_CHN_ATTR_S Config() {
  VENC_CHN_ATTR_S config = {};
  auto &v = config.stVencAttr;
  v.enType = RK_CODEC_TYPE_H264;
  v.imageType = IMAGE_TYPE_NV12;
  v.u32PicWidth = v.u32VirWidth = 320;
  v.u32PicHeight = v.u32VirHeight = 240;
  v.u32Profile = 100;
  config.stRcAttr.enRcMode = VENC_RC_MODE_H264CBR;
  config.stRcAttr.stH264Cbr = {25, 25, 1, 25, 1, 300000};
  return config;
}

static void Send() {
  MEDIA_BUFFER frame = RK_MPI_MB_CreateBuffer(16, RK_FALSE, 0);
  CHECK(frame && !RK_MPI_MB_SetTimestamp(frame, 987654));
  CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_VENC, id, frame));
  CHECK(!RK_MPI_MB_ReleaseBuffer(frame));
}

static void Geometry() {
  VENC_CHN_ATTR_S current = {};
  CHECK(!RK_MPI_VENC_SetRotation(id, VENC_ROTATION_90));
  CHECK(!RK_MPI_VENC_GetVencChnAttr(id, &current));
  CHECK(current.stVencAttr.enRotation == VENC_ROTATION_90);
  CHECK(RK_MPI_VENC_SetRotation(id, VENC_ROTATION_BUTT) != 0);
  VENC_ROI_ATTR_S roi = {};
  roi.u32Index = 7;
  roi.bEnable = RK_TRUE;
  roi.stRect = {16, 256, 64, 32};
  roi.s32Qp = -4;
  CHECK(!RK_MPI_VENC_SetRoiAttr(id, &roi, 1));
  VENC_ROI_ATTR_S duplicate[] = {roi, roi};
  CHECK(RK_MPI_VENC_SetRoiAttr(id, duplicate, 2) != 0);
  VENC_ROI_ATTR_S stored = {};
  CHECK(!RK_MPI_VENC_GetRoiAttr(id, &stored, 7));
  CHECK(stored.bEnable && stored.u32Index == 7 && stored.s32Qp == -4);
  CHECK(RK_MPI_VENC_GetRoiAttr(id, &stored, 8) != 0);
  CHECK(RK_MPI_VENC_SetRoiAttr(id, nullptr, 1) != 0);
  for (int i = 0; i < 7; ++i) {
    auto bad = roi;
    if (i == 0)
      bad.stRect.s32X = -1;
    if (i == 1)
      bad.stRect.u32Height = UINT_MAX;
    if (i == 2)
      bad.stRect.u32Width = 0;
    if (i == 3)
      bad.bAbsQp = RK_TRUE;
    if (i == 4)
      bad.s32Qp = 52;
    if (i == 5)
      bad.u32Index = 8;
    if (i == 6)
      bad.stRect.s32X = 180;
    CHECK(RK_MPI_VENC_SetRoiAttr(id, &bad, 1) != 0);
  }
  CHECK(!RK_MPI_VENC_GetRoiAttr(id, &stored, 7) && stored.bEnable);
  CHECK(!RK_MPI_VENC_SetRoiAttr(id, nullptr, 0));
  CHECK(!RK_MPI_VENC_GetRoiAttr(id, &stored, 7) && !stored.bEnable);
  CHECK(!RK_MPI_VENC_SetRoiAttr(id, &roi, 1));
  CHECK(!RK_MPI_VENC_SetRotation(id, VENC_ROTATION_0));

  VENC_CHN_PARAM_S param = {};
  param.stCropCfg = {RK_TRUE, {16, 0, 256, 224}};
  CHECK(!RK_MPI_VENC_SetChnParam(id, &param));
  param.stCropCfg.stRect.s32X = -1;
  CHECK(RK_MPI_VENC_SetChnParam(id, &param) != 0);
  CHECK(!RK_MPI_VENC_GetChnParam(id, &param));
  CHECK(param.stCropCfg.stRect.s32X == 16);
  CHECK(RK_MPI_VENC_SetResolution(id, {320, 240, 304, 240}) != 0);
  CHECK(!RK_MPI_VENC_SetResolution(id, {640, 480, 640, 480}));
  CHECK(!RK_MPI_VENC_GetChnParam(id, &param) && !param.stCropCfg.bEnable);
  CHECK(!RK_MPI_VENC_GetVencChnAttr(id, &current));
  CHECK(current.stVencAttr.u32PicWidth == 640);
}

static void Controls() {
  VENC_SUPERFRAME_CFG_S super = {SUPERFRM_REENCODE, 20000, 8000,
                                 VENC_RC_PRIORITY_FRAMEBITS_FIRST};
  CHECK(!RK_MPI_VENC_SetSuperFrameStrategy(id, &super));
  VENC_SUPERFRAME_CFG_S copy = {};
  CHECK(!RK_MPI_VENC_GetSuperFrameStrategy(id, &copy));
  CHECK(copy.enSuperFrmMode == super.enSuperFrmMode &&
        copy.enRcPriority == super.enRcPriority &&
        copy.u32SuperIFrmBitsThr == 20000 && copy.u32SuperPFrmBitsThr == 8000);
  super.enSuperFrmMode = SUPERFRM_BUTT;
  CHECK(RK_MPI_VENC_SetSuperFrameStrategy(id, &super) != 0);
  CHECK(RK_MPI_VENC_GetSuperFrameStrategy(id, nullptr) != 0);
  CHECK(!RK_MPI_VENC_SetAvcProfile(id, 77, 31));
  CHECK(RK_MPI_VENC_SetAvcProfile(id, 13, 31) != 0);
  CHECK(!RK_MPI_VENC_SetRcMode(id, VENC_RC_MODE_H264VBR));
  CHECK(RK_MPI_VENC_SetRcMode(id, VENC_RC_MODE_H265VBR) != 0);
  CHECK(!RK_MPI_VENC_SetRcQuality(id, VENC_RC_QUALITY_HIGH));
  CHECK(RK_MPI_VENC_SetRcQuality(id, VENC_RC_QUALITY_BUTT) != 0);
  CHECK(!RK_MPI_VENC_SetBitrate(id, 300000, 90000, 500000));
  CHECK(RK_MPI_VENC_SetBitrate(id, UINT_MAX, 0, 0) != 0);
  CHECK(!RK_MPI_VENC_SetFps(id, 24, 1, 25, 1));
  CHECK(RK_MPI_VENC_SetFps(id, 24, 0, 25, 1) != 0);
  CHECK(!RK_MPI_VENC_SetGop(id, 48));
  CHECK(RK_MPI_VENC_SetGop(id, UINT_MAX) != 0);
  VENC_GOP_ATTR_S gop = {VENC_GOPMODE_NORMALP, 48, 2, 0, 0};
  CHECK(!RK_MPI_VENC_SetGopMode(id, &gop));
  CHECK(RK_MPI_VENC_SetGopMode(id, nullptr) != 0);
  VENC_RC_PARAM_S rate = {};
  rate.stParamH264 = {4, 48, 12, 48, 12};
  rate.s32FirstFrameStartQp = 24;
  CHECK(!RK_MPI_VENC_SetRcParam(id, &rate));
  CHECK(RK_MPI_VENC_SetRcParam(id, nullptr) != 0);
  rate = {};
  CHECK(!RK_MPI_VENC_GetRcParam(id, &rate) && rate.stParamH264.u32MaxQp == 48);
  CHECK(RK_MPI_VENC_GetRcParam(id, nullptr) != 0);
  RK_U8 data[] = {9, 8, 7};
  CHECK(!RK_MPI_VENC_InsertUserData(id, data, sizeof(data)));
  data[0] = 0;
  CHECK(RK_MPI_VENC_InsertUserData(id, nullptr, 1) != 0);
  CHECK(!RK_MPI_VENC_RequestIDR(id, RK_TRUE));
  VENC_CHN_ATTR_S changed = {};
  CHECK(!RK_MPI_VENC_GetVencChnAttr(id, &changed));
  CHECK(changed.stVencAttr.u32Profile == 77 &&
        changed.stRcAttr.stH264Vbr.u32MaxBitRate == 500000 &&
        changed.stRcAttr.stH264Vbr.fr32DstFrameRateNum == 24 &&
        changed.stRcAttr.stH264Vbr.u32Gop == 48);
}

static void Regions() {
  OSD_REGION_INFO_S region = {REGION_ID_0, 0, 0, 16, 16, 0, 1};
  unsigned char unaligned[5] = {};
  memset(unaligned + 1, 255, 4);
  BITMAP_S bitmap = {PIXEL_FORMAT_ARGB_8888, 1, 1, unaligned + 1};
  CHECK(RK_MPI_VENC_RGN_SetBitMap(id, &region, &bitmap) != 0);
  CHECK(!RK_MPI_VENC_RGN_Init(id, nullptr));
  bitmap.enPixelFormat = PIXEL_FORMAT_BUTT;
  CHECK(RK_MPI_VENC_RGN_SetBitMap(id, &region, &bitmap) != 0);
  bitmap.enPixelFormat = PIXEL_FORMAT_ARGB_8888;
  CHECK(!RK_MPI_VENC_RGN_SetBitMap(id, &region, &bitmap));
  unaligned[4] = 0;
  region.enRegionId = REGION_ID_1;
  RK_U8 indices[256] = {37};
  indices[255] = 38;
  OSD_COLOR_PALETTE_BUF_S palette = {16, 16, indices};
  CHECK(!RK_MPI_VENC_RGN_SetPaletteId(id, &region, &palette));
  indices[0] = 0;
  palette.u32Height = 1;
  CHECK(RK_MPI_VENC_RGN_SetPaletteId(id, &region, &palette) != 0);
  region.enRegionId = REGION_ID_2;
  COVER_INFO_S cover = {PIXEL_FORMAT_ARGB_8888, 0xffffffffu};
  CHECK(!RK_MPI_VENC_RGN_SetCover(id, &region, &cover));
  region.enRegionId = REGION_ID_3;
  region.u32Width = 2;
  CHECK(RK_MPI_VENC_RGN_SetCover(id, &region, &cover) != 0);
  CHECK(!RK_MPI_VENC_RGN_SetCoverEx(id, &region, &cover));
  region.u32PosX = UINT_MAX - 1;
  CHECK(RK_MPI_VENC_RGN_SetCoverEx(id, &region, &cover) != 0);
  region.enRegionId = REGION_ID_4;
  region.u8Enable = 0;
  CHECK(!RK_MPI_VENC_RGN_SetBitMap(id, &region, nullptr));
  const RK_U32 colors[] = {0, 128, 255};
  CHECK(find_argb_color_tbl_by_dichotomy(colors, 3, 0xffffffffu) == 2);
  CHECK(find_argb_color_tbl_by_dichotomy(colors, 3, 64) == 0);
  CHECK(find_argb_color_tbl_by_dichotomy(colors, 1, 123) == 0);
  CHECK(find_argb_color_tbl_by_dichotomy(colors, 3, 120) == 1);
}

static void JpegRegions() {
  OSD_REGION_INFO_S region = {REGION_ID_5, 0, 0, 2, 2, 0, 1};
  RK_U8 pixels[16] = {};
  pixels[15] = 113;
  BITMAP_S bitmap = {PIXEL_FORMAT_ARGB_8888, 2, 2, pixels};
  CHECK(!RK_MPI_VENC_RGN_Init(id, nullptr));
  CHECK(!RK_MPI_VENC_RGN_SetBitMap(id, &region, &bitmap));
  pixels[15] = 0;
  bitmap.u32Height = 1;
  CHECK(RK_MPI_VENC_RGN_SetBitMap(id, &region, &bitmap) != 0);
  Send();
  auto packet = RK_MPI_SYS_GetMediaBuffer(RK_ID_VENC, id, 1000);
  CHECK(packet && !RK_MPI_MB_ReleaseBuffer(packet));
  CHECK(ChannelProbe::seen_regions == 63);
}

static void ConcurrentControls() {
  auto a = Config();
  auto b = a;
  b.stRcAttr.enRcMode = VENC_RC_MODE_H264AVBR;
  b.stRcAttr.stH264Avbr = {48, 25, 1, 21, 1, 500000};
  b.stVencAttr.enRotation = VENC_ROTATION_180;
  CHECK(!RK_MPI_VENC_SetVencChnAttr(id, &a));
  auto invalid = b;
  invalid.stRcAttr.stH264Avbr.fr32DstFrameRateNum = 256 + 21;
  CHECK(RK_MPI_VENC_SetVencChnAttr(id, &invalid) != 0);
  VENC_CHN_ATTR_S attr = {};
  CHECK(!RK_MPI_VENC_GetVencChnAttr(id, &attr));
  CHECK(attr.stVencAttr.enRotation == VENC_ROTATION_0);
  CHECK(attr.stRcAttr.enRcMode == VENC_RC_MODE_H264CBR);
  auto reader = std::async(std::launch::async, [] {
    for (int i = 0; i < 1000; ++i) {
      VENC_CHN_ATTR_S current = {};
      CHECK(!RK_MPI_VENC_GetVencChnAttr(id, &current));
      const auto &rc = current.stRcAttr;
      if (rc.enRcMode == VENC_RC_MODE_H264AVBR) {
        CHECK(current.stVencAttr.enRotation == VENC_ROTATION_180);
        CHECK(rc.stH264Avbr.u32MaxBitRate == 500000);
        CHECK(rc.stH264Avbr.fr32DstFrameRateNum == 21);
        CHECK(rc.stH264Avbr.u32Gop == 48);
      } else {
        CHECK(rc.enRcMode == VENC_RC_MODE_H264CBR);
        CHECK(current.stVencAttr.enRotation == VENC_ROTATION_0);
        CHECK(rc.stH264Cbr.u32BitRate == 300000);
        CHECK(rc.stH264Cbr.fr32DstFrameRateNum == 25);
        CHECK(rc.stH264Cbr.u32Gop == 25);
      }
    }
  });
  for (int i = 0; i < 100; ++i) {
    CHECK(!RK_MPI_VENC_SetVencChnAttr(id, &b));
    CHECK(!RK_MPI_VENC_SetVencChnAttr(id, &a));
  }
  reader.get();
}

static std::promise<void> entered;
static std::promise<void> resume;
static void Callback(MEDIA_BUFFER packet) {
  CHECK(!RK_MPI_MB_ReleaseBuffer(packet));
  CHECK(RK_MPI_VENC_DestroyChn(id) == -RK_ERR_VENC_BUSY);
  entered.set_value();
  resume.get_future().wait();
  VENC_CHN_STATUS_S status = {};
  CHECK(RK_MPI_VENC_QueryStatus(id, &status) != 0);
}

static void ConcurrentClose() {
  MPP_CHN_S ch = {RK_ID_VENC, 0, id};
  CHECK(!RK_MPI_SYS_RegisterOutCb(&ch, Callback));
  Send();
  CHECK(entered.get_future().wait_for(std::chrono::seconds(3)) ==
        std::future_status::ready);
  auto close = std::async(std::launch::async,
                          [] { CHECK(!RK_MPI_VENC_DestroyChn(id)); });
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (RK_MPI_VENC_GetFd(id) >= 0) {
    CHECK(std::chrono::steady_clock::now() < deadline);
    std::this_thread::yield();
  }
  auto config = Config();
  CHECK(RK_MPI_VENC_CreateChn(id, &config) != 0);
  CHECK(RK_MPI_SYS_RegisterOutCb(&ch, Callback) != 0);
  resume.set_value();
  close.get();
  CHECK(!RK_MPI_VENC_CreateChn(id, &config));
  Send();
  auto packet = RK_MPI_SYS_GetMediaBuffer(RK_ID_VENC, id, 1000);
  CHECK(packet && !RK_MPI_MB_ReleaseBuffer(packet));
  CHECK(!RK_MPI_VENC_DestroyChn(id));
}

int main() {
  CHECK(!RK_MPI_SYS_Init());
  auto config = Config();
  for (int bad : {-1, VENC_MAX_CHN_NUM}) {
    CHECK(RK_MPI_VENC_CreateChn(bad, &config) != 0);
    CHECK(RK_MPI_VENC_GetFd(bad) < 0);
    CHECK(RK_MPI_VENC_DestroyChn(bad) != 0);
    CHECK(RK_MPI_VENC_RequestIDR(bad, RK_TRUE) != 0);
  }
  CHECK(RK_MPI_VENC_CreateChn(id, nullptr) != 0);
  auto invalid = config;
  invalid.stVencAttr.u32VirWidth = UINT_MAX;
  CHECK(RK_MPI_VENC_CreateChn(id, &invalid) != 0);
  CHECK(RK_MPI_VENC_SetVencChnAttr(id, &config) != 0);
  CHECK(RK_MPI_VENC_SetVencChnAttr(id, nullptr) != 0);
  CHECK(!RK_MPI_VENC_CreateChn(id, &config));
  CHECK(RK_MPI_VENC_CreateChn(id, &config) != 0);
  Geometry();
  Controls();
  Regions();
  VENC_RECV_PIC_PARAM_S limit = {1};
  CHECK(!RK_MPI_VENC_StartRecvFrame(id, &limit));
  CHECK(RK_MPI_VENC_StartRecvFrame(id, nullptr) != 0);
  Send();
  const int ready = RK_MPI_VENC_GetFd(id);
  CHECK(ready >= 0 && WaitForPacket(ready, 3000) == 1);
  CHECK(ChannelProbe::applied & VideoEncoder::kSuperFrmChange);
  CHECK(ChannelProbe::applied & VideoEncoder::kUserDataChange);
  CHECK(ChannelProbe::applied & VideoEncoder::kROICfgChange);
  CHECK(ChannelProbe::seen_regions == 31);
  VENC_CHN_STATUS_S status = {};
  CHECK(!RK_MPI_VENC_QueryStatus(id, &status));
  CHECK(status.u32LeftPackets == 1 && status.u32TotalPackets >= 1);
  auto packet = RK_MPI_SYS_GetMediaBuffer(RK_ID_VENC, id, 1000);
  CHECK(packet && RK_MPI_MB_GetTimestamp(packet) == 987654);
  CHECK(!RK_MPI_MB_ReleaseBuffer(packet));
  CHECK(WaitForPacket(ready, 0) == 0);
  CHECK(!RK_MPI_VENC_DestroyChn(id));
  CHECK(RK_MPI_VENC_QueryStatus(id, &status) != 0);
  CHECK(!RK_MPI_VENC_CreateChn(id, &config));
  VENC_ROI_ATTR_S roi = {};
  CHECK(!RK_MPI_VENC_GetRoiAttr(id, &roi, 7) && !roi.bEnable);
  ConcurrentControls();
  ConcurrentClose();
  config.stVencAttr.enType = RK_CODEC_TYPE_H265;
  config.stRcAttr.enRcMode = VENC_RC_MODE_H265AVBR;
  config.stRcAttr.stH265Avbr = {25, 25, 1, 25, 1, 500000};
  CHECK(!RK_MPI_VENC_CreateChn(id, &config));
  CHECK(!RK_MPI_VENC_SetGop(id, 50));
  CHECK(!RK_MPI_VENC_SetFps(id, 20, 1, 0, 0));
  CHECK(!RK_MPI_VENC_GetVencChnAttr(id, &config));
  CHECK(config.stRcAttr.stH265Avbr.u32Gop == 50);
  CHECK(config.stRcAttr.stH265Avbr.u32SrcFrameRateNum == 25);
  CHECK(config.stRcAttr.stH265Avbr.fr32DstFrameRateNum == 20);
  CHECK(!RK_MPI_VENC_DestroyChn(id));
  config.stVencAttr.enType = RK_CODEC_TYPE_JPEG;
  ChannelProbe::reject = true;
  CHECK(RK_MPI_VENC_CreateChn(id, &config) != 0);
  ChannelProbe::reject = false;
  CHECK(!RK_MPI_VENC_CreateJpegLightChn(id, &config));
  CHECK(RK_MPI_VENC_CreateJpegLightChn(id, &config) != 0);
  VENC_JPEG_PARAM_S jpeg = {};
  CHECK(RK_MPI_VENC_SetJpegParam(id, &jpeg) != 0);
  jpeg.u32Qfactor = 90;
  CHECK(!RK_MPI_VENC_SetJpegParam(id, &jpeg));
  JpegRegions();
  CHECK(!RK_MPI_VENC_DestroyChn(id));
  config.stVencAttr.enType = RK_CODEC_TYPE_MJPEG;
  config.stRcAttr.enRcMode = VENC_RC_MODE_MJPEGCBR;
  config.stRcAttr.stMjpegCbr = {25, 1, 25, 1, 500000};
  CHECK(!RK_MPI_VENC_CreateChn(id, &config));
  CHECK(!RK_MPI_VENC_SetRcMode(id, VENC_RC_MODE_MJPEGVBR));
  CHECK(!RK_MPI_VENC_SetBitrate(id, 600000, 0, 0));
  CHECK(!RK_MPI_VENC_GetVencChnAttr(id, &config));
  CHECK(config.stRcAttr.stMjpegVbr.u32BitRate == 600000);
  CHECK(!RK_MPI_VENC_DestroyChn(id));
}
