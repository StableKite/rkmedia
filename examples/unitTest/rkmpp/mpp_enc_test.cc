// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "sample_io.h"
#include "../../../src/parse_number.h"
#include "buffer.h"
#include "encoder.h"
#include "key_string.h"

#include <cstring>

namespace {
enum class ReadResult { Frame, End, Error };

ReadResult ReadFrame(FILE *input, easymedia::ImageBuffer &image) {
  const ImageInfo &info = image.GetImageInfo();
  auto dst = static_cast<unsigned char *>(image.GetPtr());
  const size_t width = info.width;
  const size_t stride = info.vir_width;
  const size_t plane = stride * info.vir_height;
  if (stride == width && info.height == info.vir_height) {
    const size_t size = plane + plane / 2;
    const size_t count = fread(dst, 1, size, input);
    if (!count && feof(input) && !ferror(input))
      return ReadResult::End;
    return count == size ? ReadResult::Frame : ReadResult::Error;
  }
  // Initialize stride padding as neutral black on every unaligned frame.
  memset(dst, 16, plane);
  memset(dst + plane, 128, plane / 2);
  for (int row = 0; row < info.height + info.height / 2; ++row) {
    auto line = row < info.height ? dst + row * stride
                                  : dst + plane + (row - info.height) * stride;
    const auto count = fread(line, 1, width, input);
    if (count != width) {
      if (!row && !count && feof(input) && !ferror(input))
        return ReadResult::End;
      return ReadResult::Error;
    }
  }
  return ReadResult::Frame;
}
} // namespace

int main(int argc, char **argv) {
  std::string input_path, output_path, output_format;
  int w = 0, h = 0;
  int c;
  while ((c = getopt(argc, argv, "i:o:w:h:f:")) != -1) {
    switch (c) {
    case 'i':
      input_path = optarg;
      break;
    case 'o':
      output_path = optarg;
      break;
    case 'w':
    case 'h':
      if (!easymedia::ParseInt(optarg, c == 'w' ? w : h))
        return EXIT_FAILURE;
      break;
    case 'f': {
      const std::string fmt = optarg;
      if (fmt == "nv12_h264")
        output_format = VIDEO_H264;
      else if (fmt == "nv12_h265")
        output_format = VIDEO_H265;
      else if (fmt == "nv12_jpeg" || fmt == "nv12_jpg" ||
               fmt == "nv12_mjpeg" || fmt == "nv12_mjpg")
        output_format = IMAGE_JPEG;
      else
        return EXIT_FAILURE;
      break;
    }
    default:
      fprintf(stderr, "rkmpp_enc_test -i input.nv12 -o output.h264 "
                      "-w 320 -h 240 -f nv12_h264|nv12_h265|nv12_jpeg\n");
      return EXIT_FAILURE;
    }
  }
  if (input_path.empty() || output_path.empty() || output_format.empty() ||
      w <= 0 || h <= 0 || ((w | h) & 1) || int64_t(w) * h > INT_MAX / 7 ||
      !CalPixFmtSize(PIX_FMT_NV12, w, h, 16))
    return EXIT_FAILURE;
  auto input = sample::OpenInput(input_path);
  sample::Output output;
  if (!input || !output.Open(output_path, input.get())) {
    fprintf(stderr, "Cannot open input or output\n");
    return EXIT_FAILURE;
  }

  std::string mpp_codec = "rkmpp";
  std::string param;
  PARAM_STRING_APPEND(param, KEY_OUTPUTDATATYPE, output_format);
  auto mpp_enc = easymedia::REFLECTOR(Encoder)::Create<easymedia::VideoEncoder>(
      mpp_codec.c_str(), param.c_str());

  if (!mpp_enc) {
    fprintf(stderr, "Create encoder %s failed\n", mpp_codec.c_str());
    return EXIT_FAILURE;
  }

  ImageInfo info = {PIX_FMT_NV12, w, h, UPALIGNTO16(w), UPALIGNTO16(h)};
  MediaConfig enc_config = {};

  if (output_format == VIDEO_H264 || output_format == VIDEO_H265) {
    enc_config.type = Type::Video;
    VideoConfig &vid_cfg = enc_config.vid_cfg;
    ImageConfig &img_cfg = vid_cfg.image_cfg;
    img_cfg.image_info = info;
    vid_cfg.qp_init = 24;
    vid_cfg.qp_step = 4;
    vid_cfg.qp_min = 12;
    vid_cfg.qp_max = 48;
    vid_cfg.bit_rate = w * h * 7;
    if (vid_cfg.bit_rate > 1000000) {
      vid_cfg.bit_rate /= 1000000;
      vid_cfg.bit_rate *= 1000000;
    }
    vid_cfg.frame_rate = 30;
    vid_cfg.frame_rate_den = 1;
    vid_cfg.frame_in_rate = vid_cfg.frame_rate;
    vid_cfg.frame_in_rate_den = vid_cfg.frame_rate_den;
    vid_cfg.level = 52;
    vid_cfg.gop_size = vid_cfg.frame_rate;
    vid_cfg.profile = output_format == VIDEO_H264 ? 100 : 1;
    // vid_cfg.rc_quality = "aq_only"; vid_cfg.rc_mode = "vbr";
    vid_cfg.rc_quality = KEY_HIGHEST;
    vid_cfg.rc_mode = KEY_CBR;
  } else if (output_format == IMAGE_JPEG) {
    enc_config.type = Type::Image;
    ImageConfig &img_cfg = enc_config.img_cfg;
    img_cfg.image_info = info;
    img_cfg.qfactor = 50;
  }

  if (!mpp_enc->InitConfig(enc_config)) {
    fprintf(stderr, "Init config of encoder %s failed\n", mpp_codec.c_str());
    return EXIT_FAILURE;
  }

  void *extra_data = nullptr;
  size_t extra_size = 0;
  mpp_enc->GetExtraData(&extra_data, &extra_size);
  if (extra_size && (!extra_data || !output.Write(extra_data, extra_size)))
    return EXIT_FAILURE;

  using namespace easymedia;
  const size_t len = CalPixFmtSize(info);
  const auto mem = MediaBuffer::MemType::MEM_HARD_WARE;
  auto src = std::make_shared<ImageBuffer>(MediaBuffer::Alloc2(len, mem), info);
  auto dst = MediaBuffer::Alloc(len, mem);
  if (!src->GetPtr() || src->GetSize() < len || !dst || !dst->GetPtr() ||
      dst->GetSize() < len)
    return EXIT_FAILURE;
  size_t count = 0;
  for (;;) {
    src->BeginCPUAccess(false);
    const auto read = ReadFrame(input.get(), *src);
    src->EndCPUAccess(false);
    if (read == ReadResult::End)
      break;
    if (read == ReadResult::Error) {
      fprintf(stderr, "Incomplete NV12 frame %zu or read error\n", count + 1);
      return EXIT_FAILURE;
    }

    src->SetValidSize(len);
    dst->SetValidSize(dst->GetSize());
    if (mpp_enc->Process(src, dst, nullptr) || !dst || !dst->GetPtr() ||
        !dst->IsValid() || dst->GetValidSize() > dst->GetSize()) {
      fprintf(stderr, "Frame %zu encode failed\n", count + 1);
      return EXIT_FAILURE;
    }
    dst->BeginCPUAccess(true);
    const bool ok = output.Write(dst->GetPtr(), dst->GetValidSize());
    dst->EndCPUAccess(true);
    if (!ok) {
      fprintf(stderr, "Frame %zu write failed\n", count + 1);
      return EXIT_FAILURE;
    }
    ++count;
    fprintf(stderr, "frame %zu encoded, type %s, out %zu bytes\n", count,
            dst->GetUserFlag() & MediaBuffer::kIntra ? "I frame" : "P frame",
            dst->GetValidSize());
  }
  return count && output.Finish() ? EXIT_SUCCESS : EXIT_FAILURE;
}
