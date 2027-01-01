// Test MPP lifecycle and packet handoff without a physical codec.
#include "buffer.h"
#include "check.h"
#include "decoder.h"
#include "encoder.h"
#include "key_string.h"
#include "media_type.h"
#include "../src/rkmpp/mpp_inc.h"
#include <rk_mpi.h>

#include <cerrno>
#include <cstring>

using namespace easymedia;

namespace {
enum class Fail { None, Create, Split, Init, Timeout, Group };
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

MPP_RET RefStatus(MppEncRefCfg ref, int step) {
  CHECK(ref == &context && step == ++ref_step);
  return step == fail_ref ? MPP_NOK : MPP_OK;
}

MPP_RET Control(MppCtx ctx, MpiCmd cmd, MppParam arg) {
  CHECK(ctx == &context && live);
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
} // namespace

// With an MPP-enabled libavcodec, GNU ld also sees references from a
// shared object while resolving --wrap. Only expose the test wrappers.
#pragma GCC visibility push(default)
extern "C" {
MPP_RET __wrap_mpp_enc_ref_cfg_set_cfg_cnt(MppEncRefCfg ref, RK_S32 lt,
                                            RK_S32 st) {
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
  CHECK(n == expected_st && frames[0].temporal_id == 0);
  return RefStatus(ref, 3);
}
MPP_RET __wrap_mpp_enc_ref_cfg_check(MppEncRefCfg ref) {
  return RefStatus(ref, 4);
}

MPP_RET __wrap_mpp_create(MppCtx *ctx, MppApi **mpi) {
  CHECK(!live);
  if (fail == Fail::Create)
    return MPP_NOK;
  api.control = Control;
  api.reset = Reset;
  api.decode_put_packet = Put;
  *ctx = &context;
  *mpi = &api;
  ++created;
  live = true;
  return MPP_OK;
}

MPP_RET __wrap_mpp_init(MppCtx ctx, MppCtxType type, MppCodingType coding) {
  CHECK(ctx == &context && live && coding == MPP_VIDEO_CodingAVC);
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
