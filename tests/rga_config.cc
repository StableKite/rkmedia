#include "check.h"
#include "filter.h"
#include "flow.h"
#include "image.h"
#include "media_config.h"

#include <cerrno>
#include <cstring>

using namespace easymedia;

int main() {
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
