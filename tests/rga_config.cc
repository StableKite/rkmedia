#include "check.h"
#include "filter.h"
#include "flow.h"
#include "image.h"
#include "media_config.h"
#include "rkmedia_api.h"

#include <cerrno>
#include <chrono>
#include <climits>
#include <cstring>
#include <future>

using namespace easymedia;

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
