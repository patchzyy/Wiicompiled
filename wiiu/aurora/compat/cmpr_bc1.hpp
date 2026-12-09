// GX CMPR textures, repacked as BC1 for the Wii U build of Aurora.
//
// CMPR is BC1 (S3TC DXT1) with three differences: the blocks come in 8x8 tiles of four 4x4
// blocks, the two endpoint colors are big endian, and each row's 2-bit indices start at the
// top bits instead of the bottom ones. Latte samples BC1 natively, so repacking the blocks
// keeps textures at 4 bits per texel; Aurora otherwise decodes them to RGBA8, eight times the
// memory, which ran the Wii U out of it in races.
//
// One difference stays: in three-color blocks GX gives index 3 the midway color with alpha
// 0, BC1 gives black with alpha 0. Both are transparent, so only filtering at the edge of a
// cutout sees it.
//
// Portable: reads and writes bytes, so it is right on hosts of either endianness.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace mkw::cmpr {

// Bytes of tightly packed BC1 blocks for every mip level.
inline size_t bc1_size(uint32_t width, uint32_t height, uint32_t mips) noexcept {
  size_t total = 0;
  for (uint32_t mip = 0; mip < mips; ++mip) {
    total += size_t{(width + 3) / 4} * ((height + 3) / 4) * 8;
    width = std::max(width / 2, 1u);
    height = std::max(height / 2, 1u);
  }
  return total;
}

// Writes bc1_size() bytes to dst; blocks that src does not cover stay as dst had them.
inline void cmpr_to_bc1(uint8_t* dst, const uint8_t* src, size_t srcSize, uint32_t width, uint32_t height,
                        uint32_t mips) noexcept {
  const uint8_t* const end = src + srcSize;
  for (uint32_t mip = 0; mip < mips; ++mip) {
    const uint32_t blocksWide = (width + 3) / 4;
    const uint32_t blocksHigh = (height + 3) / 4;
    for (uint32_t ty = 0; ty < blocksHigh; ty += 2) {
      for (uint32_t tx = 0; tx < blocksWide; tx += 2) {
        for (uint32_t sub = 0; sub < 4; ++sub, src += 8) {
          if (end - src < 8) {
            return;
          }
          const uint32_t bx = tx + (sub & 1);
          const uint32_t by = ty + (sub >> 1);
          if (bx >= blocksWide || by >= blocksHigh) {
            continue;
          }
          uint8_t* block = dst + (size_t{by} * blocksWide + bx) * 8;
          block[0] = src[1];
          block[1] = src[0];
          block[2] = src[3];
          block[3] = src[2];
          for (int row = 0; row < 4; ++row) {
            const uint8_t bits = src[4 + row];
            block[4 + row] = static_cast<uint8_t>((bits >> 6) | ((bits >> 2) & 0x0c) | ((bits << 2) & 0x30) | (bits << 6));
          }
        }
      }
    }
    dst += size_t{blocksWide} * blocksHigh * 8;
    width = std::max(width / 2, 1u);
    height = std::max(height / 2, 1u);
  }
}

} // namespace mkw::cmpr
