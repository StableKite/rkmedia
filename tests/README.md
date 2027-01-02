# RKMedia regression tests

Use a fresh build directory per profile. The test targets are opt-in. The normal
full SDK dependency checks remain enabled unless explicitly disabled.

## Windows x64 core

From a Visual Studio x64 developer prompt with CMake and Ninja, run

```powershell
cmake -S . -B build/win -G Ninja -DRKMEDIA_FULL_BUILD=OFF -DRKMEDIA_BUILD_TESTS=ON -DBUILD_SHARED_LIBS=ON -DRKMEDIA_ENABLE_LTO=OFF
cmake --build build/win -j4
$env:PATH = "$PWD/build/win/src;$env:PATH"
ctest --test-dir build/win --output-on-failure
cmake --install build/win --prefix "$PWD/build/sdk"
```

Use C++17 and the same MSVC runtime, architecture and iterator debug level
as the DLL. Define `EASYMEDIA_USE_DLL`, include `sdk/include/easymedia`,
link `sdk/lib/easymedia.lib` and deploy `sdk/bin/easymedia.dll`.
The existing C++ interface contains STL members. The MSVC DLL and its
in-tree clients use `/wd4251` for this layout. No other warning is disabled.
For a static
build use a fresh directory, set `BUILD_SHARED_LIBS=OFF`, omit the DLL
definition and use `/WHOLEARCHIVE:easymedia.lib` to keep static factories.
The core profile includes the C API, buffers, flows, file streams and
configuration. Hardware integration and external codecs need their SDKs.
Without an MPP decoder, `DecodeJpegToNv12` reports `-ENOSYS`.
Windows checks an explicitly selected `RKMEDIA_LOG_FILE` on log level reads
at most ten times per second. It leaves the file intact. No worker runs
when the DLL is unloaded.

For the FFmpeg profile make the development package visible to pkg-config,
add its DLLs to `PATH` and configure with `-DFFMPEG=ON`. The test encoder is
selected with `$env:RKMEDIA_TEST_H264_ENCODER = "h264_mf"` for builds that
provide Media Foundation. Set it before running CTest. The optional
`-DRKMEDIA_MUXER_INTEGRATION_TESTS=ON` also needs Python, ffprobe and an
ffmpeg executable with libx264 and libx265 for generating test inputs.
These FFmpeg tests do not require a Rockchip SDK.

## Linux host

```sh
cmake -S . -B build/core -DRKMEDIA_FULL_BUILD=OFF -DRKMEDIA_BUILD_TESTS=ON
cmake --build build/core -j4
ctest --test-dir build/core --output-on-failure
```

The core tests cover pixel formats, buffer sizes and metadata, C channel
validation, pool exhaustion, copies held past pool shutdown, and eight concurrent
workers sharing four buffers. Checks remain active in Release builds.

`buffer_extra` exercises concurrent pool shutdown, capture lifetime,
independent metadata on zero-copy views and error reporting for DMA sync.
The C API shares pixel or sample storage across views. Each handle controls
its own size and timestamp. Release every handle exactly once. Closing a
pool wakes blocked getters and preserves storage for existing views.
Build with `-DTIMESTAMP_DEBUG=ON` to exercise the timestamp recorder.

`flow` covers input order, per-slot cache and hold settings, duplicate
rejection, and adding sparse routes during initialization with a running
timer. Install maps serially before sending frames. `link_flow` exercises
video, audio, image and model-result callbacks, including simultaneous
handler replacement. The model tests use synthetic metadata and require
no NPU. The caller owns callback contexts and must keep them alive until
all callbacks have returned. Each model result array lasts for one call.

`reflector` exercises concurrent factory registration, type matching,
reentrant lookup during construction and ownership of encoder parameters.
Registered factories must remain alive while the registry is used.
The byte copy of a `ParameterBuffer` preserves embedded pointer values.
For pointer-bearing requests, pass the original shared owner to the queue.

With Flow enabled, `encoder_config` checks video parameters and the results
of control requests. It uses a test flow that deliberately rejects requests
so callers can verify that the error is propagated. A successful request
means the flow accepted it. Hardware can still reject the setting later.
Static builds also parse fractional rates on six threads with separate and
shared input maps, check that absent keys stay absent, and verify the crop
rectangle after serialization. The generic parser accepts positive rational
frame rates, including 30000/1001. Codec and SoC limits still apply. The test
of the default bitrate for 3840×2160 at 120 fps checks only the arithmetic.

In static builds, `video_flow` uses a probe encoder to verify ROI requests,
invalid setup, and configuration dumps during encoding. It checks the
50-request limit, replacement of OSD updates per region and reentrant
destruction of a queued owner. With the detection
test headers and the vendor motion library disabled, it also exercises the
motion adapter with a test algorithm. The public motion helper retains the
detector until detachment and completion of outstanding requests. A null
detector requests default rate control. Direct callers of Control that
supply a raw pointer must keep it alive themselves. The test checks that
the pixel address is shared and the original frame metadata is unchanged.
The MPP adapter consumes only tagged results produced by the motion flow.
Arbitrary related pointers, including pool leases and upstream images, are
ignored. Use the motion helper instead of writing to slot zero directly.

For static Linux builds with both MPP codecs, enable
`-DRKMEDIA_MPP_ADAPTER_TESTS=ON` to run `mpp_adapter`. The test uses linker
wrappers for MPP context and buffer group operations. It checks cleanup on
initialization failure, decoder parameters, packet length, timestamps, retry
and EOF with the SDK's real packet implementation. It can run under QEMU.
The separate hardware test exercises actual encoding and decoding.

`video_decode` uses libx264 to encode 12 distinct H.264 frames and checks
presentation order, packet timestamps, parser retries, end of stream with and
without data, and byte-sized fragments. Missing libx264 is reported as a skip.
The decoder leaves the input buffer intact. After -EAGAIN, fetch pending
images and retry with the same input. A synchronous flow now forwards all
frames emitted in one call to downstream consumers. Flow intervals accept
decimal rates and positive fractions such as 30000/1001.

For an FFmpeg round trip, use `video_enc` with `name=ffmpeg_vid` and
`video_dec` with `split_mode=0`. The encoder supports synchronous operation
and a blocking queue by default. Delayed packets are emitted when an empty
buffer or the final image marked EOF arrives. The direct `Process` interface
can return an empty buffer while waiting for more frames. Continue calling
it with null input to drain until EOF. `SendInput` and `FetchOutput` also
support draining, including a retry after `-EAGAIN`. A successful reconfiguration
starts a new stream. Drain the previous one first to retain its packets.

`ffmpeg` checks padded input, repeated configuration, JPEG and MJPEG,
including equal timestamps. `video_decode` compares all 12 decoded frames
and presentation times in synchronous and queued H.264 pipelines. Set
`RKMEDIA_TEST_H264_ENCODER=h264_rkmpp` to replace libx264 on a Rockchip
FFmpeg build. Set `RKMEDIA_TEST_HEVC_ENCODER=libx265` or `hevc_rkmpp`
to exercise the additional HEVC encode and decode path.

The same test decodes independent HEVC and JPEG packets in alternating
96×48 and 128×80 resolutions, including MJPEG. It compares luma, chroma,
dimensions and timestamps through the C++ and C interfaces. It covers
the last legal VDEC channel, frame and stream modes, queue depth, frame
rate reduction and stopping and resuming reception. The depth limits
outstanding handles, including queued packets. Lowering it preserves packets
already accepted. A depth of zero suspends new reservations. Monitor the
encoder descriptor with poll and dequeue with RK_MPI_SYS_GetMediaBuffer.
Stopping reception clears the pending notification and queued packets.

With Ogg and Vorbis development libraries installed, add
`-DOGG=ON -DOGGVORBIS=ON -DOGGVORBIS_MUXER=ON -DOGGVORBIS_DEMUXER=ON`
and enable `VORBIS_ENCODER` and `OGG_MUXER`. The `ogg` test encodes
synthetic mono and stereo PCM, compares returned pages with stream and
callback output, and decodes seekable and forward-only input. It measures
sample counts and signal error and tests short writes, malformed headers,
and the final packet containing both audio and the end marker.

The `annexb` test covers mixed three- and four-byte prefixes, parameter sets,
truncated units and H.264 and HEVC random-access frames. The combined getters
return a contiguous view of the original bytes. Keep the input buffer alive.
Static builds also check that updating codec extradata preserves existing views.

With `FFMPEG=ON` and `MUXER=ON`, `muxer` checks stream setup, rejection of
invalid parameters, short writes and finalization. Use a single microsecond
clock across tracks. Early versions reset each track to zero and discarded
the initial audio/video offset. A null input or an EOF buffer finalizes the
whole file. Check the return value, including on the final call. An output
error invalidates that muxer. Create a new instance before retrying.
Register callbacks before the header and return the full byte count on success.

For a native build, enable `RKMEDIA_MUXER_INTEGRATION_TESTS=ON` to run
`muxer_files`. This requires Python 3, ffprobe and an ffmpeg executable with
lavfi, libx264, libx265 and AAC. The test generates a synthetic frame and
silence locally. It checks MP4 and MPEG-TS via files and callbacks, decodes
the results, compares pixel and sample data, and verifies frame timing at
30000/1001 fps with a 100 ms audio delay. The FFmpeg libraries for RKMedia
are selected using pkg-config. Use a fresh build directory per SDK.

The `audio_c` and `audio_flow` tests use FFmpeg with `FLOW`, `ENCODER`
and `DECODER` enabled. They cover G.711 A-law and μ-law, timestamps,
pollable output, failed channel creation followed by retry, buffer pools and
short AAC input. Invalid destroy calls return a negative channel error.
Duplicate creation returns the matching AENC or ADEC busy code. The channel
stays available after a rejected configuration.

The `ffmpeg` test also requires `FILTER`. AAC timestamps include encoder
priming. At 48 kHz the first native AAC packet precedes the first input
timestamp by about 21.33 ms. The decoder accepts ADTS input with or without
padding. Direct decoder calls advance the input view when part of a buffer
was consumed. On `-EAGAIN`, drain output and retry the same input without
altering it. The asynchronous decoder uses its own view so other consumers
retain the original position and length.

On Linux, `logging` checks live level changes, concurrent API access and
descriptor cleanup. `LOG_INIT` starts at most one monitor per process.
`LOG_DEINIT` wakes and joins it. The default control file is `/tmp/loglevel`.
Set `RKMEDIA_LOG_FILE` before initialization to select a dedicated control
file. Its contents are replaced at startup. The logging test uses a new
temporary file. Tests starting channels use separate files in the build
directory. A command such as `vmix=3` takes effect when the writer closes
the file. Use the log API or macros for concurrent access. Existing client
binaries that read the exported array directly need rebuilding to use the
atomic reads in the updated macros.

Set `ALSA_CAPTURE` and `ALSA_PLAYBACK` to
`ON` to exercise capture, playback and queue shutdown through an isolated
ALSA null PCM. The test-specific configuration only applies to the CTest
process. It does not configure a system mixer or exercise a physical codec.
The `alsa` test also works with either direction enabled alone. Static Linux
builds wrap the four PCM transfer functions to check short transfers,
interrupted calls, channel order and zero progress. The normal null PCM
checks run in both static and shared builds. Playback via
`Stream::Write(shared_ptr<MediaBuffer>)` now returns true on success and false
on invalid or incomplete writes. A failed mixer query preserves its output
argument. Raw stream I/O reports only whole elements transferred.
In static Linux builds with both directions and Flow enabled, `alsa_mixer`
uses the ALSA external control API to present a mono microphone and stereo
playback control to the real mixer code. It tests volume scaling, round trips
and failed writes without opening a physical card.

To check the VQE adapter on a host, enable ALSA and pass
`-DRKMEDIA_RKAP_TEST_INCLUDE_DIR=/path/to/rkap/headers`. The directory must
contain RKAP_3A.h, RKAP_ANR.h and RKAP_Common.h. The separate `vqe_adapter`
executable compiles the adapter against test doubles. It exercises frame
boundaries, mono data, microphone/reference order, error returns, concurrent
enable/disable and teardown. With `FILTER=ON` it covers the AEC and ANR
filter factories too. The test doubles are local to the test executable.
The `anr` hardware test requires `RKMEDIA_HARDWARE_TESTS=ON`, `ANR=ON`,
`FILTER=ON` and the real Rockchip libraries.

With `AUDIO_ALGORITHM=ON`, capture and playback use the configured RKAP
frame size. Zero selects 20 ms. Invalid frame lengths or a work rate that
differs from PCM are rejected on enable. Playback can buffer an incomplete
frame until the next write. Disabling VQE or closing a stream discards
that remainder. VQE operates on interleaved S16 PCM. The AEC filter also
supports planar S16 input and produces mono S16 buffers. Its factory keeps
accepting legacy requests with no output type key.

The flow tests cover all three full-queue policies, multiple producers,
clearing a queue during a blocked send, release callbacks that query the
queue, repeated connections and shutdown of a 60-second timer. CTest limits
the timer test to 30 seconds.

The `events` test covers payload ownership, notifications queued before
waiting, FIFO, LIFO and replacement of repeated IDs, callback removal from
inside a hook, and registration changes during delivery. An event hook owns
a reference to its Flow. Call `UnRegisterEventHandler()` before releasing the
last application reference to a waiting hook. Long-running legacy callbacks
must call `EventHookWait()` or `GetEventMessage()` on the registered source in
each iteration. Cancellation sets the callback's `bool &loop` there, on the
callback thread. A hook that only polls that reference cannot observe a stop
request safely. Hooks that return after one event need no polling loop.

The `files` test writes only to a private temporary directory and, when
available, the Linux error device `/dev/full`. It checks rename without
truncation, close errors, padded image reads, rational frame rates, EOF
with complete and partial blocks, empty input, and per-frame output files.
`ReName` keeps an open stream at its current position and leaves a closed
stream closed. File input rejects truncating modes. The reader sends an EOS
event without emitting a zero-byte buffer. Subsampled images require even
dimensions on the subsampled axes. Use `path` as a directory and `file_prefix`
as a basename for single-frame output.

### Motion, occlusion and channel events

The host test `detection_adapter` requires a static build with Flow, both
vendor detectors disabled and `RKMEDIA_DETECTION_TEST_INCLUDE_DIR` set to
the SDK include root containing `move_detect/` and `occlusion_detect/`.
It compiles the two detection flows into the test executable with local
test doubles. Tests cover invalid rectangles, initialization errors, rapid
updates, sensitivity, YUYV/UYVY, padded NV12, short buffers, a full list of
4096 motion results, timeouts and eviction. The test doubles do not assess
the algorithms themselves.

With the real SDK, `OCCLUSION_DETECTION=ON` enables `occlusion`.
`MOVE_DETECTION=ON` and `RKMEDIA_HARDWARE_TESTS=ON` enable `motion` on
Rockchip hardware. Both use a synthetic 640×480 grid followed by a uniform
frame and check C++ delivery, C channel registration, data and teardown.
These tests do not require a physical camera. The C test sends pooled
frames one at a time so that calibration frames cannot be dropped.

The C and C++ region limits are 4096 for motion and 10 for occlusion.
An initial count of zero is supported. A runtime replacement must contain
at least one valid region and is applied as a whole. Coordinates refer to
the image supplied to the detector. An initial sensitivity of zero keeps the
SDK default. Runtime values range from 1 to 100. Input with a contiguous
Y plane uses the original mapping. Padded and packed input uses a reusable
Y buffer. Motion metadata uses a CPU pointer. Legacy builds with MPP
`KEY_MV_LIST` still try a hardware allocation first.

The `mux_events` test opens and closes a video channel and calls back into
the API from the start notification. It does not encode frames or validate
container files. Event delivery snapshots the function and its handle.
Passing a null callback unregisters future notifications. Keep the user
handle alive until any in-flight call finishes. Closing a detector or muxer
from its own event callback returns the module's busy error.

With FFmpeg development libraries installed, add `-DFFMPEG=ON` in a fresh
directory to exercise the audio FIFO, resampling, AAC and padded NV12 video.
The H.264 part requires the FFmpeg libx264 encoder and prints a skip message
when it is unavailable. Use `ctest -V` to see test output.

For a GCC sanitizer build add these flags to the configure command.

```sh
-DCMAKE_BUILD_TYPE=Debug -DRKMEDIA_ENABLE_LTO=OFF \
-DCMAKE_C_FLAGS="-fsanitize=address,undefined" \
-DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-sanitize=vptr -fno-omit-frame-pointer -fno-sanitize-recover=all"
```

## RK3588 / RK3588S

On the target, with matching development libraries, drivers and device access,
run the following commands. For cross-compilation, set a toolchain file and
target library paths and run the resulting programs on the board.

```sh
cmake -S . -B build/rk3588 -DRKMEDIA_FULL_BUILD=OFF \
  -DRKMEDIA_TARGET_SOC=RK3588 -DRKMEDIA_BUILD_TESTS=ON \
  -DRKMEDIA_HARDWARE_TESTS=ON -DRKRGA=ON -DRKMPP=ON \
  -DRKMPP_ENCODER=ON -DRKMPP_ENCODER_OSD=ON -DRKMPP_DECODER=ON \
  -DV4L2_CAPTURE=ON -DV4L2_OUTPUT=ON -DDRM_DISPLAY=ON
cmake --build build/rk3588 -j4
ctest --test-dir build/rk3588 -N
ctest --test-dir build/rk3588 --output-on-failure
```

Check the test list. Hardware tests are registered only for enabled backends.

* `rga` requires libdrm and RGA. It compares DMA-backed NV12 and RGB888 frames,
  timestamps and the sum of a luma region while another thread submits frames.
* `mpp` uses the example encoder and decoder. It checks H.264, H.265 and JPEG
  with synthetic NV12 frames, output lengths, luma samples, and agreement between
  the two video decode modes. Run it manually with
  `sh tests/mpp.sh /path/to/rkmedia_test_mpp_enc /path/to/rkmedia_test_mpp_dec`.
  It needs a writable temporary directory and standard Linux or BusyBox tools.
* `rknn` additionally requires `-DRKNN=ON`, the Toolkit2 runtime and
  `-DRKMEDIA_MOBILENET_MODEL=/absolute/path/to/mobilenet_v1.rknn`. Use the
  RK3588 SDK MobileNet V1 model with a 224×224 RGB input. The test checks
  repeatability and response to input changes. The model is supplied separately.

Camera capture, display scanout and physical audio devices need separate tests.
The public C headers are unchanged.

## Compatibility with firefly

Use the same compiler, build type, standard library and feature flags for
both builds. Compile `abi.cc` with the original headers, link it with the
original shared library and run the same executable again with
`LD_LIBRARY_PATH` pointing to the candidate library. Compare the output
with the candidate's `rkmedia_test_abi`. For an RGA build define
`RKMEDIA_TEST_RGA_LAYOUT` and include the matching vendor headers.
The checks cover array stride, selected sizes, alignments and calls across
the library boundary. Compare the defined dynamic symbols separately with
`nm -D --defined-only`. These checks do not prove compatibility for every
class or build configuration.

* AI and AO now return negative channel errors consistently. AO setup
  reports AO errors for busy and unconfigured channels. Mixer and VQE
  failures propagate to the caller. Check for nonzero results before
  consuming any output.
* The channel owns a copy of the ALSA device name after configuration.
  Capture requires a positive sample count. Playback still supports an
  automatic sample count of zero.
* Queue clearing discards waiting inputs at the time of the call. It does
  not cancel a buffer already being processed. Disabling a flow wakes
  blocked producers and timer workers.
* Recompile clients that use inline Flow setters to pick up locking changes.
  Code compiled using the original inline definitions will keep those
  definitions even when linked with the updated library.

## RTSP examples and SSD input

The in-tree `rkmedia_runtime` CMake target retains the library's factory
registrars in static executables. Use it for new in-tree examples and tests.

The bundled `examples/librtsp/librtsp.a` is for 32-bit ARM. For other targets
provide an SDK library implementing `examples/librtsp/rtsp_demo.h`. Set
`-DRKMEDIA_RTSP_LIBRARY=/absolute/path/to/librtsp.a` to select a specific
build. The examples use `rtsp_new_demo`, available in the bundled library and
in the [external implementation used for the AArch64 tests](https://github.com/bxinquan/rtsp_demo/tree/73a1ea3875386c9849e6f6f295dd44c4565c8aa3).
This dependency serves the C examples. The Live555 module is separate.

The SSD example consumes two NV12 streams. The bundled RV1109/RV1126 model
targets those devices. On RK3588 supply a matching Toolkit2 model with
`-p`. The expected input is a packed 300×300×3 tensor. Outputs contain
1917×4 box coordinates and 1917×91 class scores in that order. The original
conversion produced BGR bytes. Use `--rgb` for models expecting RGB.
RGA converts and resizes in a single operation using an aligned destination.
Rows are then compacted in place for the model.

The host test `ssd_files` reads the supplied labels and priors and checks
missing and incomplete inputs. On a board with RGA and RKNN enabled,
`ssd_rga` checks all 90,000 output pixels for both channel orders using a
padded NV12 source, first via a virtual address and then via DMA-BUF.
Camera capture, inference with a board-specific SSD model and the complete
RTSP pipeline require separate integration tests.

## Video encoder channels

The static host test `venc_control` provides a recording codec in builds
without an MPP encoder. It uses the library's real C channels, encoder flow,
queue and readiness descriptor. It covers rate control, ROI by index, crop,
rotation, simultaneous attribute changes and callback teardown. The getters
report the last accepted settings. Hardware can still reject a queued change
when processing a later frame. Destroy a channel outside its own output
callback. Attempting to join its worker from that callback returns
`-RK_ERR_VENC_BUSY`.

With hardware tests, MPP, FFmpeg and flows enabled, `venc_mpp` sends DMA
images through the C API and checks the decoded output, timestamps and
keyframe requests. Run `ctest -R '^(mpp|venc_mpp|video_decode)$' -V`.
On a board with FFmpeg's Rockchip wrappers, set `RKMEDIA_TEST_H264_ENCODER`
to `h264_rkmpp` and `RKMEDIA_TEST_HEVC_ENCODER` to `hevc_rkmpp`. The latter
uses 320x240 with padded input. On the tested RK3588, 128x64 HEVC returned
a HAL error with both NV12 and planar YUV420 in standalone FFmpeg.

## Extended RGA run

Run `rkmedia_test_rga 86400 rga.csv` directly on Linux with a fresh log
path. Each cycle creates and destroys both channels in sequence, checks
64 DMA-backed frames, exercises luma queries, and holds a buffer across
channel destruction. The default CTest invocation runs one cycle.

The timed mode uses a monotonic clock and a 90-second watchdog per cycle.
The CSV records the first cycle, approximately one sample per minute and
the final cycle. Check the exit status, elapsed seconds, frame count, open
descriptors and resident memory. Redirect verbose console output to avoid
filling a RAM-backed filesystem. Keep the CSV outside the temporary directory
if a reboot would discard the evidence.

## MPP JPEG decoder with FULL VPU

Use MPP with the decoder backend query (tested at `15788b3c` with FULL VPU
`79ee3ea1`). Put that SDK's `rockchip_mpp.pc` on the pkg-config search path
and make both shared libraries available to the loader. On a host without
the JPEG block, generate a baseline 128×96 JPEG and an independent full-range
reference. FFmpeg is only used to build the fixture.

```sh
mkdir -p fixture
ffmpeg -nostdin -v error -f lavfi -i color=c=royalblue:size=128x96 -frames:v 1 -pix_fmt yuvj420p -c:v mjpeg -q:v 1 -threads 1 -y fixture/first.jpg
ffmpeg -nostdin -v error -i fixture/first.jpg -vf scale=in_range=full:out_range=full -pix_fmt nv12 -threads 1 -frames:v 1 -f rawvideo -y fixture/first.nv12
cmake -G Ninja -S . -B build-jpeg -DRKMEDIA_FULL_BUILD=OFF -DRKMEDIA_BUILD_TESTS=ON -DRKMPP=ON -DRKMPP_DECODER=ON -DRKMEDIA_FULLVPU_JPEG_DIR="$PWD/fixture"
cmake --build build-jpeg --target rkmedia_test_mpp_jpeg
ctest --test-dir build-jpeg -R '^mpp_jpeg$' --no-tests=error -V
```

Check for `MPP_DEC_GET_BACKEND=2` on both initialized contexts and a passing
test. The public C selector `VIDEO_DECODEC_HADRWARE` routes JPEG to MPP.
MPP selects the implementation. The software selector routes to FFmpeg.
RKMedia imports CPU memory only for backend 2. CPU frames have fd -1.
The test compares every NV12 byte, checks 64-bit PTS, EOS in the C++ path,
rejects a missing EOI marker and verifies decoding resumes on the next JPEG.
The C channel queues input asynchronously. Acceptance of a packet by
`RK_MPI_SYS_SendMediaBuffer` does not guarantee a decoded image.

For one synchronous call, include `easymedia/decoder.h`. Use
`easymedia::DecodeJpegToNv12(jpeg, length, pts, dst, capacity, result)` with
an `easymedia::JpegDecodeResult`. Pass the exact JPEG byte count through EOI.
The call reports negative errno on failure. A null destination with zero
capacity decodes the frame and returns `-ENOSPC` with the required byte count.
The function writes only visible rows, with no DMA padding. The first UV byte
is at offset `result.y_stride * result.height`. The two strides are in bytes.
Backend zero means that the SDK did not report a selection. Hardware is 1
and FULL VPU is 2. A build without the MPP decoder returns `-ENOSYS`.
On a Rockchip board use `rkmedia_test_mpp_jpeg fixture/first.jpg
fixture/first.nv12 --device` with the uniform FFmpeg fixture above.

## Channel connections and callbacks

With FFmpeg enabled, run
`ctest --test-dir build -R '^(flow|mux_bind|video_decode|venc_control)$' --output-on-failure`.
The tests cover duplicate connections, cycles, disconnecting an unrelated
pair, callback registration before binding and shutdown with a full input
queue. On a board with RGA, `rga_control` also checks that removing one
connection to VMIX leaves the second input working.

An output callback owns the delivered handle. Release it exactly once.
The callback can run synchronously inside a submission or on a worker.
Closing the same channel from its callback returns a busy error. For
RGA, AENC, ADEC, VENC and VDEC, submitting recursively to the same channel
also returns a busy error. Close the channel from another thread and allow
the callback to return. Closing waits for outstanding calls to finish.
Release a binding before destroying either endpoint.

## Installed MiniMedia and ThroughGuard

The optional MiniMedia library contains a subset of the factories. Link
each client with one provider. Check the static installation on Linux
using an empty build and installation directory, and repeat with
`-DBUILD_SHARED_LIBS=ON` in a separate build directory.

```sh
cmake -S . -B build-mini -G Ninja -DRKMEDIA_FULL_BUILD=OFF -DRKGUARD=ON -DCOMPILES_MINIMEDIA=ON -DRKMEDIA_BUILD_TESTS=ON -DBUILD_SHARED_LIBS=OFF -DCMAKE_INSTALL_LIBDIR=lib
cmake --build build-mini
ctest --test-dir build-mini -R '^guard$' --no-tests=error --output-on-failure
cmake --install build-mini --prefix "$PWD/build-mini/sdk"
export PKG_CONFIG_PATH="$PWD/build-mini/sdk/lib/pkgconfig"
export LD_LIBRARY_PATH="$PWD/build-mini/sdk/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
cc -std=c11 tests/c_api.c $(pkg-config --cflags --libs libminimedia) -o build-mini/test-c
c++ -std=c++11 -fno-rtti -DTEST_GUARD_FLOW tests/guard.cc $(pkg-config --cflags --libs libminimedia) -o build-mini/test-guard
build-mini/test-c
build-mini/test-guard
```

The guard test checks both direct processing and synchronous FilterFlow.
An integer passed by address with `S_ALLOW_THROUGH_COUNT` replaces the
remaining count. Zero or negative values stop forwarding. With eight
concurrent producers, exactly 257 of 4096 valid submissions must pass.
