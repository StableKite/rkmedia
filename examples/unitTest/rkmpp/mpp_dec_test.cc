// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "sample_io.h"
#include "../../../src/parse_number.h"
#include "buffer.h"
#include "decoder.h"
#include "key_string.h"
#include "media_config.h"
#include "utils.h"

#include <atomic>
#include <chrono>
#include <thread>

using namespace easymedia;
namespace {
using Buffer = std::shared_ptr<MediaBuffer>;
using Clock = std::chrono::steady_clock;
const auto idle_limit = std::chrono::seconds(10);

Buffer ReadFile(FILE *file) {
  struct stat st;
  if (fstat(fileno(file), &st) || st.st_size <= 0 || st.st_size > INT_MAX)
    return nullptr;
  const auto size = static_cast<size_t>(st.st_size);
  auto packet = MediaBuffer::Alloc(size);
  if (!packet || fread(packet->GetPtr(), 1, size, file) != size)
    return nullptr;
  packet->SetValidSize(size);
  return packet;
}

bool DumpFrame(sample::Output &output, const Buffer &frame) {
  if (!frame || frame->GetType() != Type::Image || !frame->GetPtr())
    return false;
  const auto &info = static_cast<ImageBuffer &>(*frame).GetImageInfo();
  const int bytes = CalPixFmtSize(info);
  if (bytes <= 0 || size_t(bytes) > frame->GetValidSize() ||
      frame->GetValidSize() > frame->GetSize())
    return false;
  // Retain the virtual dimensions expected by existing raw-video readers.
  fprintf(stderr, "got one frame, format: %s <%dx%d>in<%dx%d>\n",
          PixFmtToString(info.pix_fmt), info.width, info.height,
          info.vir_width, info.vir_height);
  if (!output.Enabled())
    return true;
  frame->BeginCPUAccess(true);
  const bool written = output.Write(frame->GetPtr(), bytes);
  frame->EndCPUAccess(true);
  return written;
}

class VideoRun {
public:
  VideoRun(VideoDecoder &codec, sample::Output &sink)
      : decoder(codec), output(sink) {}

  bool Run(FILE *file, const std::string &dir, bool hevc, bool async) {
    std::thread reader;
    if (async)
      reader = std::thread(&VideoRun::Drain, this);

    const bool submitted = Submit(file, dir, hevc, async);
    if (!submitted)
      stop = true;
    draining = true;
    if (async)
      reader.join();
    else
      Drain();
    // Only the consumer updates complete and frames. Inspect both after join.
    fprintf(stderr, "decoded %zu frames, eos=%d\n", frames, int(complete));
    return submitted && complete && frames;
  }

private:
  bool Submit(FILE *file, const std::string &dir, bool hevc, bool async) {
    for (size_t index = 0; !stop; ++index) {
      Buffer packet;
      if (file) {
        constexpr size_t chunk = 16 * 1024;
        packet = MediaBuffer::Alloc(chunk);
        if (!packet)
          return false;
        const size_t count = fread(packet->GetPtr(), 1, chunk, file);
        if (ferror(file) || (!count && !feof(file)))
          return false;
        if (count)
          packet->SetValidSize(count);
        else
          packet.reset();
      } else {
        const auto base = dir + "/" + std::to_string(index);
        auto part = sample::OpenInput(base + (hevc ? ".h265_frame" : ".h264_frame"));
        if (!part && errno == ENOENT && hevc)
          part = sample::OpenInput(base + ".jpg"); // Historical HEVC suffix
        if (part) {
          if (!output.AcceptInput(part.get()))
            return false;
          packet = ReadFile(part.get());
          if (!packet)
            return false;
        } else if (errno != ENOENT || !index) {
          return false;
        }
      }

      const bool last = !packet;
      if (last) {
        if (!index)
          return false;
        packet = std::make_shared<MediaBuffer>();
        packet->SetEOF(true);
      }
      packet->SetUSTimeStamp(easymedia::gettimeofday());
      const auto deadline = Clock::now() + idle_limit;
      for (;;) {
        if (stop)
          return false;
        const int status = decoder.SendInput(packet);
        if (!status)
          break;
        if (status != -EAGAIN || Clock::now() >= deadline)
          return false;
        if (async)
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        else
          Receive();
      }
      if (last)
        return true;
      if (!async)
        Receive();
    }
    return false;
  }

  bool Receive() {
    errno = 0;
    auto frame = decoder.FetchOutput();
    if (!frame) {
      if (errno && errno != EAGAIN && errno != ETIMEDOUT)
        stop = true;
      return false;
    }
    if (frame->IsValid()) {
      if (!DumpFrame(output, frame)) {
        stop = true;
        return false;
      }
      ++frames;
    }
    // A final packet may carry both a decoded frame and the EOS flag.
    if (frame->IsEOF()) {
      complete = true;
      stop = true;
    }
    return frame->IsValid();
  }

  void Drain() {
    auto progress = Clock::now();
    while (!stop) {
      if (Receive() || !draining)
        progress = Clock::now();
      else if (Clock::now() - progress >= idle_limit)
        break;
    }
  }

  VideoDecoder &decoder;
  sample::Output &output;
  std::atomic<bool> stop{false};
  std::atomic<bool> draining{false};
  size_t frames = 0;
  bool complete = false;
};

bool DecodeJpeg(VideoDecoder &decoder, FILE *file, int w, int h,
                sample::Output &output) {
  auto input = ReadFile(file);
  if (!input || input->GetValidSize() < 4)
    return false;
  auto data = static_cast<unsigned char *>(input->GetPtr());
  if (data[input->GetValidSize() - 2] != 0xff ||
      data[input->GetValidSize() - 1] != 0xd9)
    return false;
  // The decoder chooses a device or host slot based on the JPEG header.
  Buffer frame = std::make_shared<ImageBuffer>();
  if (decoder.Process(input, frame) || !frame || !frame->IsValid() ||
      frame->GetType() != Type::Image)
    return false;
  const auto &info = static_cast<ImageBuffer &>(*frame).GetImageInfo();
  return info.width == w && info.height == h && DumpFrame(output, frame);
}
} // namespace

int main(int argc, char **argv) {
  std::string dir, path, target, format;
  int bframe = 1, async = 0, width = 0, height = 0;
  int c;
  while ((c = getopt(argc, argv, "i:d:f:b:o:t:w:h:")) != -1) {
    switch (c) {
    case 'i':
      path = optarg;
      break;
    case 'd':
      dir = optarg;
      break;
    case 'o':
      target = optarg;
      break;
    case 'f':
      format = optarg;
      break;
    case 'b':
    case 't': {
      int &flag = c == 'b' ? bframe : async;
      if (!ParseInt(optarg, flag) || (flag != 0 && flag != 1))
        return EXIT_FAILURE;
      break;
    }
    case 'w':
    case 'h':
      if (!ParseInt(optarg, c == 'w' ? width : height))
        return EXIT_FAILURE;
      break;
    default:
      fprintf(stderr, "rkmpp_dec_test -i file.h264 -f h264|h265 -o out.nv12 -t 0|1\n"
                      "rkmpp_dec_test -d frames -f h264|h265 -o out.nv12\n"
                      "rkmpp_dec_test -i file.jpg -f jpeg -w 320 -h 240 -o out.nv12\n");
      return EXIT_FAILURE;
    }
  }
  if (dir.empty() == path.empty())
    return EXIT_FAILURE;
  if (format == "jpg" || format == "jpeg")
    format = IMAGE_JPEG;
  else if (format == "h264")
    format = VIDEO_H264;
  else if (format == "hevc" || format == "h265")
    format = VIDEO_H265;
  const bool jpeg = format == IMAGE_JPEG;
  if (jpeg ? (path.empty() || !CalPixFmtSize(PIX_FMT_NV16, width, height, 16))
           : (format != VIDEO_H264 && format != VIDEO_H265))
    return EXIT_FAILURE;

  auto file = path.empty() ? sample::Input()
                           : sample::OpenInput(path);
  sample::Output output;
  if ((!path.empty() && !file) ||
      (!target.empty() && !output.Open(target, file.get()))) {
    fprintf(stderr, "Cannot open input or output\n");
    return EXIT_FAILURE;
  }

  std::string param;
  PARAM_STRING_APPEND(param, KEY_INPUTDATATYPE, format);
  if (!bframe && format == VIDEO_H264)
    PARAM_STRING_APPEND_TO(param, KEY_MPP_GROUP_MAX_FRAMES, 4);
  if (jpeg) {
    PARAM_STRING_APPEND(param, KEY_OUTPUTDATATYPE, IMAGE_NV12);
    PARAM_STRING_APPEND_TO(param, KEY_MPP_GROUP_MAX_FRAMES, 0);
  }
  PARAM_STRING_APPEND_TO(param, KEY_MPP_SPLIT_MODE, int(!jpeg && dir.empty()));
  PARAM_STRING_APPEND_TO(param, KEY_OUTPUT_TIMEOUT, 200);
  auto decoder = REFLECTOR(Decoder)::Create<VideoDecoder>("rkmpp", param.c_str());
  if (!decoder) {
    fprintf(stderr, "Cannot create MPP decoder\n");
    return EXIT_FAILURE;
  }
  const bool ok = jpeg ? DecodeJpeg(*decoder, file.get(), width, height, output)
                       : VideoRun(*decoder, output).Run(file.get(), dir,
                                                        format == VIDEO_H265,
                                                        async != 0);
  if (!ok || !output.Finish()) {
    fprintf(stderr, "Decode or output failed\n");
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
