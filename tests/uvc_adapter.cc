// Exercise the actual flow, recording the calls that would go to rkuvc.
#include "check.h"
#include "../src/uvc/uvc_flow.h"
#include <atomic>
#include <chrono>
#include <thread>

using namespace easymedia;
static int starts, joins, mode;
static std::atomic<int> frames{0};
static std::atomic<unsigned> format{MPP_FMT_BUTT};

extern "C" {
void uvc_control_run(int value) {
  CHECK(!mode);
  mode = value;
  ++starts;
}
void uvc_control_join(int value) {
  CHECK(mode == value && value);
  mode = 0;
  ++joins;
}
void mpi_enc_set_format(MppFrameFormat value) { format = value; }
void uvc_read_camera_buffer(void *ptr, int fd, int size, void *extra, int len) {
  CHECK(ptr && fd == -1 && !extra && !len);
  CHECK(size == (format == MPP_FMT_YUV420SP ? 384 : 512));
  ++frames;
}
}

int main() {
  const std::string top = KEY_NAME "=uvc_flow\n" KEY_INPUTDATATYPE "="
      IMAGE_NV12 "\n" KEY_OUTPUTDATATYPE "=NULL\n";
  auto make = [&](std::string args) {
    auto params = args.empty() ? top : JoinFlowParam(top, 1, args);
    return REFLECTOR(Flow)::Create<Flow>("uvc_flow", params.c_str());
  };
  const std::string dims = KEY_UVC_WIDTH "=16\n" KEY_UVC_HEIGHT "=16\n";
  const std::string codec = KEY_UVC_FORMAT "=mjpeg\n";
  const std::string event = KEY_UVC_EVENT_CODE "=0\n";
  CHECK(!make(""));
  CHECK(!make(dims + codec));
  CHECK(!make(dims + event));
  CHECK(!make(event + codec));
  for (auto bad : {"-1", "16x", "9999999999999999999999"}) {
    CHECK(!make(dims + codec + KEY_UVC_EVENT_CODE "=" + bad + "\n"));
    CHECK(!make(event + codec + KEY_UVC_HEIGHT "=16\n" KEY_UVC_WIDTH "=" +
                bad + "\n"));
  }
  CHECK(!starts && !joins);
  for (int once : {0, 1}) {
    auto flow = make(dims + codec + KEY_UVC_EVENT_CODE "=" +
                     std::to_string(once) + "\n");
    CHECK(flow && mode == (once ? UVC_CONTROL_LOOP_ONCE : UVC_CONTROL_CHECK_STRAIGHT));
    CHECK(flow->Control(123) == -ENOSYS);
    MediaBufferVector input;
    CHECK(!do_uvc(flow.get(), input));
    input.push_back(nullptr);
    CHECK(!do_uvc(flow.get(), input));
    const ImageInfo info = {once ? PIX_FMT_YUYV422 : PIX_FMT_NV12, 16, 16, 16, 16};
    auto image = std::make_shared<ImageBuffer>(MediaBuffer::Alloc2(512), info);
    input[0] = image;
    image->SetValidSize(1);
    CHECK(!do_uvc(flow.get(), input));
    image->SetValidSize(513);
    CHECK(!do_uvc(flow.get(), input));
    image->SetValidSize(CalPixFmtSize(info));
    image->GetImageInfo().width = 14;
    CHECK(!do_uvc(flow.get(), input));
    image->GetImageInfo() = info;
    CHECK(frames == once);
    flow->SendInput(input[0], 0);
    for (int i = 0; i < 2000 && frames == once; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(frames == once + 1);
    CHECK(format == (once ? MPP_FMT_YUV422_YUYV : MPP_FMT_YUV420SP));
    flow.reset();
    CHECK(!mode && starts == joins && joins == once + 1);
  }
}
