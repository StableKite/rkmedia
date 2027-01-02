#include "check.h"
#include "encoder.h"
#include "media_config.h"

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstring>
#include <thread>

using namespace easymedia;

#ifdef TEST_CONFIG_PARSER
static void ConcurrentRates() {
  std::map<std::string, std::string> shared = {
      {"input_data_type", "image:nv12"}, {"output_data_type", "video:h264"},
      {"width", "640"},                 {"height", "480"},
      {"virtual_width", "672"},         {"virtual_height", "496"},
      {"framerate", "30/1"},            {"framerate_in", "25/2"}};
  const auto original = shared;
  MediaConfig cfg = {};
  CHECK(ParseMediaConfigFromMap(shared, cfg));
  CHECK(shared == original);
  std::vector<std::thread> workers;
  std::atomic<int> ready{0};
  for (int id = 0; id < 6; ++id) {
    workers.emplace_back([&, id] {
      auto local = original;
      local["output_data_type"] = id % 2 ? "video:h265" : "video:h264";
      local["framerate"] = std::to_string(30000 + id) + "/1001";
      local["framerate_in"] = "60000/" + std::to_string(1001 + id);
      const auto expected = local;
      ++ready;
      while (ready.load() < 6)
        std::this_thread::yield();
      for (int i = 0; i < 160; ++i) {
        MediaConfig parsed = {};
        CHECK(ParseMediaConfigFromMap(local, parsed));
        const auto &v = parsed.vid_cfg;
        CHECK(v.frame_rate == 30000 + id && v.frame_rate_den == 1001);
        CHECK(v.frame_in_rate == 60000 && v.frame_in_rate_den == 1001 + id);
        CHECK(ParseMediaConfigFromMap(shared, parsed));
        CHECK(v.frame_rate == 30 && v.frame_rate_den == 1);
        CHECK(v.frame_in_rate == 25 && v.frame_in_rate_den == 2);
      }
      CHECK(local == expected);
    });
  }
  for (auto &worker : workers)
    worker.join();
  CHECK(shared == original);
  for (auto field : {"input_data_type", "width", "framerate_in"}) {
    auto missing = original;
    missing.erase(field);
    const auto before = missing;
    CHECK(!ParseMediaConfigFromMap(missing, cfg));
    CHECK(missing == before);
  }
}
#endif

static void Config() {
  ImageInfo info = {PIX_FMT_NV12, 3840, 2160, 3840, 2160};
  VideoEncoderCfg cfg = {};
  char type[] = "video:h264";
  cfg.type = type;
  cfg.profile = 100;
  cfg.enc_levle = 52;
  cfg.fps = 120;
  cfg.rc_mode = "vbr";
  auto config = get_video_encoder_config_string(info, cfg);
  CHECK(config.find("framerate=120/1\n") != std::string::npos);
  CHECK(config.find("framerate_in=120/1\n") != std::string::npos);
  CHECK(config.find("bitrate_max=74649600\n") != std::string::npos);
  CHECK(config.find("profile=100\n") != std::string::npos);
  CHECK(config.find("level=52\n") != std::string::npos);
#ifdef TEST_CONFIG_PARSER
  auto parse = [config](int fps) {
    std::map<std::string, std::string> params;
    MediaConfig mc = {};
    CHECK(parse_media_param_map(config.c_str(), params));
    VideoConfig crop = {};
    crop.image_cfg.image_info = {PIX_FMT_NV12, 640, 480, 640, 480};
    crop.image_cfg.rect_info = {4, 6, 320, 240};
    crop.image_cfg.codec_type = CODEC_TYPE_H264;
    crop.frame_rate = crop.frame_in_rate = 25;
    std::map<std::string, std::string> cropped;
    auto encoded =
        std::string("output_data_type=video:h264\n") + to_param_string(crop);
    CHECK(parse_media_param_map(encoded.c_str(), cropped));
    CHECK(ParseMediaConfigFromMap(cropped, mc));
    const auto &rect = mc.vid_cfg.image_cfg.rect_info;
    CHECK(rect.x == 4 && rect.y == 6 && rect.w == 320 && rect.h == 240);
    CHECK(mc.vid_cfg.frame_rate_den == 1 && mc.vid_cfg.frame_in_rate_den == 1);
    std::string rate = std::to_string(fps) + "/1001";
    params["framerate"] = rate;
    for (int i = 0; i < 100; ++i) {
      CHECK(ParseMediaConfigFromMap(params, mc));
      CHECK(mc.vid_cfg.frame_rate == fps && mc.vid_cfg.frame_rate_den == 1001);
      CHECK(mc.vid_cfg.frame_in_rate == 120);
    }
    for (auto bad : {"-1/1", "25/aa", "25/1/1", "25/", "/1", "3000000000/1"}) {
      params["framerate"] = bad;
      CHECK(!ParseMediaConfigFromMap(params, mc));
      CHECK(mc.vid_cfg.frame_rate == fps && mc.vid_cfg.frame_rate_den == 1001);
    }
    params["framerate"] = "25/1";
    params["bitrate_max"] = "42x";
    CHECK(!ParseMediaConfigFromMap(params, mc));
  };
  std::thread a(parse, 30000);
  std::thread b(parse, 60000);
  a.join();
  b.join();
#endif
  cfg.type = nullptr;
  CHECK(get_video_encoder_config_string(info, cfg).empty());
  cfg.type = type;
  cfg.max_bps = UINT_MAX;
  CHECK(get_video_encoder_config_string(info, cfg).empty());
  cfg.max_bps = 0;
  cfg.rc_mode = "bad";
  CHECK(get_video_encoder_config_string(info, cfg).empty());
  cfg.rc_mode = nullptr;
  info.width = -1;
  CHECK(get_video_encoder_config_string(info, cfg).empty());
}

class Sink final : public Flow {
public:
  int Control(unsigned long request, ...) override {
    va_list ap;
    va_start(ap, request);
    saved = *va_arg(ap, std::shared_ptr<ParameterBuffer> *);
    va_end(ap);
    ++calls;
    return -EIO;
  }
  int calls = 0;
  std::shared_ptr<ParameterBuffer> saved;
};

static void Controls() {
  auto sink = std::make_shared<Sink>();
  std::shared_ptr<Flow> flow = sink;
  CHECK(video_encoder_set_bps(flow, 2000, 1000, 3000) == -EIO);
  auto rates = static_cast<int *>(sink->saved->GetPtr());
  CHECK(rates && rates[0] == 1000 && rates[1] == 2000 && rates[2] == 3000);
  CHECK(video_encoder_set_rc_quality(flow, "highest") == -EIO);
  CHECK(!strcmp(static_cast<char *>(sink->saved->GetPtr()), "highest"));
  CHECK(video_encoder_set_rc_mode(flow, "vbr") == -EIO);
  CHECK(video_encoder_set_gop_size(flow, 25) == -EIO);
  CHECK(video_encoder_force_idr(flow) == -EIO);
  CHECK(video_encoder_set_fps(flow, 25, 1) == -EIO);
  CHECK(sink->saved->GetSize() == 4);
  CHECK(video_encoder_set_rotation(flow, 90) == -EIO);
  CHECK(video_encoder_set_avc_profile(flow, 100, 51) == -EIO);
  CHECK(video_encoder_enable_statistics(flow, 1) == -EIO);
  CHECK(jpeg_encoder_set_qfactor(flow, 95) == -EIO);
  CHECK(video_encoder_set_userdata(flow, nullptr, 0) == -EIO);
  CHECK(video_encoder_set_split(flow, 1, 1500) == -EIO);
  CHECK(video_encoder_set_roi_regions(flow, nullptr, 0) == -EIO);
  CHECK(video_encoder_set_roi_regions(flow, "(16,16,32,32,0,-5,0,1,1)") ==
        -EIO);
  CHECK(sink->saved->GetSize() == sizeof(EncROIRegion));
  CHECK(static_cast<EncROIRegion *>(sink->saved->GetPtr())->quality == -5);
  VideoResolutionCfg res{640, 480, 640, 480, 0, 0, 640, 480};
  CHECK(video_encoder_set_resolution(flow, &res) == -EIO);
  EncGopModeParam gop = {};
  CHECK(video_encoder_set_gop_mode(flow, &gop) == -EIO);
  VencSuperFrmCfg super = {};
  CHECK(video_encoder_set_super_frame(flow, &super) == -EIO);
  VideoEncoderQp qp = {};
  qp.qp_max = 51;
  qp.qp_init = -1;
  qp.qp_step = 4;
  CHECK(video_encoder_set_qp(flow, qp) == -EIO);
  uint32_t palette[256] = {};
  CHECK(video_encoder_set_osd_plt(flow, palette) == -EIO);
  CHECK(sink->saved->GetSize() == sizeof(palette));
  uint8_t bytes[] = {1, 2, 3, 4};
  OsdRegionData osd = {};
  osd.width = osd.height = 2;
  osd.enable = 1;
  osd.buffer = bytes;
  CHECK(video_encoder_set_osd_region(flow, &osd) == -EIO);
  auto data = static_cast<OsdRegionData *>(sink->saved->GetPtr());
  CHECK(data->buffer != bytes && !memcmp(data->buffer, bytes, 4));
  osd.buffer = nullptr;
  osd.region_type = REGION_TYPE_COVER_EX;
  CHECK(video_encoder_set_osd_region(flow, &osd, 0) == -EIO);
  CHECK(sink->saved->GetSize() == sizeof(OsdRegionData));
  osd.region_type = REGION_TYPE_OVERLAY;
  osd.enable = 0;
  CHECK(video_encoder_set_osd_region(flow, &osd) == -EIO);
  osd.enable = 1;
  osd.buffer = bytes;
  int before = sink->calls;
  CHECK(video_encoder_set_osd_plt(flow, nullptr) == -EINVAL);
  CHECK(video_encoder_set_osd_region(flow, &osd, -1) == -EINVAL);
  osd.region_type = REGION_TYPE_OVERLAY_EX;
  CHECK(video_encoder_set_osd_region(flow, &osd, 1) == -EINVAL);
  osd.region_type = REGION_TYPE_OVERLAY;
  CHECK(video_encoder_set_osd_region(flow, &osd, 4) == -EINVAL);
  osd.region_id = OSD_REGIONS_CNT;
  CHECK(video_encoder_set_osd_region(flow, &osd) == -EINVAL);
  osd.region_id = 0;
  osd.width = osd.height = 65536;
  CHECK(video_encoder_set_osd_region(flow, &osd, 4) == -EINVAL);
  osd.width = osd.height = 2;
  osd.buffer = nullptr;
  CHECK(video_encoder_set_osd_region(flow, &osd) == -EINVAL);
  CHECK(video_encoder_set_userdata(flow, bytes, -1) == -EINVAL);
  CHECK(video_encoder_set_roi_regions(flow, nullptr, 1) == -EINVAL);
  CHECK(video_encoder_set_super_frame(flow, nullptr) == -EINVAL);
  CHECK(video_encoder_set_bps(flow, UINT_MAX) == -EINVAL);
  CHECK(video_encoder_set_fps(flow, 25, 1, 30, 0) == -EINVAL);
  CHECK(sink->calls == before);
}

int main() {
#ifdef TEST_CONFIG_PARSER
  ConcurrentRates();
#endif
  Config();
  auto ranges = StringToRoiRegions("(0,0,8,8,0,-1,1,0,1)(1,2,3,4,0,1,1,0,0)");
  CHECK(ranges.size() == 2 && ranges[1].y == 2);
  CHECK(StringToRoiRegions("(0,0,8,8,0,-1,1,0,1)(1,2)").empty());
  CHECK(StringToRoiRegions("(-1,0,8,8,0,0,1,0,1)").empty());
  CHECK(StringToRoiRegions("(0,0,8,8,0,40000,1,0,1)").empty());
  Controls();
}
