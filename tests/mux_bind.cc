#include "check.h"
#include "rkmedia_api.h"

#include <atomic>
#include <thread>
#include <vector>

namespace {
constexpr int last = MUXER_MAX_CHN_NUM - 1;
const MPP_CHN_S source = {RK_ID_AENC, 0, AENC_MAX_CHN_NUM - 1};
const MPP_CHN_S other = {RK_ID_AENC, 0, 0};
const MUXER_CHN_S audio = {RK_ID_MUXER, MUXER_CHN_TYPE_AUDIO, last};
const MUXER_CHN_S second = {RK_ID_MUXER, MUXER_CHN_TYPE_AUDIO, 0};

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
  CHECK(!RK_MPI_AENC_DestroyChn(source.s32ChnId));
  CHECK(!RK_MPI_AENC_DestroyChn(other.s32ChnId));
}
