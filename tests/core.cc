#include "buffer.h"
#include "check.h"
#include "decoder.h"
#include "rga_frame.h"
#include "key_string.h"
#include "media_type.h"
#ifdef TEST_INTERNAL_FORMATS
#include "../src/c_api/rkmedia_utils.h"
#endif

#include <cerrno>
#include <climits>
#include <thread>

using namespace easymedia;

static void TestMediaTypes() {
  CHECK(StringToDataType(nullptr) == Type::None);
  CHECK(StringToDataType("") == Type::None);
  CHECK(StringToDataType("ximage:nv12") == Type::None);
  CHECK(StringToDataType("text:log") == Type::Text);
  CHECK(StringToDataType(IMAGE_GRAY8) == Type::Image);
  CHECK(StringToDataType(IMAGE_GRAY16) == Type::Image);
  CHECK(StringToDataType("image:gray8") == Type::Image);
  CHECK(StringToDataType("image:gray16") == Type::Image);
  CHECK(StringToDataType("imamge:gray8-extra") == Type::None);
  CHECK(StringToCodecType(nullptr) == CODEC_TYPE_NONE);
  CHECK(StringToCodecType("") == CODEC_TYPE_NONE);
  CHECK(!CodecTypeToString(CODEC_TYPE_NONE));
  CHECK(!CodecTypeToString(CODEC_TYPE_NB));
  CHECK(StringToCodecType(IMAGE_JPEG) == CODEC_TYPE_JPEG);
  CHECK(!strcmp(CodecTypeToString(CODEC_TYPE_JPEG), VIDEO_MJPEG));
  CHECK(!strcmp(CodecTypeToString(CODEC_TYPE_G711U), "audio:g711U"));
  CHECK(StringToCodecType("audio:g711u") == CODEC_TYPE_G711U);
  CHECK(StringToSampleFmt("audio:g711u") == SAMPLE_FMT_G711U);
  for (int i = 0; i < CODEC_TYPE_NB; ++i) {
    auto fmt = static_cast<CodecType>(i);
    auto name = CodecTypeToString(fmt);
    CHECK(name && StringToCodecType(name) == fmt);
    CHECK(StringToDataType(name) == (fmt < CODEC_TYPE_H264 ? Type::Audio
                                                          : Type::Video));
  }
#ifdef TEST_INTERNAL_FORMATS
  for (int i = IMAGE_TYPE_GRAY8; i < IMAGE_TYPE_BUTT; ++i) {
    auto fmt = static_cast<IMAGE_TYPE_E>(i);
    auto name = ImageTypeToString(fmt);
    CHECK(!name.empty() && StringToImageType(name) == fmt);
    CHECK(StringToDataType(name.c_str()) == Type::Image);
  }
  CHECK(StringToImageType("image:gray8") == IMAGE_TYPE_GRAY8);
  CHECK(StringToImageType("image:gray16") == IMAGE_TYPE_GRAY16);
  for (int i = 0; i < RK_CODEC_TYPE_NB; ++i) {
    auto name = CodecToString(static_cast<CODEC_TYPE_E>(i));
    const auto fmt = i == RK_CODEC_TYPE_MJPEG ? CODEC_TYPE_JPEG
                                               : static_cast<CodecType>(i);
    CHECK(!name.empty() && StringToCodecType(name.c_str()) == fmt);
  }
  for (int i = 0; i < RK_SAMPLE_FMT_NB; ++i) {
    auto name = SampleFormatToString(static_cast<SAMPLE_FORMAT_E>(i));
    CHECK(!name.empty() &&
          StringToSampleFmt(name.c_str()) == static_cast<SampleFormat>(i));
  }
  for (int i = 0; i < RK_ID_BUTT; ++i) {
    const auto tag = ModIdToString(static_cast<MOD_ID_E>(i));
    CHECK(tag && *tag);
  }
#endif
}

static void TestFormats() {
  for (int i = 0; i < PIX_FMT_NB; ++i) {
    auto fmt = static_cast<PixelFormat>(i);
    CHECK(PixFmtToString(fmt));
    CHECK(StringToPixFmt(PixFmtToString(fmt)) == fmt);
    CHECK(CalPixFmtSize(fmt, 0, 64) == 0);
    CHECK(CalPixFmtSize(fmt, -1, 64) == 0);
    CHECK(CalPixFmtSize(fmt, INT_MAX, INT_MAX, 16) == 0);
  }
  CHECK(CalPixFmtSize(PIX_FMT_NV12, 1920, 1080) == 3110400);
  CHECK(CalPixFmtSize(PIX_FMT_NV12, 1920, 1080, 16) == 3133440);
  CHECK(CalPixFmtSize(PIX_FMT_FBC0, 17, 15) == 4096 + 768);
  CHECK(CalPixFmtSize(PIX_FMT_FBC2, 17, 15) == 4096 + 1024);
  CHECK(CalPixFmtSize(PIX_FMT_RGB888, 30000, 30000) == 0);
  CHECK(TwoImageRectToString({}).empty());
  const ImageRect large = {-1, 0, 11000, INT_MAX};
  const auto text = ImageRectToString(large);
  CHECK(text == "(-1,0,11000,2147483647)");
  CHECK(TwoImageRectToString({large, large}) == text + "->" + text);
  auto rects = StringToTwoImageRect(text + "->" + text);
  CHECK(rects.size() == 2 && rects[0].x == -1 && rects[1].h == INT_MAX);
  CHECK(StringToImageRect(text + text).size() == 2);
  CHECK(StringToImageRect("(0,0,3,4)(5,6,7,8").empty());
  CHECK(StringToImageRect("(0,0,9999999999999999999999,1)").empty());
  CHECK(StringToTwoImageRect(text + "->(1,2,3,4").empty());
}

static void TestPublicParameters() {
  std::list<std::string> tokens;
  CHECK(!parse_media_param_list(nullptr, tokens));
  CHECK(parse_media_param_list("x,y,,z", tokens, ','));
  CHECK(tokens == std::list<std::string>({"x", "y", "", "z"}));
  std::string first, second = "untouched";
  std::list<std::pair<const std::string, std::string &>> keys;
  keys.emplace_back("first", first);
  keys.emplace_back("second", second);
  std::map<std::string, std::string> args;
  CHECK(parse_media_param_match(nullptr, args, keys) == 0);
  const char *values = "first=old\nfirst=new=value\n";
  CHECK(parse_media_param_match(values, args, keys) == 1);
  CHECK(first == "new=value" && second == "untouched");
  CHECK(get_media_value_by_key(values, "first") == first);
  CHECK(get_media_value_by_key(values, "absent").empty());
  CHECK(get_media_value_by_key(nullptr, "first").empty());
  CHECK(get_media_value_by_key(values, nullptr).empty());
  SampleInfo info = {SAMPLE_FMT_FLTP, 2, 44100, 256};
  CHECK(parse_media_param_map(to_param_string(info).c_str(), args));
  SampleInfo parsed = {};
  CHECK(ParseSampleInfoFromMap(args, parsed));
  CHECK(parsed.fmt == info.fmt && parsed.channels == info.channels &&
        parsed.sample_rate == info.sample_rate && parsed.nb_samples == info.nb_samples);
  args[KEY_FRAMES] = "256x";
  CHECK(!ParseSampleInfoFromMap(args, parsed) && parsed.nb_samples == 256);
}

static void TestClone() {
  auto src = MediaBuffer::Alloc(64);
  CHECK(src && !src->GetAtomicClock() && !src->GetDbgInfoSize());
  for (int i = 0; i < NUM_DATA_POINTERS; ++i)
    CHECK(!src->GetPtrArray(i));
  src->SetValidSize(65);
  CHECK(!MediaBuffer::Clone(*src));
  memset(src->GetPtr(), 42, 64);
  src->SetValidSize(64);
  src->SetUSTimeStamp(77);
  src->SetAtomicClock(13);
  src->SetTsvcLevel(2);
  auto copy = MediaBuffer::Clone(*src);
  CHECK(copy && copy->GetPtr() != src->GetPtr());
  CHECK(!memcmp(copy->GetPtr(), src->GetPtr(), 64));
  CHECK(copy->GetAtomicClock() == 13 && copy->GetUSTimeStamp() == 77);
  CHECK(copy->GetTsvcLevel() == 2);
}

static void TestPool() {
  using Mem = MediaBuffer::MemType;
  BufferPool invalid(0, 64, Mem::MEM_COMMON);
  CHECK(!invalid.GetBuffer(true));
  std::shared_ptr<MediaBuffer> view;
  {
    BufferPool pool(1, 64, Mem::MEM_COMMON);
    auto mb = pool.GetBuffer();
    CHECK(mb && !pool.GetBuffer(false));
    view = std::make_shared<MediaBuffer>(*mb);
    mb.reset();
    CHECK(!pool.GetBuffer(false));
    memset(view->GetPtr(), 17, 64);
  }
  CHECK(static_cast<unsigned char *>(view->GetPtr())[63] == 17);
  view.reset();

  BufferPool pool(4, 256, Mem::MEM_COMMON);
  std::vector<std::thread> threads;
  for (int i = 1; i <= 8; ++i) {
    threads.emplace_back([&pool, i] {
      for (int k = 0; k < 2000; ++k) {
        auto mb = pool.GetBuffer();
        CHECK(mb && mb->GetSize() == 256);
        memset(mb->GetPtr(), i, 256);
        CHECK(static_cast<unsigned char *>(mb->GetPtr())[255] == i);
      }
    });
  }
  for (auto &worker : threads)
    worker.join();
  std::vector<std::shared_ptr<MediaBuffer>> held;
  for (int i = 0; i < 4; ++i) {
    held.push_back(pool.GetBuffer(false));
    CHECK(held.back());
  }
  CHECK(!pool.GetBuffer(false));
}

static void TestAudioFormats() {
  CHECK(StringToSampleFmt(nullptr) == SAMPLE_FMT_NONE);
  for (int i = 0; i < SAMPLE_FMT_NB; ++i) {
    const auto fmt = static_cast<SampleFormat>(i);
    CHECK(SampleFmtToString(fmt) &&
          StringToSampleFmt(SampleFmtToString(fmt)) == fmt);
    SampleInfo info = {fmt, 2, 44100, 0};
    CHECK(SampleInfoIsValid(info));
    CHECK(GetSampleSize(info) == 2 || GetSampleSize(info) == 4 ||
          GetSampleSize(info) == 8);
    info.channels = -1;
    CHECK(!SampleInfoIsValid(info) && !GetSampleSize(info));
  }
  CHECK(!SampleInfoIsValid({SAMPLE_FMT_NB, 2, 48000, 1024}));
  CHECK(!SampleInfoIsValid({SAMPLE_FMT_S16, 2, 48000, -1}));
}

int main() {
  JpegDecodeResult result = {};
  result.bytes = 19;
  const int status = DecodeJpegToNv12(nullptr, 0, 0, nullptr, 0, result);
#ifdef TEST_MPP_DECODER
  CHECK(status == -EINVAL);
#else
  CHECK(status == -ENOSYS);
#endif
  CHECK(result.error == status && !result.backend && !result.bytes);
  RgaFrameResult frame = {};
#ifdef TEST_RGA_PROVIDER
  const int expected = -EINVAL;
#else
  const int expected = -ENOSYS;
#endif
  for (auto call : {CheckRgaFrame, ProcessRgaFrame}) {
    frame.backend = 42;
    CHECK(call(nullptr, 0, nullptr, 0, 0, 0, 0, 0, 0, 77, frame) == expected);
    CHECK(frame.error == expected && !frame.backend && !frame.bytes &&
          !frame.required && frame.pts == 77);
  }
  TestMediaTypes();
  TestPublicParameters();
  TestAudioFormats();
  TestFormats();
  TestClone();
  TestPool();
}
