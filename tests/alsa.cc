#include "buffer.h"
#include "check.h"
#include "media_type.h"
#include "stream.h"

#include <cerrno>
#include <cstring>

using namespace easymedia;

static std::shared_ptr<Stream> open_pcm(bool capture, const char *format,
                                        const char *options = "channel_num=2") {
  const std::string params =
      std::string(
          "device=null\nsample_rate=44100\nframe_num=7\nsample_format=") +
      format + "\n" + options + "\n";
  return REFLECTOR(Stream)::Create<Stream>(
      capture ? "alsa_capture_stream" : "alsa_playback_stream", params.c_str());
}

#ifdef TEST_PCM_PARTIAL
#include <alsa/asoundlib.h>

// The null PCM normally completes immediately. Script the first two frames
// and the following result while keeping the actual ALSA stream open.
static bool scripted;
static unsigned calls;
static int second;
static const uint8_t *start;
static void script(int result, const void *base = nullptr) {
  scripted = true;
  calls = 0;
  second = result;
  start = static_cast<const uint8_t *>(base);
}

extern "C" {
snd_pcm_sframes_t __real_snd_pcm_writei(snd_pcm_t *, const void *,
                                        snd_pcm_uframes_t);
snd_pcm_sframes_t __real_snd_pcm_writen(snd_pcm_t *, void **,
                                        snd_pcm_uframes_t);
snd_pcm_sframes_t __real_snd_pcm_readi(snd_pcm_t *, void *, snd_pcm_uframes_t);
snd_pcm_sframes_t __real_snd_pcm_readn(snd_pcm_t *, void **, snd_pcm_uframes_t);

snd_pcm_sframes_t __wrap_snd_pcm_writei(snd_pcm_t *pcm, const void *data,
                                        snd_pcm_uframes_t count) {
  if (!scripted)
    return __real_snd_pcm_writei(pcm, data, count);
  CHECK(calls < 3 && count == (calls ? 5 : 7));
  CHECK(data == start + (calls ? 8 : 0));
  ++calls;
  return calls == 1 ? 2 : calls == 2 ? second : 5;
}

snd_pcm_sframes_t __wrap_snd_pcm_writen(snd_pcm_t *pcm, void **data,
                                        snd_pcm_uframes_t count) {
  if (!scripted)
    return __real_snd_pcm_writen(pcm, data, count);
  CHECK(calls < 2 && count == (calls ? 5 : 7));
  CHECK(data[0] == start + calls * 4 && data[1] == start + 14 + calls * 4);
  return calls++ == 0 ? 2 : second;
}

snd_pcm_sframes_t __wrap_snd_pcm_readi(snd_pcm_t *pcm, void *data,
                                       snd_pcm_uframes_t count) {
  if (!scripted)
    return __real_snd_pcm_readi(pcm, data, count);
  CHECK(calls < 2 && count == (calls ? 5 : 7));
  if (calls++ != 0)
    return second;
  const uint8_t samples[] = {11, 21, 12, 22};
  memcpy(data, samples, sizeof(samples));
  return 2;
}

snd_pcm_sframes_t __wrap_snd_pcm_readn(snd_pcm_t *pcm, void **data,
                                       snd_pcm_uframes_t count) {
  if (!scripted)
    return __real_snd_pcm_readn(pcm, data, count);
  CHECK(calls < 2 && count == (calls ? 5 : 7));
  if (calls++ != 0)
    return second;
  const uint32_t samples[] = {11, 12, 21, 22};
  memcpy(data[0], samples, 8);
  memcpy(data[1], samples + 2, 8);
  return 2;
}
}
#endif

#ifdef TEST_PLAYBACK
static void playback() {
  auto pcm = open_pcm(false, AUDIO_PCM_S16);
  auto planar = open_pcm(false, AUDIO_PCM_S16P);
  auto mb = MediaBuffer::Alloc(28);
  CHECK(pcm && planar && mb);
  auto data = mb->GetPtr();
  memset(data, 0, 28);
  mb->SetValidSize(28);
  CHECK(pcm->Write(mb) && planar->Write(mb));
  CHECK(!pcm->Write(nullptr));
  mb->SetValidSize(27);
  CHECK(!pcm->Write(mb));
  mb->SetValidSize(28);
  CHECK(!pcm->Write(data, 0, 7) && !planar->Write(nullptr, 4, 7));
  CHECK(!pcm->Write(data, SIZE_MAX, 2));
  CHECK(pcm->Write(data, 1, 27) == 24);
#ifdef TEST_PCM_PARTIAL
  script(5, data);
  CHECK(pcm->Write(mb) && calls == 2);
  script(-EAGAIN, data);
  CHECK(pcm->Write(data, 4, 7) == 2 && errno == EAGAIN);
  script(0, data);
  CHECK(!pcm->Write(mb) && calls == 2);
  script(-EINTR, data);
  CHECK(pcm->Write(mb) && calls == 3);
  script(5, data);
  CHECK(planar->Write(mb) && calls == 2);
  script(-EAGAIN, data);
  CHECK(planar->Write(data, 1, 28) == 8 && errno == EAGAIN);
  scripted = false;
#endif
  CHECK(!open_pcm(false, AUDIO_PCM_S16, "channel_num=2x"));
}
#endif

#ifdef TEST_CAPTURE
static void capture() {
  auto pcm = open_pcm(true, AUDIO_PCM_U8, "channel_num=1\nlayout=2");
  auto planar = open_pcm(true, AUDIO_PCM_S32P);
  CHECK(pcm && planar);
  auto mb = pcm->Read();
  CHECK(mb && mb->GetValidSize() == 7 && mb->GetSize() == 7);
  for (int i = 1; i < 50; ++i) {
    auto next = pcm->Read();
    CHECK(next && next->GetUSTimeStamp() - mb->GetUSTimeStamp() ==
                      i * 7000000LL / 44100);
  }
  auto stereo = planar->Read();
  CHECK(stereo && stereo->GetValidSize() == 56);
  CHECK(!pcm->Read(nullptr, 2, 7) && !planar->Read(mb->GetPtr(), 0, 1));
  CHECK(!pcm->Read(mb->GetPtr(), 2, SIZE_MAX));
#ifdef TEST_PCM_PARTIAL
  script(-EAGAIN);
  auto mic = pcm->Read();
  CHECK(mic && mic->GetValidSize() == 2);
  CHECK(!memcmp(mic->GetPtr(), "\x15\x16", 2));
  script(0);
  auto partial = planar->Read();
  const uint32_t expected[] = {11, 12, 21, 22};
  CHECK(partial && partial->GetValidSize() == sizeof(expected));
  CHECK(!memcmp(partial->GetPtr(), expected, sizeof(expected)));
  script(-EAGAIN);
  auto mono = open_pcm(true, AUDIO_PCM_S32P, "channel_num=1\nlayout=2");
  CHECK(mono);
  auto ref_mic = mono->Read();
  CHECK(ref_mic && ref_mic->GetValidSize() == 8);
  CHECK(!memcmp(ref_mic->GetPtr(), expected + 2, 8));
  scripted = false;
#endif
  int stop = 1;
  CHECK(!pcm->IoCtrl(S_STREAM_OFF, &stop) && !pcm->Read());
  CHECK(!open_pcm(true, AUDIO_PCM_S16, "channel_num=bad"));
  CHECK(!open_pcm(true, AUDIO_PCM_S16, "channel_num=1\nlayout=3"));
  CHECK(!open_pcm(true, AUDIO_PCM_S16, "channel_num=99999999999999"));
}
#endif

int main() {
#ifdef TEST_PLAYBACK
  playback();
#endif
#ifdef TEST_CAPTURE
  capture();
#endif
  return 0;
}
