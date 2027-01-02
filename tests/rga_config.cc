#include "check.h"
#include "filter.h"
#include "flow.h"
#include "image.h"
#include "media_config.h"
#include "rga_filter.h"
#include "rkmedia_api.h"

#include <cerrno>
#include <chrono>
#include <climits>
#include <cstring>
#include <future>

using namespace easymedia;

static void TestInvalidGeometry() {
  CHECK(get_rga_format(PIX_FMT_NONE) < 0);
  CHECK(get_rga_format(PIX_FMT_NV12) >= 0);
  std::vector<ImageBorder> lines;
  CHECK(rga_blit(nullptr, nullptr, lines, {}, nullptr) == -EINVAL);
  constexpr int pixels = 128 * 64;
  auto yuv = MediaBuffer::Alloc(pixels * 3 / 2);
  auto rgba = MediaBuffer::Alloc(pixels * 4);
  CHECK(yuv && yuv->GetPtr() && rgba && rgba->GetPtr());
  auto src = std::make_shared<ImageBuffer>(
      *yuv, ImageInfo{PIX_FMT_NV12, 128, 64, 128, 64});
  auto dst = std::make_shared<ImageBuffer>(
      *rgba, ImageInfo{PIX_FMT_ABGR8888, 128, 64, 128, 64});
  std::shared_ptr<MediaBuffer> output = dst;
  auto bytes = static_cast<unsigned char *>(dst->GetPtr());
  memset(bytes, 0x5a, pixels * 4);
  dst->SetUSTimeStamp(17);
  RgaFilter filter("rect=(0,0,128,64)->(0,0,128,64)\n");
  auto reject = [&] {
    CHECK(filter.Process(src, output) == -EINVAL);
    CHECK(rga_blit(src, dst, lines, {}, nullptr) == -EINVAL);
    CHECK(output == dst && output->GetUSTimeStamp() == 17);
    CHECK(output->GetValidSize() == pixels * 4);
    for (int i = 0; i < pixels * 4; ++i)
      CHECK(bytes[i] == 0x5a);
  };
  src->GetImageInfo().vir_width = 127;
  reject();
  src->GetImageInfo().vir_width = 128;
  dst->GetImageInfo().vir_width = 127;
  reject();
  dst->GetImageInfo().vir_width = 128;
  src->SetValidSize(pixels * 3 / 2 - 1);
  reject();
  src->SetValidSize(yuv->GetSize() + 1);
  reject();
}

static void TestDirectControls() {
  RgaFilter filter("rect=(0,0,128,64)->(0,0,64,96)\n");
  RgaConfig config = {};
  CHECK(!filter.GetConfig(config));
  CHECK(config.src_rect.w == 128 && config.dst_rect.h == 96);
  config.rotation = 90;
  config.src_rect = {8, 0, 120, 64};
  CHECK(!filter.SetConfig(config));
  config.rotation = 91;
  CHECK(filter.SetConfig(config) == -1);
  CHECK(!filter.GetConfig(config) && config.rotation == 90);
  CHECK(config.src_rect.x == 8);
  CHECK(!filter.Hide() && !filter.Show());
  CHECK(!filter.IoCtrl(S_RGA_HIDE) && !filter.IoCtrl(S_RGA_SHOW));
  CHECK(filter.IoCtrl(ULONG_MAX) == -1);
  CHECK(filter.IoCtrl(G_RGA_CFG, static_cast<void *>(nullptr)) == -1);
  ImageBorder line = {};
  line.id = 4;
  CHECK(filter.GetLine(line) == -ENOENT);
  line.enable = 1;
  line.w = line.h = 16;
  CHECK(!filter.SetLine(line));
  line.h = 0;
  CHECK(!filter.GetLine(line) && line.h == 16);

  ImageOsd osd = {};
  osd.id = 3;
  osd.pix_fmt = PIX_FMT_ARGB8888;
  osd.enable = 1;
  osd.w = osd.h = 16;
  uint8_t pixels[16 * 16 * 4];
  memset(pixels, 83, sizeof(pixels));
  osd.data = pixels;
  CHECK(filter.SetOsd(osd, sizeof(pixels) - 1) == -ENOSPC);
  CHECK(!filter.SetOsd(osd, sizeof(pixels)));
  memset(pixels, 0, sizeof(pixels));
  ImageOsd dest = {};
  dest.id = 3;
  size_t required = 0;
  CHECK(!filter.GetOsd(dest, 0, required));
  CHECK(required == sizeof(pixels) && !dest.data && dest.w == 16);
  dest.data = pixels;
  CHECK(filter.GetOsd(dest, sizeof(pixels) - 1, required) == -ENOSPC);
  CHECK(required == sizeof(pixels));
  for (auto byte : pixels)
    CHECK(!byte);
  CHECK(!filter.GetOsd(dest, sizeof(pixels), required));
  for (auto byte : pixels)
    CHECK(byte == 83);
  osd.enable = 0;
  osd.data = nullptr;
  CHECK(!filter.SetOsd(osd, 0));
  CHECK(filter.GetOsd(dest, sizeof(pixels), required) == -ENOENT && !required);

  ImageRegionLuma query = {};
  CHECK(filter.GetRegionLuma(query) == -EINVAL);
  query.region_num = 1;
  query.region[0] = {0, 0, 16, 16};
  query.ms = 3;
  CHECK(filter.GetRegionLuma(query) == -ETIMEDOUT);
  query.ms = -1;
  auto reader = std::async(std::launch::async, [&] {
    return filter.GetRegionLuma(query);
  });
  CHECK(reader.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
  CHECK(!filter.StopLuma());
  CHECK(reader.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  CHECK(reader.get() == -ECANCELED);
  CHECK(filter.GetRegionLuma(query) == -ECANCELED);
}

static void TestMixerControls() {
  CHECK(!RK_MPI_SYS_Init());
  constexpr int dev = VMIX_MAX_DEV_NUM - 1;
  VMIX_DEV_INFO_S cfg = {};
  cfg.enImgType = IMAGE_TYPE_NV12;
  cfg.u32ImgWidth = 256;
  cfg.u32ImgHeight = 128;
  cfg.u16ChnCnt = 2;
  cfg.u16Fps = 30;
  for (int i = 0; i < 2; ++i) {
    cfg.stChnInfo[i].stInRect = {0, 0, 128, 128};
    cfg.stChnInfo[i].stOutRect = {i * 128, 0, 128, 128};
  }
  CHECK(!RK_MPI_VMIX_CreateDev(dev, &cfg));
  CHECK(RK_MPI_VMIX_EnableChn(dev, 2) != 0);
  CHECK(!RK_MPI_VMIX_EnableChn(dev, 1));
  CHECK(RK_MPI_VMIX_EnableChn(dev, 1) != 0);
  CHECK(!RK_MPI_VMIX_DisableChn(dev, 0));
  CHECK(RK_MPI_VMIX_DestroyDev(dev) == -RK_ERR_VMIX_BUSY);
  CHECK(!RK_MPI_VMIX_HideChn(dev, 1));
  CHECK(!RK_MPI_VMIX_ShowChn(dev, 1));
  CHECK(RK_MPI_VMIX_ShowChn(dev, 0) != 0);
  VMIX_LINE_INFO_S lines = {};
  lines.u32LineCnt = VMIX_MAX_LINE_NUM + 1;
  CHECK(RK_MPI_VMIX_SetLineInfo(dev, 1, lines) != 0);
  lines.u32LineCnt = VMIX_MAX_LINE_NUM;
  lines.u8Enable[VMIX_MAX_LINE_NUM - 1] = 1;
  lines.stLines[VMIX_MAX_LINE_NUM - 1] = {128, 0, 128, 16};
  CHECK(!RK_MPI_VMIX_SetLineInfo(dev, 1, lines));
  OSD_REGION_INFO_S info = {REGION_ID_1, 0, 0, 32, 32, 0, 1};
  COVER_INFO_S color = {PIXEL_FORMAT_ARGB_8888, 0xffffffffu};
  CHECK(RK_MPI_VMIX_RGN_SetCover(dev, 1, &info, nullptr) != 0);
  CHECK(!RK_MPI_VMIX_RGN_SetCover(dev, 1, &info, &color));
  CHECK(RK_MPI_VMIX_RGN_SetBitMap(dev, 1, nullptr, nullptr) != 0);
  CHECK(RK_MPI_VMIX_RGN_SetBitMap(dev, 1, &info, nullptr) != 0);
  uint32_t pixels[32 * 32] = {};
  BITMAP_S bitmap = {PIXEL_FORMAT_ARGB_8888, 32, 32, pixels};
  CHECK(!RK_MPI_VMIX_RGN_SetBitMap(dev, 1, &info, &bitmap));
  info.u32Width = UINT_MAX;
  CHECK(RK_MPI_VMIX_RGN_SetBitMap(dev, 1, &info, &bitmap) != 0);
  info.u8Enable = 0;
  CHECK(!RK_MPI_VMIX_RGN_SetBitMap(dev, 1, &info, nullptr));
  CHECK(!RK_MPI_VMIX_RGN_SetCover(dev, 1, &info, nullptr));
  RECT_S rect = {0, 0, 128, 128};
  VIDEO_REGION_INFO_S region = {1, &rect};
  RK_U64 sum = 0;
  CHECK(RK_MPI_VMIX_GetChnRegionLuma(dev, 1, &region, &sum, 5) != 0);
  auto reader = std::async(std::launch::async, [&] {
    return RK_MPI_VMIX_GetRegionLuma(dev, &region, &sum, -1);
  });
  CHECK(reader.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
  CHECK(!RK_MPI_VMIX_DisableChn(dev, 1));
  CHECK(reader.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  CHECK(reader.get() != 0);
  CHECK(!RK_MPI_VMIX_EnableChn(dev, 1));
  CHECK(!RK_MPI_VMIX_DisableChn(dev, 1));
  CHECK(!RK_MPI_VMIX_DestroyDev(dev));
  CHECK(RK_MPI_VMIX_DestroyDev(dev) != 0);
  cfg.stChnInfo[1].stOutRect.s32X++;
  CHECK(RK_MPI_VMIX_CreateDev(dev, &cfg) != 0);
  RK_MPI_SYS_DumpChn(RK_ID_VMIX);
}

int main() {
  TestInvalidGeometry();
  TestDirectControls();
  TestMixerControls();
  const std::string args = "rect=(0,0,128,64)->(0,0,64,96)\n";
  for (auto bad : {"rotate=oops", "rotate=45", "flip=4", "flip=1.5",
                   "rotate=99999999999999999999999"})
    CHECK(!FilterReflector::Create<Filter>("rkrga", (args + bad).c_str()));
  const std::string outer = "name=rkrga\ninput_data_type=image:nv12\n"
                            "output_data_type=image:nv12\nwidth=64\nheight=96\n"
                            "virtual_width=64\nvirtual_height=96\n";
  for (auto bad : {"output_hold_input=bad", "output_hold_input=9",
                   "mem_type=hw_mem\nmem_cnt=oops"})
    CHECK(!FlowReflector::Create<Flow>(
        "filter", JoinFlowParam(outer + bad + "\n", 1, args).c_str()));
  auto flow = FlowReflector::Create<Flow>(
      "filter", JoinFlowParam(outer, 1, args).c_str());
  CHECK(flow);
  RgaConfig cfg = {{64, 0, 64, 64}, {0, 0, 64, 96}, 90};
  CHECK(!flow->Control(S_RGA_CFG, &cfg));
  cfg.dst_rect.w = 65;
  CHECK(flow->Control(S_RGA_CFG, &cfg) != 0);
  cfg = {};
  CHECK(!flow->Control(G_RGA_CFG, &cfg));
  CHECK(cfg.src_rect.x == 64 && cfg.dst_rect.w == 64 && cfg.rotation == 90);
  ImageBorder border = {};
  border.id = 7;
  CHECK(flow->Control(G_RGA_LINE_INFO, &border) == -ENOENT);
  border.color = 123;
  border.enable = 1;
  border.w = border.h = 16;
  CHECK(!flow->Control(S_RGA_LINE_INFO, &border));
  border.color = 0;
  CHECK(!flow->Control(G_RGA_LINE_INFO, &border) && border.color == 123);
  ImageOsd osd = {};
  osd.priv = 1;
  CHECK(flow->Control(S_RGA_OSD_INFO, &osd) == -EINVAL);
  osd.priv = 0;
  osd.enable = 1;
  osd.w = osd.h = 16;
  osd.pix_fmt = PIX_FMT_ARGB8888;
  CHECK(flow->Control(S_RGA_OSD_INFO, &osd) == -EINVAL);
  unsigned char data[16 * 16 * 4];
  memset(data, 97, sizeof(data));
  osd.data = data;
  CHECK(!flow->Control(S_RGA_OSD_INFO, &osd));
  memset(data, 0, sizeof(data));
  osd.h = 4;
  CHECK(flow->Control(G_RGA_OSD_INFO, &osd) == -EINVAL);
  osd.h = 16;
  CHECK(!flow->Control(G_RGA_OSD_INFO, &osd));
  for (auto byte : data)
    CHECK(byte == 97);
  osd.data = nullptr;
  osd.enable = 0;
  CHECK(!flow->Control(S_RGA_OSD_INFO, &osd));
  CHECK(flow->Control(G_RGA_OSD_INFO, &osd) == -ENOENT);
  ImageRegionLuma query = {};
  query.region_num = 1;
  query.ms = 3;
  CHECK(flow->Control(G_RGA_REGION_LUMA, &query) == -ETIMEDOUT);
  CHECK(!flow->Control(S_RGA_STOP_LUMA));
  CHECK(flow->Control(G_RGA_REGION_LUMA, &query) == -ECANCELED);
}
