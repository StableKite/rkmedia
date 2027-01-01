#include "../src/stream/camera/v4l2_stream.h"
#include "check.h"
#include "rkmedia_api.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <future>
#include <sys/mman.h>

using namespace easymedia;

namespace {
constexpr unsigned width = 128, height = 64, stride = 144;
constexpr unsigned bytes = stride * height * 3 / 2;
int pipes[2];
int capture_fd = -1;
int maps, opens, queued, starts, stops;
bool multi, output, compressed, fail_metadata;
bool invalid_caps, invalid_stride, bad_frame, interrupt_query;
unsigned count = 2, used = bytes, metadata = 4;
std::atomic<bool> waiting{false}, delay{false};

int Open(const char *, int flags, ...) {
  CHECK(flags & O_NONBLOCK);
  CHECK(pipe(pipes) == 0);
  ++opens;
  return pipes[0];
}

int Close(int fd) {
  CHECK(fd == pipes[0]);
  CHECK(!close(fd));
  CHECK(!close(pipes[1]));
  --opens;
  return 0;
}

void *Map(void *, size_t size, int, int, int, int64_t offset) {
  if (fail_metadata && offset == 1)
    return MAP_FAILED;
  ++maps;
  return calloc(1, size);
}

int Unmap(void *ptr, size_t) {
  --maps;
  free(ptr);
  return 0;
}

int Control(int fd, unsigned long request, ...) {
  CHECK(fd == pipes[0]);
  va_list args;
  va_start(args, request);
  auto *arg = va_arg(args, void *);
  va_end(args);
  auto *buf = static_cast<v4l2_buffer *>(arg);
  switch (request) {
  case VIDIOC_QUERYCAP: {
    if (interrupt_query) {
      interrupt_query = false;
      errno = EINTR;
      return -1;
    }
    auto cap = static_cast<v4l2_capability *>(arg);
    cap->capabilities = V4L2_CAP_STREAMING |
        (output ? V4L2_CAP_VIDEO_OUTPUT : multi ? V4L2_CAP_VIDEO_CAPTURE_MPLANE
                                               : V4L2_CAP_VIDEO_CAPTURE);
    if (invalid_caps)
      cap->capabilities |= V4L2_CAP_DEVICE_CAPS;
    return 0;
  }
  case VIDIOC_S_FMT: {
    auto &fmt = static_cast<v4l2_format *>(arg)->fmt;
    if (multi) {
      fmt.pix_mp.num_planes = 2;
      fmt.pix_mp.plane_fmt[0].bytesperline = stride;
      fmt.pix_mp.plane_fmt[0].sizeimage = bytes;
      fmt.pix_mp.plane_fmt[1].sizeimage = 16;
    } else {
      CHECK(fmt.pix.quantization == (output ? V4L2_QUANTIZATION_FULL_RANGE
                                           : V4L2_QUANTIZATION_LIM_RANGE));
      fmt.pix.bytesperline = compressed ? 0 : invalid_stride ? width - 1 : stride;
      fmt.pix.sizeimage = bytes;
      if (fmt.pix.pixelformat == V4L2_PIX_FMT_BGR24) {
        fmt.pix.bytesperline = width * 3;
        fmt.pix.sizeimage = width * height * 3;
      }
    }
    return 0;
  }
  case VIDIOC_REQBUFS:
    static_cast<v4l2_requestbuffers *>(arg)->count = count;
    return 0;
  case VIDIOC_QUERYBUF:
    if (multi) {
      CHECK(buf->length == 2);
      buf->m.planes[0].length = bytes;
      buf->m.planes[1].length = 16;
      buf->m.planes[1].m.mem_offset = 1;
    } else
      buf->length = bytes;
    return 0;
  case VIDIOC_EXPBUF:
    errno = ENOTTY;
    return -1;
  case VIDIOC_QBUF:
    if (output)
      CHECK(buf->bytesused == bytes && buf->length >= bytes);
    else if (!multi && buf->memory == V4L2_MEMORY_DMABUF && !buf->index)
      capture_fd = buf->m.fd;
    ++queued;
    return 0;
  case VIDIOC_STREAMON:
    ++starts;
    return 0;
  case VIDIOC_STREAMOFF:
    ++stops;
    return 0;
  case VIDIOC_DQBUF:
    if (delay) {
      waiting = true;
      errno = EAGAIN;
      return -1;
    }
    buf->timestamp.tv_sec = 2;
    if (!multi && !output && buf->memory == V4L2_MEMORY_DMABUF)
      buf->m.fd = capture_fd;
    buf->timestamp.tv_usec = 31;
    if (bad_frame)
      buf->flags |= V4L2_BUF_FLAG_ERROR;
    if (multi) {
      buf->m.planes[0].bytesused = used;
      buf->m.planes[1].bytesused = metadata;
    } else
      buf->bytesused = used;
    return 0;
  default:
    CHECK(false);
    return -1;
  }
}

std::shared_ptr<Stream> Create(const std::string &extra = {}) {
  std::string args;
  PARAM_STRING_APPEND(args, KEY_DEVICE, "test");
  PARAM_STRING_APPEND_TO(args, KEY_BUFFER_WIDTH, width);
  PARAM_STRING_APPEND_TO(args, KEY_BUFFER_HEIGHT, height);
  if (compressed)
    PARAM_STRING_APPEND(args, KEY_OUTPUTDATATYPE, IMAGE_JPEG);
  args += extra;
  return REFLECTOR(Stream)::Create<Stream>(
      output ? "v4l2_output_stream" : "v4l2_capture_stream", args.c_str());
}

void Capture() {
  auto camera = Create();
  CHECK(camera && maps == 2 && queued == 2);
  auto frame = camera->Read();
  CHECK(frame && frame->GetType() == Type::Image);
  CHECK(frame->GetUSTimeStamp() == 2000031 && frame->GetValidSize() == bytes);
  auto image = std::static_pointer_cast<ImageBuffer>(frame);
  CHECK(image->GetVirWidth() == int(stride));
  CHECK(image->GetWidth() == int(width));
  auto copy = std::make_shared<ImageBuffer>(*image);
  frame.reset();
  image.reset();
  CHECK(queued == 2);
  copy.reset();
  CHECK(queued == 3);
  used = bytes - 1;
  CHECK(!camera->Read() && queued == 4);
  used = bytes + 1;
  CHECK(!camera->Read() && queued == 5);
  used = bytes;
  frame = camera->Read();
  CHECK(frame && !camera->IoCtrl(S_STREAM_OFF));
  camera.reset();
  CHECK(stops == 1 && opens == 1 && maps == 1);
  frame.reset();
  CHECK(!opens && !maps && queued == 5);
}

void InvalidInputs() {
  for (auto bad : {KEY_FRAMES "=1", KEY_FRAMES "=n", KEY_CAMERA_ID "=-1",
                   KEY_USE_LIBV4L2 "=2", KEY_V4L2_QUANTIZATION "=1000",
                   KEY_V4L2_COLORSPACE "=unknown", KEY_V4L2_MEM_TYPE "=other",
                   KEY_V4L2_MEM_TYPE "=MEMORY_USERPTR", KEY_V4L2_CAP_TYPE "=bad",
                   KEY_FRAMES "=2222222222222222222222",
                   KEY_OUTPUTDATATYPE "=image:unknown"})
    CHECK(!Create(bad));
  invalid_caps = true;
  CHECK(!Create());
  invalid_caps = false;
  invalid_stride = true;
  CHECK(!Create());
  invalid_stride = false;
  count = 0;
  CHECK(!Create());
  count = 2;
  CHECK(!opens && !maps);
  const auto &formats = GetStringOfV4L2Fmts();
  CHECK(formats.find(TYPENEAR(IMAGE_NV12)) != std::string::npos);
  CHECK(formats.find(TYPENEAR(VIDEO_H264)) != std::string::npos);
}

void Planes() {
  multi = true;
  fail_metadata = true;
  CHECK(!Create() && !maps && !opens);
  fail_metadata = false;
  interrupt_query = true;
  auto camera = Create();
  CHECK(camera && maps == 4 && !interrupt_query);
  int before = queued;
  metadata = 17;
  CHECK(!camera->Read() && queued == before + 1);
  metadata = 4;
  bad_frame = true;
  CHECK(!camera->Read() && queued == before + 2);
  bad_frame = false;
  auto frame = camera->Read();
  CHECK(frame && frame->GetDbgInfo() && frame->GetDbgInfoSize() == metadata);
  frame.reset();
  CHECK(queued == before + 3);
  unsigned char data[width * height * 3 / 2];
  memset(data, 45, sizeof(data));
  UserPicArg arg = {sizeof(data) - 1, data};
  CHECK(camera->IoCtrl(S_INSERT_USER_PICTURE, static_cast<void *>(&arg)) != 0);
  ++arg.size;
  CHECK(!camera->IoCtrl(S_INSERT_USER_PICTURE, static_cast<void *>(&arg)));
  CHECK(!camera->IoCtrl(S_ENABLE_USER_PICTURE));
  memset(data, 0, sizeof(data));
  auto picture = camera->Read();
  CHECK(picture && picture->GetValidSize() == sizeof(data));
  CHECK(picture->GetUSTimeStamp() == 2000031 && queued == before + 4);
  CHECK(*static_cast<unsigned char *>(picture->GetPtr()) == 45);
  CHECK(!camera->IoCtrl(S_DISABLE_USER_PICTURE));
  camera.reset();
  CHECK(!opens && !maps);
  multi = false;
}

void Stop() {
  auto camera = Create();
  CHECK(camera);
  const int initial = starts;
  CHECK(!camera->IoCtrl(S_STREAM_OFF));
  CHECK(!camera->Read() && starts == initial && camera->Eof());
  camera.reset();
  camera = Create();
  CHECK(camera);
  delay = true;
  auto future = std::async(std::launch::async, [&] { return camera->Read(); });
  for (int i = 0; i < 1000 && !waiting; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  CHECK(waiting);
  CHECK(!camera->IoCtrl(S_STREAM_OFF));
  CHECK(future.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  CHECK(!future.get());
  delay = waiting = false;
}

void Output() {
  output = true;
  CHECK(!Create(KEY_FRAMES "=bad"));
  CHECK(!Create(KEY_V4L2_MEM_TYPE "=MEMORY_OVERLAY"));
  auto sink = Create(KEY_V4L2_MEM_TYPE "=MEMORY_MMAP");
  CHECK(sink && maps == 1);
  auto memory = MediaBuffer::Alloc(bytes);
  CHECK(memory && memory->GetPtr());
  memset(memory->GetPtr(), 29, bytes);
  memory->SetValidSize(bytes - 1);
  CHECK(!sink->Write(memory));
  memory->SetValidSize(bytes);
  CHECK(sink->Write(memory));
  sink.reset();
  CHECK(!maps && !opens);
  auto dma = Create();
  CHECK(dma && !dma->Write(memory));
  memory->SetFD(99);
  CHECK(dma->Write(memory));
  memory->SetFD(-1);
  output = false;
}

#ifdef RKMEDIA_RKRGA_ENABLED
void Overlay() {
  used = width * height * 3;
  auto camera = Create(KEY_V4L2_MEM_TYPE "=MEMORY_DMABUF\n"
                       KEY_OUTPUTDATATYPE "=" IMAGE_RGB888);
  CHECK(camera && capture_fd >= 0);
  auto frame = camera->Read();
  CHECK(frame && frame->GetFD() == capture_fd && frame->GetPtr());
  frame->BeginCPUAccess(false);
  memset(frame->GetPtr(), 29, used);
  frame->EndCPUAccess(false);
  frame.reset();
  uint32_t pixels[32 * 32];
  memset(pixels, 255, sizeof(pixels));
  ImageOsd osd = {};
  osd.w = osd.h = 32;
  osd.data = pixels;
  osd.pix_fmt = PIX_FMT_ARGB8888;
  osd.enable = 1;
  osd.x = width;
  CHECK(camera->IoCtrl(S_RGA_OSD_INFO, static_cast<void *>(&osd)) == -EINVAL);
  osd.x = 64;
  CHECK(!camera->IoCtrl(S_RGA_OSD_INFO, static_cast<void *>(&osd)));
  memset(pixels, 0, sizeof(pixels));
  ImageBorder line = {};
  line.w = line.h = 32;
  line.color = -1;
  line.enable = 1;
  line.y = height;
  CHECK(camera->IoCtrl(S_RGA_LINE_INFO, static_cast<void *>(&line)) == -EINVAL);
  line.y = 0;
  CHECK(!camera->IoCtrl(S_RGA_LINE_INFO, static_cast<void *>(&line)));
  for (int pass = 0; pass < 2; ++pass) {
    frame = camera->Read();
    CHECK(frame && frame->GetFD() == capture_fd && frame->GetValidSize() == used);
    CHECK(frame->GetUSTimeStamp() == 2000031);
    frame->BeginCPUAccess(false);
    auto *p = static_cast<unsigned char *>(frame->GetPtr());
    for (unsigned y = 0; y < height; ++y)
      for (unsigned x = 0; x < width; ++x) {
        bool white = !pass && y < 32 && (x < 32 || (x >= 64 && x < 96));
        for (int c = 0; c < 3; ++c)
          CHECK(p[(width * y + x) * 3 + c] == (white ? 255 : 29));
      }
    memset(p, 29, used);
    frame->EndCPUAccess(false);
    frame.reset();
    osd.enable = line.enable = 0;
    CHECK(!camera->IoCtrl(S_RGA_OSD_INFO, static_cast<void *>(&osd)));
    CHECK(!camera->IoCtrl(S_RGA_LINE_INFO, static_cast<void *>(&line)));
  }
  camera.reset();
  CHECK(!maps && !opens);
  puts("PASS simulated capture, real DMA and RGA, two RGB frames");
}
#endif

void Jpeg() {
  compressed = true;
  used = 307;
  auto camera = Create();
  CHECK(camera);
  auto packet = camera->Read();
  CHECK(packet && packet->GetType() == Type::Video);
  CHECK(packet->GetValidSize() == used);
  camera.reset();
  packet.reset();
  CHECK(!maps && !opens);
  CHECK(!RK_MPI_SYS_Init());
  VI_CHN_ATTR_S attr = {"test", width, height, IMAGE_TYPE_JPEG, 2,
                        VI_CHN_BUF_TYPE_MMAP, VI_WORK_MODE_NORMAL};
  CHECK(!RK_MPI_VI_SetChnAttr(0, 0, &attr));
  CHECK(!RK_MPI_VI_EnableChn(0, 0));
  CHECK(!RK_MPI_VI_StartStream(0, 0));
  auto mb = RK_MPI_SYS_GetMediaBuffer(RK_ID_VI, 0, 2000);
  CHECK(mb && RK_MPI_MB_GetSize(mb) == used);
  MB_IMAGE_INFO_S info = {};
  CHECK(RK_MPI_MB_GetImageInfo(mb, &info) == -RK_ERR_SYS_NOT_PERM);
  CHECK(!RK_MPI_VI_DisableChn(0, 0));
  CHECK(!RK_MPI_MB_ReleaseBuffer(mb));
  CHECK(!maps && !opens);
}
} // namespace

namespace easymedia {
bool SetV4L2IoFunction(v4l2_io *io, bool) {
  io->open_f = Open;
  io->close_f = Close;
  io->ioctl_f = Control;
  io->mmap_f = Map;
  io->munmap_f = Unmap;
  return true;
}
} // namespace easymedia

int main(int argc, char **argv) {
#ifdef RKMEDIA_RKRGA_ENABLED
  if (argc == 2 && !strcmp(argv[1], "--device")) {
    Overlay();
    return 0;
  }
#else
  (void)argv;
#endif
  CHECK(argc == 1);
  Capture();
  InvalidInputs();
  Planes();
  Stop();
  Output();
  Jpeg();
}
