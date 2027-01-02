#include "check.h"
#include "rkmedia_api.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <thread>
#include <vector>

namespace {
constexpr int last = MUXER_MAX_CHN_NUM - 1;
const MPP_CHN_S source = {RK_ID_AENC, 0, AENC_MAX_CHN_NUM - 1};
const MPP_CHN_S other = {RK_ID_AENC, 0, 0};
const MUXER_CHN_S audio = {RK_ID_MUXER, MUXER_CHN_TYPE_AUDIO, last};
const MUXER_CHN_S second = {RK_ID_MUXER, MUXER_CHN_TYPE_AUDIO, 0};

std::promise<void> encoded, decoded, release_decoder;

void Encoded(MEDIA_BUFFER packet) {
  CHECK(RK_MPI_MB_GetModeID(packet) == RK_ID_AENC);
  CHECK(RK_MPI_MB_GetSize(packet) == 160);
  CHECK(RK_MPI_AENC_GetFd(source.s32ChnId) >= 0);
  CHECK(RK_MPI_AENC_DestroyChn(source.s32ChnId) == -RK_ERR_AENC_BUSY);
  CHECK(!RK_MPI_MB_ReleaseBuffer(packet));
  encoded.set_value();
}

void Decoded(MEDIA_BUFFER pcm) {
  CHECK(RK_MPI_MB_GetModeID(pcm) == RK_ID_ADEC);
  CHECK(RK_MPI_MB_GetSize(pcm) == 320);
  CHECK(RK_MPI_MB_GetTimestamp(pcm) == 4398046511175LL);
  decoded.set_value();
  release_decoder.get_future().wait();
  CHECK(RK_MPI_ADEC_DestroyChn(0) == -RK_ERR_ADEC_BUSY);
  CHECK(RK_MPI_SYS_SendMediaBuffer(RK_ID_ADEC, 0, pcm) == -RK_ERR_SYS_BUSY);
  CHECK(!RK_MPI_MB_ReleaseBuffer(pcm));
}

void SubmitAudio(MOD_ID_E module, int id, int bytes) {
  auto frame = RK_MPI_MB_CreateAudioBuffer(bytes, RK_FALSE);
  CHECK(frame && RK_MPI_MB_GetPtr(frame));
  memset(RK_MPI_MB_GetPtr(frame), 0, bytes);
  CHECK(!RK_MPI_MB_SetSize(frame, bytes));
  CHECK(!RK_MPI_MB_SetTimestamp(frame, 4398046511175LL));
  CHECK(!RK_MPI_SYS_SendMediaBuffer(module, id, frame));
  CHECK(!RK_MPI_MB_ReleaseBuffer(frame));
}

void TestOutputCallbacks(const AENC_CHN_ATTR_S &attr) {
  using namespace std::chrono;
  const MPP_CHN_S sink = {RK_ID_ADEC, 0, 0};
  ADEC_CHN_ATTR_S dec = {};
  dec.enCodecType = RK_CODEC_TYPE_G711A;
  dec.stAdecG711A = {1, 8000};
  CHECK(!RK_MPI_AENC_CreateChn(source.s32ChnId, &attr));
  CHECK(!RK_MPI_ADEC_CreateChn(0, &dec));
  CHECK(!RK_MPI_SYS_RegisterOutCb(&source, Encoded));
  CHECK(!RK_MPI_SYS_Bind(&source, &sink));
  CHECK(!RK_MPI_SYS_RegisterOutCb(&sink, Decoded));
  SubmitAudio(RK_ID_AENC, source.s32ChnId, 320);
  CHECK(encoded.get_future().wait_for(seconds(2)) == std::future_status::ready);
  CHECK(decoded.get_future().wait_for(seconds(2)) == std::future_status::ready);
  CHECK(!RK_MPI_SYS_UnBind(&source, &sink));
  CHECK(!RK_MPI_AENC_DestroyChn(source.s32ChnId));

  // The decoder worker is in Decoded. Fill its ten pending slots and
  // make sure shutdown can still wake the next blocking submitter.
  for (int i = 0; i < 10; ++i)
    SubmitAudio(RK_ID_ADEC, 0, 160);
  std::promise<void> sending;
  auto send = std::async(std::launch::async, [&] {
    sending.set_value();
    SubmitAudio(RK_ID_ADEC, 0, 160);
  });
  sending.get_future().wait();
  CHECK(send.wait_for(milliseconds(20)) == std::future_status::timeout);
  auto close = std::async(std::launch::async, [] { return RK_MPI_ADEC_DestroyChn(0); });
  CHECK(send.wait_for(seconds(2)) == std::future_status::ready);
  send.get();
  CHECK(close.wait_for(milliseconds(0)) == std::future_status::timeout);
  CHECK(RK_MPI_SYS_RegisterOutCb(&sink, Decoded) == -RK_ERR_SYS_NOTREADY);
  CHECK(RK_MPI_ADEC_CreateChn(0, &dec) == -RK_ERR_ADEC_BUSY);
  release_decoder.set_value();
  CHECK(!close.get());
  CHECK(!RK_MPI_ADEC_CreateChn(0, &dec));
  SubmitAudio(RK_ID_ADEC, 0, 160);
  auto out = RK_MPI_SYS_GetMediaBuffer(RK_ID_ADEC, 0, 2000);
  CHECK(out && RK_MPI_MB_GetSize(out) == 320);
  CHECK(!RK_MPI_MB_ReleaseBuffer(out));
  CHECK(!RK_MPI_ADEC_DestroyChn(0));
}

void TestSystemConnections() {
  const MPP_CHN_S first = {RK_ID_ADEC, 0, ADEC_MAX_CHN_NUM - 1};
  const MPP_CHN_S next = {RK_ID_ADEC, 0, 0};
  ADEC_CHN_ATTR_S dec = {};
  dec.enCodecType = RK_CODEC_TYPE_G711A;
  dec.stAdecG711A = {1, 8000};
  CHECK(!RK_MPI_ADEC_CreateChn(first.s32ChnId, &dec));
  CHECK(!RK_MPI_ADEC_CreateChn(next.s32ChnId, &dec));
  CHECK(!RK_MPI_SYS_Bind(&source, &first));
  CHECK(!RK_MPI_SYS_Bind(&other, &next));
  // Both ends are bound, but not to each other.
  CHECK(RK_MPI_SYS_UnBind(&source, &next) < 0);
  CHECK(RK_MPI_ADEC_DestroyChn(next.s32ChnId) == -RK_ERR_ADEC_BUSY);
  CHECK(!RK_MPI_SYS_UnBind(&other, &next));
  CHECK(!RK_MPI_SYS_Bind(&source, &first));
  CHECK(!RK_MPI_SYS_Bind(&source, &next));
  CHECK(RK_MPI_SYS_Bind(&first, &source) < 0);
  CHECK(RK_MPI_SYS_Bind(&first, &first) < 0);
  CHECK(!RK_MPI_SYS_UnBind(&source, &first));
  CHECK(RK_MPI_SYS_UnBind(&source, &first) < 0);
  CHECK(!RK_MPI_ADEC_DestroyChn(first.s32ChnId));
  CHECK(RK_MPI_AENC_DestroyChn(source.s32ChnId) == -RK_ERR_AENC_BUSY);
  auto frame = RK_MPI_MB_CreateAudioBuffer(320, RK_FALSE);
  CHECK(frame && RK_MPI_MB_GetPtr(frame));
  memset(RK_MPI_MB_GetPtr(frame), 0, 320);
  CHECK(!RK_MPI_MB_SetSize(frame, 320));
  CHECK(!RK_MPI_MB_SetTimestamp(frame, 4398046511175LL));
  CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_AENC, source.s32ChnId, frame));
  CHECK(!RK_MPI_MB_ReleaseBuffer(frame));
  auto pcm = RK_MPI_SYS_GetMediaBuffer(RK_ID_ADEC, next.s32ChnId, 3000);
  CHECK(pcm && RK_MPI_MB_GetSize(pcm) == 320);
  CHECK(RK_MPI_MB_GetTimestamp(pcm) == 4398046511175LL);
  auto samples = static_cast<short *>(RK_MPI_MB_GetPtr(pcm));
  for (int i = 0; i < 160; ++i)
    CHECK(abs(samples[i]) <= 8);
  CHECK(!RK_MPI_MB_ReleaseBuffer(pcm));
  CHECK(!RK_MPI_SYS_UnBind(&source, &next));
  for (int pass = 0; pass < 8; ++pass) {
    std::vector<std::thread> threads;
    for (int i = 0; i < 6; ++i)
      threads.emplace_back([&] { CHECK(!RK_MPI_SYS_Bind(&source, &next)); });
    for (auto &t : threads)
      t.join();
    threads.clear();
    std::atomic<int> success{0};
    for (int i = 0; i < 6; ++i)
      threads.emplace_back([&] {
        if (!RK_MPI_SYS_UnBind(&source, &next))
          ++success;
      });
    for (auto &t : threads)
      t.join();
    CHECK(success == 1);
  }
  CHECK(!RK_MPI_ADEC_DestroyChn(next.s32ChnId));
}

void Compete(bool bind) {
  std::atomic<int> success{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < 6; ++i) {
    threads.emplace_back([&] {
      const auto ret = bind ? RK_MPI_MUXER_Bind(&source, &audio)
                            : RK_MPI_MUXER_UnBind(&source, &audio);
      if (!ret)
        ++success;
      else
        CHECK(ret == (bind ? -RK_ERR_MUXER_EXIST : -RK_ERR_MUXER_NOTREADY));
    });
  }
  for (auto &worker : threads)
    worker.join();
  CHECK(success == 1);
}
} // namespace

int main() {
  CHECK(!RK_MPI_SYS_Init());
  CHECK(RK_MPI_MUXER_Bind(nullptr, &audio) == -RK_ERR_MUXER_ILLEGAL_PARAM);
  CHECK(RK_MPI_MUXER_UnBind(&source, nullptr) == -RK_ERR_MUXER_ILLEGAL_PARAM);
  CHECK(RK_MPI_MUXER_Bind(&source, &audio) == -RK_ERR_MUXER_NOTREADY);
  AENC_CHN_ATTR_S attr = {};
  attr.enCodecType = RK_CODEC_TYPE_G711A;
  attr.stAencG711A = {1, 8000, 160};
  attr.u32Bitrate = 64000;
  CHECK(!RK_MPI_AENC_CreateChn(source.s32ChnId, &attr));
  CHECK(!RK_MPI_AENC_CreateChn(other.s32ChnId, &attr));
  TestSystemConnections();
  CHECK(RK_MPI_MUXER_Bind(&source, &audio) == -RK_ERR_MUXER_NOTREADY);
  MUXER_CHN_ATTR_S mux = {};
  mux.enMode = MUXER_MODE_SINGLE;
  mux.enType = MUXER_TYPE_MPEGTS;
  char path[] = "/dev/null";
  mux.pcOutputFile = path;
  mux.stVideoStreamParam = {RK_CODEC_TYPE_H264, IMAGE_TYPE_NV12, 320, 240,
                            500000, 25, 100, 40};
  mux.stAudioStreamParam = {RK_CODEC_TYPE_G711A, RK_SAMPLE_FMT_S16, 1, 8000, 160};
  CHECK(!RK_MPI_MUXER_EnableChn(last, &mux));
  CHECK(!RK_MPI_MUXER_EnableChn(0, &mux));
  CHECK(!RK_MPI_MUXER_Bind(&source, &audio));
  CHECK(!RK_MPI_MUXER_Bind(&source, &second));
  CHECK(!RK_MPI_MUXER_UnBind(&source, &second));
  CHECK(RK_MPI_MUXER_UnBind(&source, &second) == -RK_ERR_MUXER_NOTREADY);
  CHECK(RK_MPI_MUXER_UnBind(&other, &audio) == -RK_ERR_MUXER_NOTREADY);
  CHECK(RK_MPI_MUXER_Bind(&source, &audio) == -RK_ERR_MUXER_EXIST);
  CHECK(RK_MPI_MUXER_Bind(&other, &audio) == -RK_ERR_MUXER_BUSY);
  for (auto invalid : {MUXER_CHN_S{RK_ID_AENC, MUXER_CHN_TYPE_AUDIO, last},
                       MUXER_CHN_S{RK_ID_MUXER, MUXER_CHN_TYPE_VIDEO, last},
                       MUXER_CHN_S{RK_ID_MUXER, MUXER_CHN_TYPE_BUTT, last},
                       MUXER_CHN_S{RK_ID_MUXER, MUXER_CHN_TYPE_AUDIO, last + 1}}) {
    CHECK(RK_MPI_MUXER_Bind(&source, &invalid) == -RK_ERR_MUXER_ILLEGAL_PARAM);
    CHECK(RK_MPI_MUXER_UnBind(&source, &invalid) == -RK_ERR_MUXER_ILLEGAL_PARAM);
  }
  CHECK(RK_MPI_AENC_DestroyChn(source.s32ChnId) == -RK_ERR_AENC_BUSY);
  CHECK(RK_MPI_MUXER_DisableChn(last) == -RK_ERR_MUXER_BUSY);
  CHECK(!RK_MPI_MUXER_DisableChn(0));
  CHECK(!RK_MPI_MUXER_UnBind(&source, &audio));
  for (int i = 0; i < 6; ++i) {
    Compete(true);
    Compete(false);
  }
  CHECK(!RK_MPI_MUXER_DisableChn(last));
  for (auto fmt : {RK_SAMPLE_FMT_G711A, RK_SAMPLE_FMT_G711U}) {
    auto &track = mux.stAudioStreamParam;
    track.enSampFmt = fmt;
    track.enCodecType = fmt == RK_SAMPLE_FMT_G711A ? RK_CODEC_TYPE_G711A
                                                  : RK_CODEC_TYPE_G711U;
    CHECK(!RK_MPI_MUXER_EnableChn(last, &mux));
    CHECK(!RK_MPI_MUXER_DisableChn(last));
  }
  CHECK(!RK_MPI_AENC_DestroyChn(source.s32ChnId));
  CHECK(!RK_MPI_AENC_DestroyChn(other.s32ChnId));
  TestOutputCallbacks(attr);
}
