#include "buffer.h"
#include "check.h"
#include "stream.h"
#ifdef TEST_FILE_FLOW
#include "flow.h"
#endif

#include <climits>
#include <cstring>
#include <future>
#ifdef _WIN32
#include <filesystem>
#include <process.h>
#else
#include <dirent.h>
#include <unistd.h>
#endif

using namespace easymedia;

static std::shared_ptr<Stream> Open(bool writing, const std::string &path,
                                    const char *mode) {
  const auto params = "path=" + path + "\nmode=" + mode + "\n";
  return REFLECTOR(Stream)::Create<Stream>(
      writing ? "file_write_stream" : "file_read_stream", params.c_str());
}

static void Files(const std::string &path) {
  const auto renamed = path + ".tmp";
  const auto &ops = Stream::c_operations;
  auto writer = Open(true, renamed, "w+");
  CHECK(writer && writer->Writeable() && !writer->Readable());
  CHECK(ops.write("abcd", 2, 2, writer.get()) == 2);
  CHECK(!writer->ReName(renamed, path));
  CHECK(writer->Tell() == 4);
  CHECK(writer->WriteAndClose("efgh", 1, 4) == 0);
  CHECK(!writer->Writeable() && writer->Eof());
  CHECK(!Open(false, path, "w"));
  auto reader = Open(false, path, "re");
  CHECK(reader && reader->Readable() && !reader->Writeable());
  char buf[10] = {};
  CHECK(ops.read(buf, 1, sizeof(buf), reader.get()) == 8);
  CHECK(reader->Eof() && !memcmp(buf, "abcdefgh", 8));
  CHECK(!ops.seek(reader.get(), -3, SEEK_END));
  CHECK(!reader->Eof() && ops.tell(reader.get()) == 5);
  CHECK(reader->Read(buf, 1, 3) == 3 && !memcmp(buf, "fgh", 3));
  CHECK(ops.close(reader.get()) == 0 && !reader->Readable());
  CHECK(!ops.read(nullptr, 1, 0, nullptr));
  errno = 0;
  CHECK(ops.tell(nullptr) == -1 && errno == EINVAL);
  CHECK(!writer->NewStream(renamed));
  CHECK(writer->Write(nullptr, 1, 1) != 1);
  CHECK(writer->Write(buf, SIZE_MAX, 2) != 2);
  CHECK(!ops.close(writer.get()));
  CHECK(!remove(renamed.c_str()));

#ifndef _WIN32
  if (access("/dev/full", W_OK) == 0) {
    auto full = Open(true, "/dev/full", "w");
    CHECK(full && full->WriteAndClose("x", 1, 1) == SIZE_MAX);
    CHECK(!full->Writeable());
  }
#endif
}

static void Images(const std::string &path) {
  std::vector<uint8_t> data(8192);
  for (size_t i = 0; i < data.size(); ++i)
    data[i] = i % 251;
  auto writer = Open(true, path, "w");
  CHECK(writer && !writer->WriteAndClose(data.data(), 1, data.size()));
  auto reader = Open(false, path, "r");
  CHECK(reader);
  for (int i = 0; i < PIX_FMT_NB; ++i) {
    const auto fmt = static_cast<PixelFormat>(i);
    for (int stride : {8, 16}) {
      ImageInfo info = {fmt, 8, 4, stride, stride / 2};
      const auto bytes = CalPixFmtSize(info);
      std::vector<uint8_t> out(bytes + 8, 0xff);
      CHECK(!reader->Seek(0, SEEK_SET) && reader->ReadImage(out.data(), info));
      CHECK(reader->Tell() == CalPixFmtSize(fmt, 8, 4));
      for (size_t n = bytes; n < out.size(); ++n)
        CHECK(out[n] == 0xff);
      if (stride == 8 || fmt == PIX_FMT_FBC0 || fmt == PIX_FMT_FBC2)
        CHECK(!memcmp(out.data(), data.data(), bytes));
      else if (fmt == PIX_FMT_NV12 || fmt == PIX_FMT_NV21) {
        CHECK(out[16] == 8 && out[128] == 32 && out[144] == 40);
      } else if (fmt == PIX_FMT_YUV420P) {
        CHECK(out[128] == 32 && out[136] == 36 && out[160] == 40);
      } else if (fmt == PIX_FMT_RGB888) {
        CHECK(out[48] == 24);
      }
    }
  }
  CHECK(!reader->Seek(0, SEEK_SET));
  CHECK(!reader->ReadImage(nullptr, {PIX_FMT_NV12, 4, 4, 4, 4}));
  CHECK(!reader->ReadImage(data.data(), {PIX_FMT_NV12, 6, 4, 4, 4}));
  CHECK(!reader->ReadImage(data.data(),
                           {PIX_FMT_RGB888, INT_MAX, 2, INT_MAX, 2}));
  CHECK(!reader->Tell());
  CHECK(!reader->Seek(-5, SEEK_END));
  CHECK(!reader->ReadImage(data.data(), {PIX_FMT_NV12, 4, 4, 4, 4}));
  CHECK(reader->Eof());
}

#ifdef TEST_FILE_FLOW
static void WriteFlow(const std::string &dir, bool single) {
  const auto params = single ? "path=" + dir +
                                   "\nmode=w\nsave_mode=single_frame\n"
                                   "file_prefix=out\nfile_suffix=.bin\n"
                             : "path=" + dir + "/out.bin\nmode=w\n";
  auto sink = REFLECTOR(Flow)::Create<Flow>("file_write_flow", params.c_str());
  CHECK(sink);
  for (int i = 0; i < 2; ++i) {
    auto done = std::make_shared<std::promise<void>>();
    auto finished = done->get_future();
    auto storage = MediaBuffer::Alloc2(4);
    CHECK(storage.GetPtr());
    memcpy(storage.GetPtr(), "test", 4);
    storage.SetValidSize(4);
    std::shared_ptr<MediaBuffer> mb(new MediaBuffer(storage),
                                    [done](MediaBuffer *p) {
                                      delete p;
                                      done->set_value();
                                    });
    sink->SendInput(mb, 0);
    mb.reset();
    CHECK(finished.wait_for(std::chrono::seconds(5)) ==
          std::future_status::ready);
  }
  sink.reset();
  std::vector<std::string> names;
#ifdef _WIN32
  for (const auto &entry : std::filesystem::directory_iterator(dir))
    if (entry.path().filename().string().find("out") == 0)
      names.emplace_back(entry.path().string());
#else
  DIR *files = opendir(dir.c_str());
  CHECK(files);
  while (auto entry = readdir(files))
    if (!strncmp(entry->d_name, "out", 3))
      names.emplace_back(dir + "/" + entry->d_name);
  closedir(files);
#endif
  CHECK(names.size() == (single ? 2 : 1));
  for (const auto &name : names) {
    auto file = Open(false, name, "r");
    char data[10] = {};
    CHECK(file && file->Read(data, 1, sizeof(data)) == (single ? 4 : 8));
    CHECK(!strcmp(data, single ? "test" : "testtest"));
    file.reset();
    CHECK(!remove(name.c_str()));
  }
}

class Sink : public Flow {
public:
  Sink() {
    SlotMap map;
    map.thread_model = Model::SYNC;
    map.input_slots = {0};
    map.process = [](Flow *flow, MediaBufferVector &buffers) {
      auto self = static_cast<Sink *>(flow);
      CHECK(buffers.size() == 1 && buffers[0]);
      const auto size = buffers[0]->GetValidSize();
      CHECK(size > 0 && size <= buffers[0]->GetSize());
      self->sizes.push_back(size);
      return true;
    };
    CHECK(InstallSlotMap(map, "file-sink", 0));
  }
  std::vector<size_t> sizes;
};

static std::shared_ptr<Flow> Source(const std::string &path,
                                    const std::string &options) {
  const auto params = "path=" + path + "\nmode=r\n" + options + "\n";
  return REFLECTOR(Flow)::Create<Flow>("file_read_flow", params.c_str());
}

static void ReadFlow(const std::string &path, const std::string &options,
                     const std::vector<size_t> &expected) {
  auto source = Source(path, options);
  auto sink = std::make_shared<Sink>();
  CHECK(source);
  source->RegisterEventHandler(source,
                               [](std::shared_ptr<Flow>, bool &) { return 0; });
  CHECK(source->AddDownFlow(sink, 0, 0));
  MessagePtr msg;
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!(msg = source->GetEventMessage())) {
    CHECK(std::chrono::steady_clock::now() < end);
    std::this_thread::yield();
  }
  CHECK(msg->GetEventParam()->GetId() == MSG_FLOW_EVENT_INFO_EOS);
  CHECK(sink->sizes == expected);
  source->RemoveDownFlow(sink);
  source->UnRegisterEventHandler();
}

static void Flows(const std::string &path) {
  ReadFlow(path, "size_pertime=4\nloop_time=1", {4, 4, 4, 4});
  ReadFlow(path, "size_pertime=3", {3, 3, 2});
  ReadFlow(path, "size_pertime=8\nframerate=30000/1001", {8});
  const auto image = to_param_string(ImageInfo{PIX_FMT_RGB332, 4, 2, 48, 32});
  ReadFlow(path, image, {48 * 32});
  CHECK(!Source(path, "size_pertime=0"));
  CHECK(!Source(path, "size_pertime=-1"));
  CHECK(!Source(path, "size_pertime=bad"));
  CHECK(!Source(path, "size_pertime=10\nframerate=30/0"));
  CHECK(!Source(path, "size_pertime=10\nloop_time=1z"));
  CHECK(!Source(path, image + "width=1234567890123456789\n"));
  auto empty = Open(true, path, "w");
  CHECK(empty && !Stream::c_operations.close(empty.get()));
  ReadFlow(path, "size_pertime=4\nloop_time=2147483647", {});
}
#endif

int main() {
#ifdef _WIN32
  const auto dir = "rkmedia-files-" + std::to_string(_getpid());
  CHECK(std::filesystem::create_directory(dir));
#else
  char dir[] = "/tmp/rkmedia-files-XXXXXX";
  CHECK(mkdtemp(dir));
#endif
  const std::string path = std::string(dir) + "/frames";
  Files(path);
#ifdef TEST_FILE_FLOW
  Flows(path);
  WriteFlow(dir, false);
  WriteFlow(dir, true);
#endif
  Images(path);
  CHECK(!remove(path.c_str()));
#ifdef _WIN32
  CHECK(std::filesystem::remove(dir));
#else
  CHECK(!rmdir(dir));
#endif
}
