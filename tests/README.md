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
Rebuild C++ programs using `BufferPool` or `RgaFilter` against the new headers
because the private layouts changed. The public C headers are unchanged.
