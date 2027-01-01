// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef EASYMEDIA_FFMPEG_VIDEO_ENCODER_H
#define EASYMEDIA_FFMPEG_VIDEO_ENCODER_H

#include "encoder.h"
extern "C" {
#define __STDC_CONSTANT_MACROS
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace easymedia {

class FFMpegVideoEncoder : public VideoEncoder {
public:
  FFMpegVideoEncoder(const char *param);
  virtual ~FFMpegVideoEncoder();
  static const char *GetCodecName() { return "ffmpeg_vid"; }

  virtual bool InitConfig(const MediaConfig &cfg) override;
  virtual bool Init() override;
  virtual int Process(const std::shared_ptr<MediaBuffer> &input,
                      std::shared_ptr<MediaBuffer> &output,
                      std::shared_ptr<MediaBuffer> extra_output) override;
  virtual int SendInput(const std::shared_ptr<MediaBuffer> &input) override;
  virtual std::shared_ptr<MediaBuffer> FetchOutput() override;

protected:
  bool CheckConfigChange(std::pair<uint32_t, std::shared_ptr<ParameterBuffer>>);
  int EncodeControl(int cmd, void *param);

private:
  std::mutex codec_mutex;
  enum AVCodecID CodecId_;
  const AVCodec *Codec_;
  AVCodecContext *Context_;
  AVFrame *frame;
  std::string OutputType_;
  std::string CodecName_;
  std::string mode, quality;
  // Encode in frame ticks, then restore exact caller timestamps after
  // reordering. Only outstanding frames need entries.
  std::map<int64_t, int64_t> timestamps;
  int64_t next_pts = 0;
  bool flush_requested = false;
  bool draining = false;
  bool finished = false;
};

} // namespace easymedia

#endif // EASYMEDIA_FFMPEG_VIDEO_ENCODER_H
