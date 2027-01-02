// RK3588 VEPU580 region map, as consumed by Rockchip MPP's H.264 and
// H.265 HALs. All offsets are in the little-endian device format.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <rk_mpi.h>

namespace easymedia {
namespace vepu580 {

class RoiLayout {
public:
  RoiLayout(unsigned width, unsigned height, bool hevc)
      : columns((width + 63) / 64), rows((height + 63) / 64), h265(hevc) {}

  size_t BaseSize() const { return columns * rows * (h265 ? 64 : 128); }
  size_t QpSize() const { return columns * rows * (h265 ? 256 : 32); }

  // The caller supplies two mapped buffers of BaseSize() and QpSize().
  // A non-aligned rectangle covers all intersecting 16x16 units.
  void Write(const MppEncROICfg &regions, uint8_t *base, uint8_t *qp) const {
    memset(base, 0, BaseSize());
    memset(qp, 0, QpSize());
    for (unsigned y = 0; y < rows; ++y) {
      for (unsigned x = 0; x < columns; ++x) {
        uint32_t units[16] = {};
        bool active = false;
        for (unsigned i = 0; i < regions.number; ++i) {
          const auto &r = regions.regions[i];
          const unsigned left = std::max<unsigned>(x * 4, r.x / 16);
          const unsigned top = std::max<unsigned>(y * 4, r.y / 16);
          const unsigned right = std::min<unsigned>(x * 4 + 4, (r.x + r.w + 15) / 16);
          const unsigned bottom = std::min<unsigned>(y * 4 + 4, (r.y + r.h + 15) / 16);
          if (left >= right || top >= bottom)
            continue;
          active = true;
          // Later regions replace earlier ones on intersecting units.
          const uint32_t value = Pack(r);
          for (unsigned j = top; j < bottom; ++j)
            for (unsigned k = left; k < right; ++k)
              units[(j % 4) * 4 + k % 4] = value;
        }
        if (!active)
          continue;
        if (h265) {
          const size_t ctu = y * columns + x;
          // The HAL checks capacity at 256 bytes/CTU. The QP entries
          // themselves have a stride of 192 bytes (85 16-bit values).
          WriteHevc(units, base + ctu * 64, qp + ctu * 192);
        } else {
          for (unsigned j = 0; j < 16; ++j) {
            const size_t mb = (4 * y + j / 4) * columns * 4 + 4 * x + j % 4;
            const auto v = units[j];
            base[mb * 8 + 7] = ((v & intra) ? 32 : 0) | ((v & adjust) ? 64 : 0);
            StoreQp(qp, mb, v);
          }
        }
      }
    }
  }

private:
  const unsigned columns, rows;
  const bool h265;
  enum : uint32_t { intra = 1u << 16, adjust = 1u << 17, split = 1u << 18 };

  static uint32_t Pack(const MppEncROIRegion &r) {
    return (uint32_t(r.qp_area_idx & 7) << 4) |
           ((uint32_t(r.quality) & 127) << 8) | (uint32_t(r.abs_qp_en) << 15) |
           (r.intra ? intra : 0u) | ((r.quality || r.abs_qp_en) ? adjust : 0u);
  }

  static void StoreQp(uint8_t *qp, size_t i, uint32_t value) {
    qp[i * 2] = uint8_t(value);
    qp[i * 2 + 1] = uint8_t(value >> 8);
  }

  static void Bit(uint8_t *base, unsigned pos) {
    base[pos / 8] |= uint8_t(1u << (pos % 8));
  }

  static uint32_t Merge(const uint32_t *children) {
    for (unsigned i = 1; i < 4; ++i)
      if (children[i] != children[0])
        return split;
    return children[0];
  }

  static void WriteHevc(const uint32_t *units, uint8_t *base, uint8_t *qp) {
    // Z-order nodes at 8, 16, 32 and 64 pixels. Split only where a larger
    // coding unit would span different ROI settings.
    uint32_t tree[85];
    for (unsigned i = 0; i < 16; ++i) {
      const auto z = (i & 1) | ((i & 2) << 1) | ((i & 4) >> 1) | (i & 8);
      tree[64 + z] = units[i];
      std::fill_n(tree + z * 4, 4, units[i]);
    }
    for (unsigned i = 0; i < 4; ++i)
      tree[80 + i] = Merge(tree + 64 + i * 4);
    tree[84] = Merge(tree + 80);
    for (unsigned i = 0; i < 85; ++i) {
      if (tree[i] & intra)
        Bit(base, 170 + 2 * i);
      if (tree[i] & split)
        Bit(base, 340 + i);
      if (tree[i] & adjust)
        Bit(base, 425 + i);
      StoreQp(qp, i, tree[i]);
    }
  }
};
} // namespace vepu580
} // namespace easymedia
