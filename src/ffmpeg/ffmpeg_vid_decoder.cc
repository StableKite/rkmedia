#include "ffmpeg_vid_decoder.h"
#include "../parse_number.h"
#include "buffer.h"
#include <cstring>
namespace easymedia {
FFMpegDecoder::FFMpegDecoder(const char *param)
    : need_split(0), codec_id(AV_CODEC_ID_NONE), pkt(nullptr), codec(nullptr),
      ffmpeg_context(nullptr), parser(nullptr) {
  std::map<std::string, std::string> params;
  std::list<std::pair<const std::string, std::string &>> req_list;

  std::string input_data_type;
  std::string output_data_type;
  std::string split_mode;
  req_list.push_back(std::pair<const std::string, std::string &>(
      KEY_INPUTDATATYPE, input_data_type));
  req_list.push_back(std::pair<const std::string, std::string &>(
      KEY_OUTPUTDATATYPE, output_data_type));
  req_list.push_back(std::pair<const std::string, std::string &>(
      KEY_MPP_SPLIT_MODE, split_mode));

  if (!param || !parse_media_param_match(param, params, req_list) ||
      input_data_type.empty()) {
    RKMEDIA_LOGI("missing %s\n", KEY_INPUTDATATYPE);
    return;
  }
  if (!split_mode.empty() &&
      (!ParseInt(split_mode, need_split) || (need_split != 0 && need_split != 1)))
    return;
  codec_id = CodecTypeToAVCodecID(StringToCodecType(input_data_type.c_str()));
}

bool FFMpegDecoder::Init() {
  // The factory already calls Init. Explicit initialization by an application
  // must not replace a live parser, its pending packet or its codec context.
  if (ffmpeg_context)
    return true;
  if (!pkt)
    pkt = av_packet_alloc();
  if (!pkt) {
    return false;
  }
  codec = avcodec_find_decoder(codec_id);
  if (!codec || codec->type != AVMEDIA_TYPE_VIDEO) {
    RKMEDIA_LOGI("Codec not found,\n");
    return false;
  }

  if (need_split && !parser) {
    parser = av_parser_init(codec->id);
    if (!parser) {
      RKMEDIA_LOGI("parser not found\n");
      return false;
    }
  }

  ffmpeg_context = avcodec_alloc_context3(codec);
  if (!ffmpeg_context) {
    RKMEDIA_LOGI("Could not allocate video codec context.\n");
    return false;
  }

  ffmpeg_context->pkt_timebase = AVRational{1, 1000000};
  if (avcodec_open2(ffmpeg_context, codec, NULL) < 0) {
    RKMEDIA_LOGI("Could not open codec\n");
    avcodec_free_context(&ffmpeg_context);
    return false;
  }
  return true;
}

int FFMpegDecoder::Process(const std::shared_ptr<MediaBuffer> &input _UNUSED,
                           std::shared_ptr<MediaBuffer> &output _UNUSED,
                           std::shared_ptr<MediaBuffer> extra_output _UNUSED) {
  errno = ENOSYS;
  return -ENOSYS;
}

int FFMpegDecoder::SendInput(const std::shared_ptr<MediaBuffer> &input) {
  if (!ffmpeg_context)
    return -EINVAL;
  // Flow probes asynchronous support with a null input before the first frame.
  if (!input && !started)
    return 0;
  if (retry && pending != input)
    return -EAGAIN;
  const size_t size = input ? input->GetValidSize() : 0;
  if (draining)
    return size ? AVERROR_EOF : 0;
  if (size && (!input->GetPtr() || size > input->GetSize() ||
               size > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE))
    return -EINVAL;
  const bool flush = !size || input->IsEOF();
  const auto pts = size ? input->GetUSTimeStamp() : AV_NOPTS_VALUE;
  if (!retry) {
    started = true;
    offset = 0;
    if (parser && size) {
      // The parser requires zero padding. Caller-owned bytes, capacity and
      // pointers must remain unchanged, including across EAGAIN retries.
      padded.resize(size + AV_INPUT_BUFFER_PADDING_SIZE);
      input->BeginCPUAccess(true);
      memcpy(padded.data(), input->GetPtr(), size);
      input->EndCPUAccess(true);
      memset(padded.data() + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    }
  }

  auto finish = [&](int status) {
    retry = status == AVERROR(EAGAIN);
    if (retry) {
      // Do not advance the parser again until this exact packet is accepted.
      pending = input;
      return -EAGAIN;
    }
    av_packet_unref(pkt);
    pending.reset();
    return status;
  };
  if (offset > size)
    return finish(-EINVAL);
  for (;;) {
    if (pkt->size) {
      int ret = avcodec_send_packet(ffmpeg_context, pkt);
      if (ret < 0)
        return finish(ret);
      av_packet_unref(pkt);
    }
    if (offset == size && !flush)
      return finish(0);
    if (parser) {
      int left = static_cast<int>(size - offset);
      const auto ts = offset ? AV_NOPTS_VALUE : pts;
      // FFmpeg associates timestamps with byte offsets. Starting at -1
      // loses the first packet's timestamp even for a frame-aligned stream.
      int used = av_parser_parse2(parser, ffmpeg_context, &pkt->data, &pkt->size,
                                  left ? padded.data() + offset : nullptr,
                                  left, ts, ts, parser->cur_offset);
      if (used < 0 || used > left || (left && !used && !pkt->size))
        return finish(-EINVAL);
      offset += used;
      pkt->pts = parser->pts;
      pkt->dts = parser->dts;
      if (left || pkt->size)
        continue;
    } else if (offset < size) {
      pkt->data = static_cast<uint8_t *>(input->GetPtr());
      pkt->size = static_cast<int>(size);
      pkt->pts = pts;
      offset = size;
      continue;
    }
    // Drain the parser before the codec so a final partial access unit and
    // delayed B-frames reach the caller in presentation order.
    int ret = avcodec_send_packet(ffmpeg_context, nullptr);
    if (!ret || ret == AVERROR_EOF) {
      draining = true;
      return finish(0);
    }
    return finish(ret);
  }
}

std::shared_ptr<MediaBuffer> FFMpegDecoder::FetchOutput() {
  if (!ffmpeg_context) {
    errno = EINVAL;
    return nullptr;
  }
  int ret, size;
  auto release = [](AVFrame *f) { av_frame_free(&f); };
  std::unique_ptr<AVFrame, decltype(release)> frame(av_frame_alloc(), release);
  if (!frame) {
    RKMEDIA_LOGI("create frame failed .\n");
    return nullptr;
  }
  ret = avcodec_receive_frame(ffmpeg_context, frame.get());
  if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
    errno = ret == AVERROR(EAGAIN) ? EAGAIN : 0;
    return nullptr;
  } else if (ret < 0) {
    RKMEDIA_LOGI("Error during decoding\n");
    return nullptr;
  }

  size = av_image_get_buffer_size((enum AVPixelFormat)frame->format,
                                  frame->width, frame->height, 1);
  if (size <= 0)
    return nullptr;
  auto buffer = MediaBuffer::Alloc(size, MediaBuffer::MemType::MEM_HARD_WARE, 0);
  if (!buffer)
    buffer = MediaBuffer::Alloc(size);
  if (!buffer)
    return nullptr;
  ImageInfo image_info = {};
  image_info.width = frame->width;
  image_info.height = frame->height;
  image_info.vir_width = frame->width;
  image_info.vir_height = frame->height;
  image_info.pix_fmt = AVPixFmtToPixFmt((enum AVPixelFormat)frame->format);
  if (image_info.pix_fmt == PIX_FMT_NONE)
    return nullptr;
  auto buffer_out =
      std::make_shared<easymedia::ImageBuffer>(*buffer, image_info);
  buffer_out->BeginCPUAccess(false);
  ret = av_image_copy_to_buffer(
      (uint8_t *)buffer_out->GetPtr(), size,
      (const uint8_t *const *)frame->data, (const int *)frame->linesize,
      (enum AVPixelFormat)frame->format, frame->width, frame->height, 1);
  buffer_out->EndCPUAccess(false);
  if (ret < 0)
    return nullptr;
  buffer_out->SetValidSize(ret);
  buffer_out->SetUSTimeStamp(frame->pts);
  buffer_out->SetType(Type::Image);
  return buffer_out;
}

FFMpegDecoder::~FFMpegDecoder() {
  if (parser)
    av_parser_close(parser);
  avcodec_free_context(&ffmpeg_context);
  av_packet_free(&pkt);
}
DEFINE_VIDEO_DECODER_FACTORY(FFMpegDecoder)
const char *FACTORY(FFMpegDecoder)::ExpectedInputDataType() {
  return TYPENEAR(IMAGE_JPEG) TYPENEAR(VIDEO_MJPEG) TYPENEAR(VIDEO_H264)
      TYPENEAR(VIDEO_H265);
}
const char *FACTORY(FFMpegDecoder)::OutPutDataType() {
  return TYPENEAR(IMAGE_NV12) TYPENEAR(IMAGE_YUV420P);
}

} // namespace easymedia
