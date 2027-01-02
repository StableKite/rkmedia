# Selecting RGA for a frame

The optional software provider is the external CMake package `RgaEmulator`.
The SDK must export `RgaEmulator::rga_emulator` and provide
`rga_emulator.h` with both the check and conversion functions. Use one SDK
built for the target ABI. A minimal, device-independent build is

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DRKMEDIA_FULL_BUILD=OFF -DRKMEDIA_BUILD_TESTS=ON \
  -DRKMEDIA_RGA_EMULATOR=ON -DCMAKE_PREFIX_PATH="$RGA_EMULATOR_PREFIX"
cmake --build build --target rkmedia_test_rga_route
ctest --test-dir build -R '^rga_route$' -V
```

On Windows use the same options from an x64 developer prompt with the
native SDK prefix. For a combined Linux build add `-DRKRGA=ON` and point
`PKG_CONFIG_PATH` at the matching librga installation. On a device with
RGA and DMA-BUF support add `-DRKMEDIA_HARDWARE_TESTS=ON` so the test
expects hardware. For installed static libraries also add the emulator
SDK library directory to the link search path. The default configuration
keeps the existing RGA dependency settings and leaves the emulator off.

## API

Include `<easymedia/rga_filter.h>`. Allocate two separate ImageBuffers
with valid sizes and stable backing storage. The following example uses
128 × 64 NV12 as input and `PIX_FMT_ABGR8888` as output. In memory the
latter stores the bytes R, G, B, A. ImageInfo strides are in pixels.
The filter translates strides into bytes when calling the emulator.

```cpp
easymedia::RgaFilter filter("rect=(0,0,128,64)->(0,0,128,64)\n");
easymedia::RgaBackend planned, actual;
int status = filter.Check(input, output, planned);
if (!status)
  status = filter.ProcessWithBackend(input, output, actual);
```

`Check` leaves the buffers and any pending luma request intact. It reports
a snapshot. A subsequent call can see a different configuration or device.
`ProcessWithBackend` repeats selection and reports the implementation
used by that call. The original `Process` and `rga_blit` use the same
dispatch logic. The public class layout and virtual methods are unchanged.

* `Unselected` (0) means no implementation was selected. Bad buffer
  geometry, insufficient storage and overlap in the conversion path give
  `-EINVAL`. An unsupported software operation gives `-ENOTSUP`.
* `Hardware` (1) keeps device processing on supported operations. Combined
  builds check device presence and use IM2D capability validation for the
  full-frame conversion when available. Other hardware operations retain
  their existing device-side validation. A driver execution error returns
  to the caller with the actual backend still set to hardware.
* `Emulator` (2) requires either an absent device, a build without librga
  or a preflight result indicating unsupported hardware conversion. The
  provider must then accept the operation. Failed DMA synchronization
  returns `-EIO`. Discard output following any execution error.

The current provider converts full even-sized frames in either direction
between NV12 and RGBA8888 using limited-range BT.601 and the RGA3_0 model.
Row padding is supported. NV12 chroma starts immediately after the visible
luma rows. Cropping, scaling, rotation, mirroring, luma measurement and
drawing still require hardware. CPU conversion requires mapped memory.
On hosts without RGA the RGA flow can allocate ordinary output memory
with or without a pool. Code requiring a DMA-BUF should check the returned
file descriptor.

[The executable test](../tests/rga_route.cc) checks both directions, PTS,
reused output, invalid stride, dispatch failures and the RK_MPI_RGA path.
The test uses Y=81, Cb=90, Cr=240 and verifies all 8192 output pixels.

## Calling with ordinary memory

`<easymedia/rga_frame.h>` exposes `CheckRgaFrame` and `ProcessRgaFrame`.
Both call the filter on non-owning views of the supplied buffers. They use
byte strides and require disjoint storage that stays valid during the call.
For example, given 12,288 bytes of NV12 in `input` and 32,768 writable
bytes in `output`, the following calls select and convert the frame.

```cpp
using namespace easymedia;
RgaFrameResult result = {};
int status = CheckRgaFrame(input, 12288, output, 32768, 128, 64, 128, 512,
                           RGA_NV12_TO_RGBA8888, pts, result);
if (!status)
  status = ProcessRgaFrame(input, 12288, output, 32768, 128, 64, 128, 512,
                            RGA_NV12_TO_RGBA8888, pts, result);
```

For reverse conversion use `RGA_RGBA8888_TO_NV12`, swapping the strides and
buffer roles. The RGBA stride must be a multiple of four. `required` covers
every output row including padding. `bytes` counts visible bytes written by
a successful Process. It is zero on Check and on failure. For example, an
RGBA output stride of 544 needs 34,816 bytes for this image and contains
32,768 bytes of visible pixels. Null output and zero capacity return
`-ENOSPC` with the required capacity for a valid input. A build with
neither provider returns `-ENOSYS`.

Build and run `rkmedia_test_rga_frame` for direct checks. Pass `--device`
on the hardware test system. To exercise both software providers in one
library, add `-DRKMPP=ON -DRKMPP_DECODER=ON -DBUILD_SHARED_LIBS=ON`,
make the MPP SDK available through pkg-config and pass
`--jpeg path/to/royalblue.jpg`. Use a 128 × 96 baseline 4:2:0 JPEG of a
solid royal blue frame. This case requires an MPP build with FULL VPU
and backend reporting. It checks both backend identifiers, the PTS,
the byte counts and every output pixel.
