// Synchronous, non-owning RGA frame conversion.
#ifndef EASYMEDIA_RGA_FRAME_H_
#define EASYMEDIA_RGA_FRAME_H_

#include "easymedia_export.h"
#include <stddef.h>
#include <stdint.h>

namespace easymedia {

enum RgaFrameDirection : uint32_t {
  RGA_NV12_TO_RGBA8888 = 0,
  RGA_RGBA8888_TO_NV12 = 1
};

struct RgaFrameResult {
  uint32_t backend; // RgaBackend: 0 unselected, 1 hardware, 2 emulator
  int64_t pts;
  size_t bytes;    // Visible payload on success, zero for Check or failure
  size_t required; // Output capacity including all row padding
  int error;
};

// Full raster, limited-range BT.601. Dimensions must be positive and even.
// Both strides are bytes. NV12 chroma follows height luma rows with the same
// stride. RGBA pixels are four bytes in R,G,B,A order, including in memory
// on little-endian hosts. Supply disjoint live input, output and result
// storage for the duration of the call. Neither pointer is retained.
// Check validates without writing pixels. Process selects again and reports
// the backend actually used, including on execution failure. Both return
// zero or a negative errno also stored in result.error. Invalid parameters
// and insufficient output (-ENOSPC) leave the destination unchanged.
_API int CheckRgaFrame(const void *input, size_t length, void *output,
                       size_t capacity, uint32_t width, uint32_t height,
                       size_t input_stride, size_t output_stride,
                       uint32_t direction, int64_t pts, RgaFrameResult &result);
_API int ProcessRgaFrame(const void *input, size_t length, void *output,
                         size_t capacity, uint32_t width, uint32_t height,
                         size_t input_stride, size_t output_stride,
                         uint32_t direction, int64_t pts, RgaFrameResult &result);

} // namespace easymedia
#endif
