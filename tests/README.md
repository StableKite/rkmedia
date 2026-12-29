# RKMedia regression tests

Use a fresh build directory per profile. The test targets are opt-in. The normal
full SDK dependency checks remain enabled unless explicitly disabled.

## Linux host

```sh
cmake -S . -B build/core -DRKMEDIA_FULL_BUILD=OFF -DRKMEDIA_BUILD_TESTS=ON
cmake --build build/core -j4
ctest --test-dir build/core --output-on-failure
```

The core tests cover pixel formats, buffer sizes and metadata, C channel
validation, pool exhaustion, copies held past pool shutdown, and eight concurrent
workers sharing four buffers. Checks remain active in Release builds.

Set `ALSA_CAPTURE` and `ALSA_PLAYBACK` to
`ON` to exercise capture, playback and queue shutdown through an isolated
ALSA null PCM. The test-specific configuration only applies to the CTest
process. It does not configure a system mixer or exercise a physical codec.

The flow tests cover all three full-queue policies, multiple producers,
clearing a queue during a blocked send, release callbacks that query the
queue, repeated connections and shutdown of a 60-second timer. CTest limits
the timer test to 30 seconds.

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
