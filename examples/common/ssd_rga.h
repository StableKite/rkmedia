// RGA preprocessing for the SSD Inception v2 example.
#ifndef RKMEDIA_EXAMPLES_SSD_RGA_H
#define RKMEDIA_EXAMPLES_SSD_RGA_H

#include <rga/im2d.h>
#include <rga/rga.h>
#include <stdio.h>
#include <string.h>

#define MODEL_INPUT_SIZE 300
#define MODEL_INPUT_BYTES (MODEL_INPUT_SIZE * MODEL_INPUT_SIZE * 3)
#define MODEL_STRIDE ((MODEL_INPUT_SIZE + 15) & ~15)
#define MODEL_BUFFER_BYTES (MODEL_STRIDE * MODEL_INPUT_SIZE * 3)

static void pack_tensor(unsigned char *rgb) {
  for (int row = 1; row < MODEL_INPUT_SIZE; ++row)
    memmove(rgb + row * MODEL_INPUT_SIZE * 3, rgb + row * MODEL_STRIDE * 3,
            MODEL_INPUT_SIZE * 3);
}

// The caller provides MODEL_BUFFER_BYTES bytes. RGA needs aligned rows.
// RKNN takes the first MODEL_INPUT_BYTES bytes as a packed NHWC tensor.
static int ssd_preprocess(int fd, void *address, int width, int height,
                          int stride, int rows, unsigned char *rgb, int bgr) {
  if ((!address && fd < 0) || !rgb || width <= 0 || height <= 0 ||
      stride < width || rows < height || ((width | height | stride | rows) & 1))
    return -1;

  rga_buffer_t src;
  if (fd >= 0)
    src =
        wrapbuffer_fd(fd, width, height, RK_FORMAT_YCbCr_420_SP, stride, rows);
  else
    src = wrapbuffer_virtualaddr(address, width, height, RK_FORMAT_YCbCr_420_SP,
                                 stride, rows);
  int format = bgr ? RK_FORMAT_BGR_888 : RK_FORMAT_RGB_888;
  rga_buffer_t dst =
      wrapbuffer_virtualaddr(rgb, MODEL_INPUT_SIZE, MODEL_INPUT_SIZE, format,
                             MODEL_STRIDE, MODEL_INPUT_SIZE);
  rga_buffer_t pat = {0};
  im_rect area = {0, 0, width, height};
  im_rect target = {0, 0, MODEL_INPUT_SIZE, MODEL_INPUT_SIZE};
  im_rect empty = {0};
  IM_STATUS status = improcess(src, dst, pat, area, target, empty, 0);
  if (status != IM_STATUS_SUCCESS) {
    fprintf(stderr, "RGA preprocessing failed: %s\n", imStrError(status));
    return -1;
  }
  pack_tensor(rgb);
  return 0;
}

#endif
