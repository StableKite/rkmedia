#ifndef EASYMEDIA_RKAP_FRAME_H_
#define EASYMEDIA_RKAP_FRAME_H_

#include "key_string.h"
#include "parse_number.h"
#include "sound.h"

namespace easymedia {

// The RKAP interfaces take a count of PCM frames, not a byte count.
inline bool ValidRkapFrame(unsigned rate, size_t frames, bool noise_reduction) {
  if (rate < 8000 || rate > 48000 || frames == 0 || frames > 960)
    return false;
  if (!noise_reduction && rate != 8000 && rate != 16000)
    return false;
  return frames * 1000 == 20 * rate || frames * 1000 == 16 * rate ||
         (noise_reduction && frames * 1000 == 10 * rate);
}

inline bool ParseRkapFilter(const char *param, SampleInfo &info,
                            std::map<std::string, std::string> &params,
                            bool noise_reduction) {
  if (!param || !parse_media_param_map(param, params) ||
      !ParseInt(params[KEY_CHANNELS], info.channels) ||
      !ParseInt(params[KEY_SAMPLE_RATE], info.sample_rate) ||
      !ParseInt(params[KEY_FRAMES], info.nb_samples) ||
      !ValidRkapFrame(info.sample_rate, info.nb_samples, noise_reduction))
    return false;
  info.fmt = StringToSampleFmt(params[KEY_SAMPLE_FMT].c_str());
  if (noise_reduction)
    return info.fmt == SAMPLE_FMT_S16 && info.channels == 1;
  return (info.fmt == SAMPLE_FMT_S16 || info.fmt == SAMPLE_FMT_S16P) &&
         info.channels == 2;
}

} // namespace easymedia
#endif
