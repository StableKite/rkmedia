// Test MPP lifecycle and packet handoff without a physical codec.
#include "buffer.h"
#include "check.h"
#include "decoder.h"
#include "encoder.h"
#include "key_string.h"
#include "media_type.h"
#include "../src/rkmpp/mpp_inc.h"
#include "../src/rkmpp/mpp_encoder.h"
#include "../src/rkmpp/vepu580_roi.h"
#include <rk_mpi.h>
#include <vector>

#include <cerrno>
#include <cstring>

using namespace easymedia;

namespace {
enum class Fail { None, Create, Split, Init, Timeout, Group, Put, Get, Empty, Size,
                  NoMotion, WrongMotion };
Fail fail;
MppApi api{};
int created, initialized, destroyed, resets, groups, packets;
int context, group;
bool live;
RK_S64 pts;
size_t bytes;
bool eos;
MPP_RET put_status;
int ref_step, fail_ref, expected_st;
int released, submitted;
bool configuring, reject_reference;
const char *reject_field;
int applied, bad_fields, min_i, max_i;
unsigned char payload[] = {99, 99, 1, 2, 3, 4};

class TestEncoder final : public MPPEncoder {
public:
  TestEncoder() { SetMppCodeingType(MPP_VIDEO_CodingAVC); }
  // Keep the frame, packet and ownership code real. No DMA device is
  // required for the substituted encoder's input.
  int PrepareMppFrame(const std::shared_ptr<MediaBuffer> &,
                      std::shared_ptr<MediaBuffer> &, MppFrame &) override {
    return 0;
  }
};

#ifdef RKMEDIA_MPP_HAS_MOTION_INFO
bool check_motion;
MppBuffer submitted_motion;
size_t motion_size;
#endif

MPP_RET PutFrame(MppCtx ctx, MppFrame frame) {
  CHECK(ctx == &context && live && frame);
  ++submitted;
#ifdef RKMEDIA_MPP_HAS_MOTION_INFO
  if (check_motion) {
    CHECK(!mpp_meta_get_buffer(mpp_frame_get_meta(frame), KEY_MOTION_INFO,
                               &submitted_motion));
    auto data = static_cast<uint8_t *>(mpp_buffer_get_ptr(submitted_motion));
    CHECK(data && (motion_size == 64 || motion_size == 128));
    for (size_t i = 0; i < motion_size; ++i)
      CHECK(data[i] == 0);
    data[0] = 17;
  }
#endif
  return fail == Fail::Put ? MPP_NOK : MPP_OK;
}

MPP_RET GetPacket(MppCtx ctx, MppPacket *pkt) {
  CHECK(ctx == &context && live && pkt && !*pkt);
  if (fail == Fail::Empty)
    return MPP_OK;
  CHECK(!mpp_packet_init(pkt, payload, sizeof(payload)));
  mpp_packet_set_pos(*pkt, payload + 2);
#ifdef RKMEDIA_MPP_HAS_MOTION_INFO
  if (check_motion && fail != Fail::NoMotion) {
    auto buf = fail == Fail::WrongMotion ? &group : submitted_motion;
    CHECK(!mpp_meta_set_buffer(mpp_packet_get_meta(*pkt), KEY_MOTION_INFO, buf));
  }
#endif
  mpp_packet_set_pts(*pkt, 4398046511175LL);
  if (fail == Fail::Size)
    mpp_packet_set_size(*pkt, 4);
  return fail == Fail::Get ? MPP_NOK : MPP_OK;
}

MPP_RET RefStatus(MppEncRefCfg ref, int step) {
  CHECK(ref == &context && step == ++ref_step);
  return step == fail_ref ? MPP_NOK : MPP_OK;
}

MPP_RET Control(MppCtx ctx, MpiCmd cmd, MppParam arg) {
  CHECK(ctx == &context && live);
  if (configuring) {
    if (cmd == MPP_ENC_SET_CFG)
      ++applied;
    if (cmd == MPP_ENC_SET_REF_CFG && reject_reference)
      return MPP_NOK;
    return MPP_OK;
  }
  if (cmd == MPP_DEC_SET_PARSER_SPLIT_MODE) {
    CHECK(*static_cast<RK_U32 *>(arg) == 1);
    return fail == Fail::Split ? MPP_NOK : MPP_OK;
  }
  if (cmd == MPP_SET_OUTPUT_TIMEOUT) {
    CHECK(*static_cast<RK_U32 *>(arg) == 100);
    return fail == Fail::Timeout ? MPP_NOK : MPP_OK;
  }
  CHECK(cmd == MPP_DEC_SET_EXT_BUF_GROUP && arg == &group);
  return fail == Fail::Group ? MPP_NOK : MPP_OK;
}

MPP_RET Reset(MppCtx ctx) {
  CHECK(ctx == &context && live);
  ++resets;
  return MPP_OK;
}

MPP_RET Put(MppCtx ctx, MppPacket pkt) {
  CHECK(ctx == &context && live && pkt);
  ++packets;
  pts = mpp_packet_get_pts(pkt);
  bytes = mpp_packet_get_length(pkt);
  eos = mpp_packet_get_eos(pkt);
  return put_status;
}

void Balanced() {
  CHECK(!live && created == destroyed && groups == 0);
  CHECK(resets == initialized);
}

void RoiMaps() {
  MppEncROIRegion region[2] = {};
  region[0].x = 64;
  region[0].w = region[0].h = 64;
  region[0].quality = 14;
  region[0].abs_qp_en = 1;
  region[0].qp_area_idx = 3;
  MppEncROICfg cfg = {};
  cfg.number = 1;
  cfg.regions = region;
  vepu580::RoiLayout avc(128, 64, false), hevc(128, 64, true);
  CHECK(avc.BaseSize() == 256 && avc.QpSize() == 64);
  CHECK(hevc.BaseSize() == 128 && hevc.QpSize() == 512);
  uint8_t flags[257], qp[513];
  memset(flags, 0x55, sizeof(flags));
  memset(qp, 0x55, sizeof(qp));
  avc.Write(cfg, flags, qp);
  CHECK(flags[256] == 0x55 && qp[64] == 0x55);
  for (int i = 0; i < 32; ++i) {
    CHECK(flags[i * 8 + 7] == (i % 8 < 4 ? 0 : 64));
    CHECK(qp[i * 2] == (i % 8 < 4 ? 0 : 48));
    CHECK(qp[i * 2 + 1] == (i % 8 < 4 ? 0 : 0x8e));
  }
  hevc.Write(cfg, flags, qp);
  CHECK(!flags[63] && flags[127] == 0x3f && qp[512] == 0x55);
  for (int i = 0; i < 85; ++i) {
    CHECK(!qp[i * 2] && !qp[i * 2 + 1]);
    CHECK(qp[192 + i * 2] == 48 && qp[193 + i * 2] == 0x8e);
  }
  // An overlapping 1px rectangle at the lower right overrides one MB.
  cfg.number = 2;
  region[1].x = 127;
  region[1].y = 63;
  region[1].w = region[1].h = 1;
  region[1].intra = 1;
  region[1].quality = -7;
  avc.Write(cfg, flags, qp);
  CHECK(flags[255] == 96 && qp[63] == 0x79 && qp[61] == 0x8e);
  hevc.Write(cfg, flags, qp);
  auto bit = [&](int pos) { return flags[64 + pos / 8] & (1 << (pos % 8)); };
  CHECK(bit(340 + 84) && bit(340 + 83) && !bit(340 + 82));
  CHECK(bit(170 + 2 * 79) && !bit(170 + 2 * 78));
  CHECK(qp[193 + 2 * 79] == 0x79 && !qp[193 + 2 * 84]);
  // One partially occupied CTU in each direction.
  vepu580::RoiLayout edge(65, 65, true);
  std::vector<uint8_t> b(edge.BaseSize() + 1, 0xaa), q(edge.QpSize() + 1, 0xaa);
  cfg.regions = region + 1;
  cfg.number = 1;
  region[1].x = region[1].y = 64;
  edge.Write(cfg, b.data(), q.data());
  CHECK(b.back() == 0xaa && q.back() == 0xaa && q[192 * 3 + 1] == 0x79);
}

#if defined(MPP_SUPPORT_HW_OSD) || defined(RKMEDIA_MPP_HAS_MOTION_INFO)
// Substitute storage only for OSD and the motion test. Other buffers are real.
std::vector<uint8_t> test_buffers[2];
bool fail_alloc, fail_mapping;
std::vector<uint8_t> *TestBuffer(MppBuffer b) {
  for (auto &slot : test_buffers)
    if (b == &slot)
      return &slot;
  return nullptr;
}
#endif

#ifdef RKMEDIA_MPP_HAS_MOTION_INFO
void MotionOutput() {
  check_motion = true;
  auto enc = std::make_shared<TestEncoder>();
  CHECK(enc->Init());
  const ImageInfo info = {PIX_FMT_NV12, 128, 64, 128, 64};
  MediaConfig cfg = {};
  cfg.type = Type::Video;
  cfg.vid_cfg.image_cfg.image_info = info;
  enc->SetConfig(cfg);
  auto src = std::make_shared<ImageBuffer>(MediaBuffer::Alloc2(12288), info);
  auto out = MediaBuffer::Alloc(16);
  auto mv = MediaBuffer::Alloc(256);
  auto tiny = MediaBuffer::Alloc(63);
  const int count = submitted;
  CHECK(enc->Process(src, out, src) == -EINVAL);
  CHECK(enc->Process(src, out, out) == -EINVAL);
  CHECK(enc->Process(src, out, tiny) == -ENOSPC);
  mv->SetValidSize(257);
  CHECK(enc->Process(src, out, mv) == -EINVAL);
  mv->SetValidSize(0);
  fail_mapping = true;
  CHECK(enc->Process(src, out, mv) == -EIO);
  fail_mapping = false;
  CHECK(submitted == count);
  auto data = static_cast<uint8_t *>(mv->GetPtr());
  memset(data, 0x7d, 256);
  for (auto mode : {Fail::Put, Fail::Get, Fail::NoMotion, Fail::WrongMotion}) {
    fail = mode;
    CHECK(enc->Process(src, out, mv) != 0 && !mv->IsValid());
    CHECK(data[0] == 0x7d && data[255] == 0x7d);
  }
  fail = Fail::None;
  CHECK(!enc->Process(src, out, mv));
  CHECK(mv->GetValidSize() == motion_size && motion_size <= 128);
  CHECK(mv->GetUSTimeStamp() == out->GetUSTimeStamp());
  CHECK(data[0] == 17 && data[1] == 0 && data[motion_size - 1] == 0);
  CHECK(data[motion_size] == 0x7d);
  mv = std::make_shared<MediaBuffer>();
  CHECK(!enc->Process(src, out, mv));
  CHECK(mv->GetSize() == motion_size && mv->GetValidSize() == motion_size);
  enc.reset();
  out.reset();
  CHECK(static_cast<uint8_t *>(mv->GetPtr())[0] == 17);
  mv.reset();
  CHECK(test_buffers[0].empty() && test_buffers[1].empty());
  check_motion = false;
  Balanced();
}
#endif

void Regions() {
  TestEncoder enc;
  CHECK(enc.Init());
  MediaConfig cfg = {};
  cfg.type = Type::Video;
  cfg.vid_cfg.image_cfg.image_info = {PIX_FMT_NV12, 320, 240, 320, 240};
  enc.SetConfig(cfg);
  EncROIRegion region = {319, 239, 1, 1, 0, -5, 0, 0, 0};
  CHECK(enc.RoiUpdateRegions(nullptr, 1) == -EINVAL);
  CHECK(enc.RoiUpdateRegions(&region, -1) == -EINVAL);
  CHECK(enc.RoiUpdateRegions(&region, 9) == -EINVAL);
  CHECK(!enc.RoiUpdateRegions(&region, 1));
  CHECK(region.x == 319 && region.y == 239 && region.w == 1 && region.h == 1);
  region.w = 65535;
  CHECK(enc.RoiUpdateRegions(&region, 1) == -EINVAL);
  region.w = 1;
  region.abs_qp_en = 1;
  CHECK(enc.RoiUpdateRegions(&region, 1) == -EINVAL);
  region.quality = 51;
  CHECK(!enc.RoiUpdateRegions(&region, 1));
  CHECK(!enc.RoiUpdateRegions(nullptr, 0));

#ifdef MPP_SUPPORT_HW_OSD
  uint8_t data[512], dst[512];
  memset(data, 0x4d, sizeof(data));
  OsdRegionData osd = {};
  osd.buffer = data;
  osd.width = osd.height = 16;
  osd.pos_x = 3;
  osd.enable = 1;
  osd.region_id = OSD_REGIONS_CNT;
  CHECK(enc.OsdRegionSet(&osd) == -EINVAL);
  CHECK(enc.OsdRegionGet(&osd) == -EINVAL);
  osd.region_id = OSD_REGIONS_CNT - 1;
  osd.width = 15;
  CHECK(enc.OsdRegionSet(&osd) == -EINVAL);
  osd.width = 16;
  CHECK(!enc.OsdRegionSet(&osd));
  OsdRegionData query = {};
  query.region_id = osd.region_id;
  CHECK(!enc.OsdRegionGet(&query) && query.enable && !query.buffer);
  CHECK(query.width == 16 && query.height == 16 && query.pos_x == 16);
  query.buffer = dst;
  query.width = 15;
  memset(dst, 0xfa, sizeof(dst));
  CHECK(enc.OsdRegionGet(&query) == -ENOSPC && dst[0] == 0xfa);
  osd.width = 32;
  data[0] = 0;
  fail_alloc = true;
  CHECK(enc.OsdRegionSet(&osd) == -ENOMEM);
  fail_alloc = false;
  fail_mapping = true;
  CHECK(enc.OsdRegionSet(&osd) == -EIO);
  fail_mapping = false;
  query.width = 32;
  CHECK(!enc.OsdRegionGet(&query) && query.width == 16);
  CHECK(dst[0] == 0x4d && dst[255] == 0x4d && dst[256] == 0xfa);
  CHECK(!enc.OsdRegionSet(&osd));
  query.width = 32;
  CHECK(!enc.OsdRegionGet(&query) && !memcmp(data, dst, sizeof(data)));
  osd.enable = 0;
  CHECK(!enc.OsdRegionSet(&osd));
  CHECK(!enc.OsdRegionGet(&query) && !query.enable && !query.buffer);
#endif
#ifdef RGA_OSD_ENABLE
  OsdRegionData cover = {};
  cover.enable = 1;
  cover.region_type = REGION_TYPE_COVER_EX;
  cover.width = 32;
  cover.height = 16;
  auto &video = cfg.vid_cfg;
  video.rotation = 90;
  video.image_cfg.rect_info = {16, 16, 288, 208};
  cover.pos_x = 176;
  CHECK(!enc.RgaOsdRegionSet(&cover, video));
  cover.pos_x = UINT32_MAX;
  CHECK(enc.RgaOsdRegionSet(&cover, video) == -EINVAL);
  cover.pos_x = 177;
  CHECK(enc.RgaOsdRegionSet(&cover, video) == -EINVAL);
  const ImageInfo info = {PIX_FMT_NV12, 16, 16, 16, 16};
  ImageBuffer small(MediaBuffer::Alloc2(384), info);
  CHECK(enc.RgaOsdRegionProcess(&small) == -EINVAL);
  cover.enable = 0;
  CHECK(!enc.RgaOsdRegionSet(&cover, video));
#endif
}

void Encode() {
  auto enc = std::make_shared<TestEncoder>();
  CHECK(enc->Init());
  const ImageInfo info = {PIX_FMT_NV12, 16, 16, 16, 16};
  MediaConfig cfg = {};
  cfg.img_cfg.image_info = info;
  enc->SetConfig(cfg);
  auto src = std::make_shared<ImageBuffer>(MediaBuffer::Alloc2(384), info);
  auto dst = MediaBuffer::Alloc(6);
  CHECK(src && dst && src->IsValid());
  memset(dst->GetPtr(), 0x5a, 6);
  dst->SetValidSize(6);
  src->SetValidSize(383);
  CHECK(enc->Process(src, dst, nullptr) == -EINVAL);
  src->SetValidSize(384);
  dst->SetValidSize(7);
  CHECK(enc->Process(src, dst, nullptr) == -EINVAL);
  CHECK(!submitted);
  dst->SetValidSize(6);
  const int initial = released;
  for (auto mode : {Fail::Put, Fail::Get, Fail::Empty, Fail::Size}) {
    fail = mode;
    CHECK(enc->Process(src, dst, nullptr) != 0);
    CHECK(!memcmp(dst->GetPtr(), "ZZZZZZ", 6));
  }
  CHECK(released == initial + 2);
  fail = Fail::None;
  auto small = MediaBuffer::Alloc(3);
  CHECK(small);
  small->SetValidSize(3);
  memset(small->GetPtr(), 0x5a, 3);
  CHECK(enc->Process(src, small, nullptr) == -ENOSPC);
  CHECK(!memcmp(small->GetPtr(), "ZZZ", 3));
  CHECK(!enc->Process(src, dst, nullptr));
  CHECK(dst->GetValidSize() == 4 && dst->GetUSTimeStamp() == 4398046511175LL);
  CHECK(!memcmp(dst->GetPtr(), payload + 2, 4));
  CHECK(!memcmp(static_cast<char *>(dst->GetPtr()) + 4, "ZZ", 2));
  CHECK(released == initial + 4);
  dst = std::make_shared<MediaBuffer>();
  CHECK(!enc->Process(src, dst, nullptr));
  CHECK(dst->GetSize() == 4 && dst->GetPtr() == payload + 2);
  enc.reset();
  CHECK(live && released == initial + 4);
  dst.reset();
  CHECK(released == initial + 5);
  Balanced();
}

static std::shared_ptr<ParameterBuffer> Copy(const void *src, size_t len) {
  auto param = std::make_shared<ParameterBuffer>(0);
  void *p = malloc(len);
  CHECK(p);
  memcpy(p, src, len);
  param->SetPtr(p, len);
  return param;
}

void Configure(bool jpeg) {
  configuring = true;
  auto enc = REFLECTOR(Encoder)::Create<VideoEncoder>(
      "rkmpp", jpeg ? KEY_OUTPUTDATATYPE "=" IMAGE_JPEG "\n"
                    : KEY_OUTPUTDATATYPE "=" VIDEO_H264 "\n");
  CHECK(enc);
  MediaConfig cfg = {};
  cfg.type = jpeg ? Type::Image : Type::Video;
  const ImageInfo info = {PIX_FMT_NV12, 320, 240, 320, 240};
  if (jpeg) {
    cfg.img_cfg.image_info = info;
  } else {
    cfg.vid_cfg.image_cfg.image_info = info;
    cfg.vid_cfg.bit_rate = 512000;
    cfg.vid_cfg.frame_rate = 24;
    cfg.vid_cfg.frame_in_rate = 30;
    cfg.vid_cfg.ref_frm_cfg = 1;
    reject_reference = true;
    CHECK(!enc->InitConfig(cfg));
    reject_reference = false;
    cfg.vid_cfg.ref_frm_cfg = 0;
  }
  CHECK(enc->InitConfig(cfg));
  CHECK(!enc->InitConfig(cfg));
  // Process applies queued changes before checking frame dimensions.
  // The smaller frame ensures these tests never submit to hardware.
  const ImageInfo small = {PIX_FMT_NV12, 16, 16, 16, 16};
  auto src = std::make_shared<ImageBuffer>(MediaBuffer::Alloc2(384), small);
  auto dst = std::make_shared<MediaBuffer>();
  const int initial = applied;
  auto reject = [&](uint32_t change, const void *value, size_t size,
                    const char *field) {
    const int errors = bad_fields;
    reject_field = field;
    enc->RequestChange(change, Copy(value, size));
    CHECK(enc->Process(src, dst) == -1);
    CHECK(bad_fields == errors + 1 && applied == initial);
    reject_field = nullptr;
  };
  OsdRegionData osd = {};
  osd.enable = 1;
  osd.width = osd.height = 16;
  osd.buffer = payload;
  enc->RequestChange(VideoEncoder::kOSDDataChange, Copy(&osd, sizeof(osd)));
  CHECK(enc->Process(src, dst) == -1 && applied == initial);
  enc->RequestChange(VideoEncoder::kOSDPltChange, Copy(&osd, sizeof(osd)));
  CHECK(enc->Process(src, dst) == -1 && applied == initial);
  enc->RequestChange(VideoEncoder::kOSDDataChange | VideoEncoder::kForceIdrFrame,
                     Copy(&osd, 1));
  CHECK(enc->Process(src, dst) == -1 && applied == initial);
  enc->RequestChange(VideoEncoder::kROICfgChange, Copy(&osd, sizeof(EncROIRegion) + 1));
  CHECK(enc->Process(src, dst) == -1 && applied == initial);
  VideoResolutionCfg resolution = {640, 480, 640, 480, 0, 0, 640, 480};
  reject(VideoEncoder::kResolutionChange, &resolution, sizeof(resolution),
         "prep:ver_stride");
  CHECK(enc->GetConfig().img_cfg.image_info.width == 320);
  if (!jpeg) {
    int rotation = 90;
    reject(VideoEncoder::kRotationChange, &rotation, sizeof(rotation),
           "prep:rotation");
    const VencSuperFrmCfg super = {};
    reject(VideoEncoder::kSuperFrmChange, &super, sizeof(super),
           "rc:super_p_thd");
    const auto &active = enc->GetConfig().vid_cfg;
    CHECK(!active.rotation && active.frame_rate == 24);
    enc->RequestChange(VideoEncoder::kRotationChange,
                       std::make_shared<ParameterBuffer>());
    CHECK(enc->Process(src, dst) == -1 && applied == initial);
    enc->RequestChange(VideoEncoder::kRcModeChange, Copy(KEY_AVBR, 4));
    CHECK(enc->Process(src, dst) == -EINVAL);
    CHECK(applied == initial + 1 && min_i == 28 && max_i == 48);
    CHECK(active.qp_min_i == 28 && active.qp_max_i == 48);
    const uint8_t rates[] = {50, 2, 45, 2};
    enc->RequestChange(VideoEncoder::kFrameRateChange, Copy(rates, sizeof(rates)));
    CHECK(enc->Process(src, dst) == -EINVAL);
    CHECK(active.frame_rate == 45 && active.frame_rate_den == 2);
    CHECK(active.frame_in_rate == 50 && active.frame_in_rate_den == 2);
  }
  enc.reset();
  configuring = false;
  Balanced();
}
} // namespace

// With an MPP-enabled libavcodec, GNU ld also sees references from a
// shared object while resolving --wrap. Only expose the test wrappers.
#pragma GCC visibility push(default)
extern "C" {
#if defined(MPP_SUPPORT_HW_OSD) || defined(RKMEDIA_MPP_HAS_MOTION_INFO)
MPP_RET __real_mpp_buffer_get_with_tag(MppBufferGroup, MppBuffer *, size_t,
                                        const char *, const char *);
MPP_RET __real_mpp_buffer_put_with_caller(MppBuffer, const char *);
int __real_mpp_buffer_get_fd_with_caller(MppBuffer, const char *);
void *__real_mpp_buffer_get_ptr_with_caller(MppBuffer, const char *);
size_t __real_mpp_buffer_get_size_with_caller(MppBuffer, const char *);

MPP_RET __wrap_mpp_buffer_get_with_tag(MppBufferGroup g, MppBuffer *buf,
                                        size_t size, const char *tag,
                                        const char *caller) {
#ifdef RKMEDIA_MPP_HAS_MOTION_INFO
  if (check_motion && !g) {
    motion_size = size;
    size += 4096; // MPP may round capacities up to a page boundary.
  } else
#endif
  if (g != &group)
    return __real_mpp_buffer_get_with_tag(g, buf, size, tag, caller);
  if (fail_alloc)
    return MPP_NOK;
  for (auto &slot : test_buffers) {
    if (slot.empty()) {
      slot.assign(size, 0x7d);
      *buf = &slot;
      return MPP_OK;
    }
  }
  return MPP_NOK;
}
MPP_RET __wrap_mpp_buffer_put_with_caller(MppBuffer b, const char *caller) {
  if (auto slot = TestBuffer(b)) {
    CHECK(!slot->empty());
    slot->clear();
    return MPP_OK;
  }
  return __real_mpp_buffer_put_with_caller(b, caller);
}
int __wrap_mpp_buffer_get_fd_with_caller(MppBuffer b, const char *caller) {
  return TestBuffer(b) ? -1 : __real_mpp_buffer_get_fd_with_caller(b, caller);
}
void *__wrap_mpp_buffer_get_ptr_with_caller(MppBuffer b, const char *caller) {
  if (auto slot = TestBuffer(b))
    return fail_mapping ? nullptr : slot->data();
  return __real_mpp_buffer_get_ptr_with_caller(b, caller);
}
size_t __wrap_mpp_buffer_get_size_with_caller(MppBuffer b, const char *caller) {
  if (auto slot = TestBuffer(b))
    return slot->size();
  return __real_mpp_buffer_get_size_with_caller(b, caller);
}
#endif
MPP_RET __wrap_mpp_enc_cfg_set_s32(MppEncCfg cfg, const char *name, RK_S32 value) {
  CHECK(configuring && cfg);
  if (!strcmp(name, "rc:qp_min_i"))
    min_i = value;
  if (!strcmp(name, "rc:qp_max_i"))
    max_i = value;
  if (reject_field && !strcmp(name, reject_field)) {
    ++bad_fields;
    return MPP_NOK;
  }
  return MPP_OK;
}
MPP_RET __wrap_mpp_enc_cfg_set_u32(MppEncCfg cfg, const char *name, RK_U32 value) {
  return __wrap_mpp_enc_cfg_set_s32(cfg, name, value);
}
MPP_RET __real_mpp_packet_deinit(MppPacket *);
MPP_RET __wrap_mpp_packet_deinit(MppPacket *pkt) {
  CHECK(pkt && *pkt);
  ++released;
  return __real_mpp_packet_deinit(pkt);
}
MPP_RET __wrap_mpp_enc_ref_cfg_set_cfg_cnt(MppEncRefCfg ref, RK_S32 lt,
                                            RK_S32 st) {
  if (configuring)
    return MPP_OK;
  CHECK(lt == 1 && st == expected_st);
  return RefStatus(ref, 1);
}
MPP_RET __wrap_mpp_enc_ref_cfg_add_lt_cfg(MppEncRefCfg ref, RK_S32 n,
                                           MppEncRefLtFrmCfg *frames) {
  CHECK(n == 1 && frames[0].lt_gap == 8);
  return RefStatus(ref, 2);
}
MPP_RET __wrap_mpp_enc_ref_cfg_add_st_cfg(MppEncRefCfg ref, RK_S32 n,
                                           MppEncRefStFrmCfg *frames) {
  if (configuring)
    return MPP_OK;
  CHECK(n == expected_st && frames[0].temporal_id == 0);
  return RefStatus(ref, 3);
}
MPP_RET __wrap_mpp_enc_ref_cfg_check(MppEncRefCfg ref) {
  if (configuring)
    return MPP_OK;
  return RefStatus(ref, 4);
}

MPP_RET __wrap_mpp_create(MppCtx *ctx, MppApi **mpi) {
  CHECK(!live);
  if (fail == Fail::Create)
    return MPP_NOK;
  api.control = Control;
  api.reset = Reset;
  api.decode_put_packet = Put;
  api.encode_put_frame = PutFrame;
  api.encode_get_packet = GetPacket;
  *ctx = &context;
  *mpi = &api;
  ++created;
  live = true;
  return MPP_OK;
}

MPP_RET __wrap_mpp_init(MppCtx ctx, MppCtxType type, MppCodingType coding) {
  CHECK(ctx == &context && live && (coding == MPP_VIDEO_CodingAVC ||
                                   coding == MPP_VIDEO_CodingMJPEG));
  CHECK(type == MPP_CTX_ENC || type == MPP_CTX_DEC);
  if (fail == Fail::Init)
    return MPP_NOK;
  ++initialized;
  return MPP_OK;
}

MPP_RET __wrap_mpp_destroy(MppCtx ctx) {
  CHECK(ctx == &context && live);
  ++destroyed;
  live = false;
  return MPP_OK;
}

MPP_RET __wrap_mpp_buffer_group_get(MppBufferGroup *out, MppBufferType,
                                    MppBufferMode, const char *, const char *) {
  CHECK(groups == 0);
  ++groups;
  *out = &group;
  return MPP_OK;
}
MPP_RET __wrap_mpp_buffer_group_limit_config(MppBufferGroup g, size_t, RK_S32 n) {
  CHECK(g == &group && groups == 1 && n > 0);
  return MPP_OK;
}
MPP_RET __wrap_mpp_buffer_group_put(MppBufferGroup g) {
  CHECK(g == &group && groups == 1);
  --groups;
  return MPP_OK;
}
}
#pragma GCC visibility pop

int main() {
  RoiMaps();
  Regions();
  Balanced();
#ifdef MPP_SUPPORT_HW_OSD
  CHECK(test_buffers[0].empty() && test_buffers[1].empty());
#endif
  Encode();
#ifdef RKMEDIA_MPP_HAS_MOTION_INFO
  MotionOutput();
#endif
  Configure(false);
  Configure(true);
  expected_st = 9;
  for (fail_ref = 0; fail_ref <= 4; ++fail_ref) {
    ref_step = 0;
    CHECK(mpi_enc_gen_ref_cfg(&context, GOP_MODE_TSVC4) ==
          (fail_ref ? MPP_NOK : MPP_OK));
    CHECK(ref_step == (fail_ref ? fail_ref : 4));
  }
  fail_ref = 0;
  for (int gap : {1, 2, 4}) {
    ref_step = 0;
    expected_st = gap > 1 ? 3 : 2;
    CHECK(mpi_enc_gen_ref_cfg(&context, GOP_MODE_SMARTP, 8, gap) == MPP_OK);
    CHECK(ref_step == 4);
  }
  CHECK(mpi_enc_gen_ref_cfg(&context, -1) != MPP_OK);
  CHECK(ConvertToMppPixFmt(PIX_FMT_RGB332) == MPP_FMT_BUTT);
  CHECK(ConvertToMppPixFmt(PIX_FMT_NONE) == MPP_FMT_BUTT);
  CHECK(ConvertToMppPixFmt(PIX_FMT_YUV420P) == MPP_FMT_YUV420P);
  for (int i = 0; i < PIX_FMT_FBC0; ++i) {
    const auto fmt = static_cast<PixelFormat>(i);
    if (fmt != PIX_FMT_RGB332)
      CHECK(ConvertToPixFmt(ConvertToMppPixFmt(fmt)) == fmt);
  }
  CHECK(ConvertToMppPixFmt(PIX_FMT_FBC0) ==
        (MPP_FMT_YUV420SP | MPP_FRAME_FBC_AFBC_V1));
  CHECK(ConvertToMppPixFmt(PIX_FMT_FBC2) ==
        (MPP_FMT_YUV422SP | MPP_FRAME_FBC_AFBC_V1));
  MppFrame frame = nullptr;
  CHECK(!mpp_frame_init(&frame));
  for (auto fmt : {PIX_FMT_NV12, PIX_FMT_FBC0, PIX_FMT_FBC2}) {
    rkmedia_mpp_set_format(frame, ConvertToMppPixFmt(fmt));
    CHECK(ConvertToPixFmt(rkmedia_mpp_get_format(frame)) == fmt);
  }
  CHECK(!mpp_frame_deinit(&frame));
  MppBuffer invalid_buffer = nullptr;
  auto short_input = MediaBuffer::Alloc(4);
  CHECK(short_input);
  short_input->SetValidSize(5);
  CHECK(init_mpp_buffer_with_content(invalid_buffer, short_input) != MPP_OK);
  CHECK(!invalid_buffer);
  const char *enc_params = KEY_OUTPUTDATATYPE "=" VIDEO_H264 "\n";
  const std::string input = KEY_INPUTDATATYPE "=" VIDEO_H264 "\n";
  const auto params = input + KEY_OUTPUT_TIMEOUT "=100\n";
  for (auto mode : {Fail::Create, Fail::Init, Fail::None}) {
    fail = mode;
    auto enc = REFLECTOR(Encoder)::Create<VideoEncoder>("rkmpp", enc_params);
    CHECK(bool(enc) == (mode == Fail::None));
    enc.reset();
    Balanced();
  }
  for (auto mode : {Fail::Create, Fail::Split, Fail::Init, Fail::Timeout,
                    Fail::Group, Fail::None}) {
    fail = mode;
    auto dec = REFLECTOR(Decoder)::Create<VideoDecoder>("rkmpp", params.c_str());
    CHECK(bool(dec) == (mode == Fail::None));
    if (dec) {
      auto buf = MediaBuffer::Alloc(8);
      CHECK(buf && buf->GetPtr());
      memset(buf->GetPtr(), 0, 8);
      buf->SetValidSize(3);
      buf->SetUSTimeStamp(1234567);
      put_status = MPP_ERR_BUFFER_FULL;
      CHECK(dec->SendInput(buf) == -EAGAIN);
      put_status = MPP_OK;
      CHECK(!dec->SendInput(buf));
      CHECK(packets == 2 && bytes == 3 && pts == 1234567 && !eos);
      buf->SetValidSize(9);
      CHECK(dec->SendInput(buf) == -EINVAL && packets == 2);
      buf->SetValidSize(0);
      buf->SetEOF(true);
      CHECK(!dec->SendInput(buf));
      CHECK(packets == 3 && !bytes && eos);
    }
    dec.reset();
    Balanced();
  }
  int before = created;
  for (auto invalid : {KEY_MPP_GROUP_MAX_FRAMES "=2", KEY_MPP_SPLIT_MODE "=2",
                       KEY_MPP_SPLIT_MODE "=abc", KEY_OUTPUT_TIMEOUT "=2ms",
                       KEY_OUTPUT_TIMEOUT "=999999999999999999999",
                       KEY_OUTPUTDATATYPE "=image:unknown"}) {
    auto args = input + invalid + "\n";
    CHECK(!REFLECTOR(Decoder)::Create<VideoDecoder>("rkmpp", args.c_str()));
    CHECK(created == before);
  }
  CHECK(created > 0 && initialized > 0);
  Balanced();
}
