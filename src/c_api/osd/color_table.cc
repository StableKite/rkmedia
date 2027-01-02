// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "color_table.h"
#include <algorithm>
#include <cstdlib>

RK_S32 color_tbl_argb_to_avuy(const RK_U32 *pu32RgbaTbl, RK_U32 *pu32AvuyTbl) {
  if (!pu32RgbaTbl || !pu32AvuyTbl)
    return -1;
  unsigned char r, g, b, a;
  unsigned char y, u, v, alpha;

  for (int i = 0; i < PALETTE_TABLE_LEN; i++) {
    a = (pu32RgbaTbl[i] & 0xFF000000) >> 24;
    r = (pu32RgbaTbl[i] & 0x00FF0000) >> 16;
    g = (pu32RgbaTbl[i] & 0x0000FF00) >> 8;
    b = (pu32RgbaTbl[i] & 0x000000FF);

    // BT601
    y = static_cast<unsigned char>(16 + 0.257 * r + 0.504 * g + 0.098 * b);
    u = static_cast<unsigned char>(128 - 0.148 * r - 0.291 * g + 0.439 * b);
    v = static_cast<unsigned char>(128 + 0.439 * r - 0.368 * g - 0.071 * b);
    alpha = a;

    pu32AvuyTbl[i] = (RK_U32(alpha) << 24) | (v << 16) | (u << 8) | y;
    // printf("ARGB:0x%02x%02x%02x%02x --> AVUY:0x%02x%02x%02x%02x\n",
    //	a, r, g, b, alpha, v, u, y);
  }

  return 0;
}

/* Match an RGB value to a particular palette index */
RK_U8 find_argb_color_tbl_by_order(const RK_U32 *pal, RK_U32 len,
                                   RK_U32 u32ArgbColor) {
  if (!pal || !len || len > PALETTE_TABLE_LEN)
    return 0;
  RK_U8 a, r, g, b;
  RK_U32 i = 0;
  RK_U8 pixel = 0;
  RK_U32 smallest = 0;
  RK_U32 distance = 0;
  RK_U8 ap, rp, gp, bp;

  a = (u32ArgbColor & 0xFF000000) >> 24;
  r = (u32ArgbColor & 0x00FF0000) >> 16;
  g = (u32ArgbColor & 0x0000FF00) >> 8;
  b = (u32ArgbColor & 0x000000FF);

  smallest = ~0;
  for (i = 0; i < len; ++i) {
    ap = (pal[i] & 0xFF000000) >> 24;
    rp = (pal[i] & 0x00FF0000) >> 16;
    gp = (pal[i] & 0x0000FF00) >> 8;
    bp = (pal[i] & 0x000000FF);

    distance = abs(ap - a) + abs(rp - r) + abs(gp - g) + abs(bp - b);
    if (distance < smallest) {
      pixel = i;

      /* Perfect match! */
      if (distance == 0)
        break;

      smallest = distance;
    }
  }

  return pixel;
}

RK_U8 find_argb_color_tbl_by_dichotomy(const RK_U32 *pal, RK_U32 len,
                                       RK_U32 u32ArgbColor) {
  if (!pal || !len || len > PALETTE_TABLE_LEN)
    return 0;
  const auto *upper = std::lower_bound(pal, pal + len, u32ArgbColor);
  if (upper == pal)
    return 0;
  if (upper == pal + len)
    return len - 1;
  // Both differences are nonnegative, including at the extremes of ARGB.
  if (u32ArgbColor - upper[-1] <= *upper - u32ArgbColor)
    --upper;
  return static_cast<RK_U8>(upper - pal);
}
