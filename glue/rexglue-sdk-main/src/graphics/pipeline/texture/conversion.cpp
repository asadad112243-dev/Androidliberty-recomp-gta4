/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2014 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>

#include <rex/dbg.h>
#include <rex/graphics/pipeline/texture/conversion.h>
#include <rex/hash.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/memory.h>

namespace rex::graphics::texture_conversion {

using namespace rex::graphics::xenos;

void CopySwapBlock(xenos::Endian endian, void* output, const void* input, size_t length) {
  switch (endian) {
    case xenos::Endian::k8in16:
      memory::copy_and_swap_16_unaligned(output, input, length / 2);
      break;
    case xenos::Endian::k8in32:
      memory::copy_and_swap_32_unaligned(output, input, length / 4);
      break;
    case xenos::Endian::k16in32:
      // This helper counts 32-bit words; CopySwapBlock receives bytes.
      // Passing the byte length overruns both spans and corrupts adjacent blocks.
      memory::copy_and_swap_16_in_32_unaligned(output, input, length / sizeof(uint32_t));
      break;
    default:
    case xenos::Endian::kNone:
      std::memcpy(output, input, length);
      break;
  }
}

void ConvertTexelCTX1ToR8G8(xenos::Endian endian, void* output, const void* input, size_t length) {
  // https://fileadmin.cs.lth.se/cs/Personal/Michael_Doggett/talks/unc-xenos-doggett.pdf
  // (R is in the higher bits, according to how this format is used in
  //  4D5307E6).
  union {
    uint8_t data[8];
    struct {
      uint8_t g0, r0, g1, r1;
      uint32_t xx;
    };
  } block;
  static_assert(sizeof(block) == 8, "CTX1 block mismatch");

  const uint32_t bytes_per_block = 8;
  CopySwapBlock(endian, block.data, input, bytes_per_block);

  uint8_t cr[4] = {block.r0, block.r1,
                   static_cast<uint8_t>(2.f / 3.f * block.r0 + 1.f / 3.f * block.r1),
                   static_cast<uint8_t>(1.f / 3.f * block.r0 + 2.f / 3.f * block.r1)};
  uint8_t cg[4] = {block.g0, block.g1,
                   static_cast<uint8_t>(2.f / 3.f * block.g0 + 1.f / 3.f * block.g1),
                   static_cast<uint8_t>(1.f / 3.f * block.g0 + 2.f / 3.f * block.g1)};

  auto output_bytes = static_cast<uint8_t*>(output);
  for (uint32_t oy = 0; oy < 4; ++oy) {
    for (uint32_t ox = 0; ox < 4; ++ox) {
      uint8_t xx = (block.xx >> (((ox + (oy * 4)) * 2))) & 3;
      output_bytes[(oy * length) + (ox * 2) + 0] = cr[xx];
      output_bytes[(oy * length) + (ox * 2) + 1] = cg[xx];
    }
  }
}

static void ConvertTexelBC4ToR8(xenos::Endian endian, uint8_t* output, const void* input,
                                size_t output_pitch, size_t output_component,
                                size_t output_pixel_stride) {
  uint8_t block[8];
  CopySwapBlock(endian, block, input, sizeof(block));
  uint8_t palette[8] = {block[0], block[1]};
  if (block[0] > block[1]) {
    for (uint32_t index = 2; index < 8; ++index) {
      palette[index] = uint8_t(((8 - index) * uint32_t(block[0]) +
                                (index - 1) * uint32_t(block[1])) /
                               7);
    }
  } else {
    for (uint32_t index = 2; index < 6; ++index) {
      palette[index] = uint8_t(((6 - index) * uint32_t(block[0]) +
                                (index - 1) * uint32_t(block[1])) /
                               5);
    }
    palette[6] = 0;
    palette[7] = UINT8_MAX;
  }
  uint64_t selectors = 0;
  for (uint32_t byte = 0; byte < 6; ++byte) {
    selectors |= uint64_t(block[byte + 2]) << (byte * 8);
  }
  for (uint32_t pixel = 0; pixel < 16; ++pixel) {
    const uint32_t x = pixel & 3;
    const uint32_t y = pixel >> 2;
    const uint32_t selector = uint32_t((selectors >> (pixel * 3)) & 7);
    output[y * output_pitch + x * output_pixel_stride + output_component] = palette[selector];
  }
}

void ConvertTexelDXNToR8G8(xenos::Endian endian, void* output, const void* input, size_t length) {
  auto* output_bytes = static_cast<uint8_t*>(output);
  const auto* input_bytes = static_cast<const uint8_t*>(input);
  ConvertTexelBC4ToR8(endian, output_bytes, input_bytes, length, 0, 2);
  ConvertTexelBC4ToR8(endian, output_bytes, input_bytes + 8, length, 1, 2);
}

void ConvertTexelDXT5AToR8(xenos::Endian endian, void* output, const void* input, size_t length) {
  ConvertTexelBC4ToR8(endian, static_cast<uint8_t*>(output), input, length, 0, 1);
}

void ConvertTexelDXT3AToDXT3(xenos::Endian endian, void* output, const void* input, size_t) {
  auto output_bytes = static_cast<uint8_t*>(output);
  CopySwapBlock(endian, &output_bytes[0], input, 8);
  std::memset(&output_bytes[8], 0, 8);
}

// Decoders for GPUs without textureCompressionBC (ARM Mali, for example). They
// produce what sampling the BC1/BC2/BC3 image would: R8G8B8A8 texels in a 4x4
// block, with `length` the output row pitch in bytes.

// The four colors of a BC1 color block as R8G8B8A8 bytes in memory order.
// These run for every block of every DXT texture on such GPUs, so each texel is
// a lookup of a whole palette entry rather than a byte-wise copy.
static void BuildBC1Palette(const uint8_t* block, bool three_color_mode_allowed,
                            uint32_t (&palette)[4]) {
  const uint32_t c0 = uint32_t(block[0]) | (uint32_t(block[1]) << 8);
  const uint32_t c1 = uint32_t(block[2]) | (uint32_t(block[3]) << 8);
  uint8_t bytes[4][4];
  auto expand = [](uint32_t color, uint8_t* rgba) {
    const uint32_t r = (color >> 11) & 31, g = (color >> 5) & 63, b = color & 31;
    rgba[0] = uint8_t((r << 3) | (r >> 2));
    rgba[1] = uint8_t((g << 2) | (g >> 4));
    rgba[2] = uint8_t((b << 3) | (b >> 2));
    rgba[3] = UINT8_MAX;
  };
  expand(c0, bytes[0]);
  expand(c1, bytes[1]);
  if (c0 > c1 || !three_color_mode_allowed) {
    for (uint32_t i = 0; i < 3; ++i) {
      bytes[2][i] = uint8_t((2 * uint32_t(bytes[0][i]) + bytes[1][i] + 1) / 3);
      bytes[3][i] = uint8_t((uint32_t(bytes[0][i]) + 2 * bytes[1][i] + 1) / 3);
    }
    bytes[2][3] = bytes[3][3] = UINT8_MAX;
  } else {
    for (uint32_t i = 0; i < 3; ++i) {
      bytes[2][i] = uint8_t((uint32_t(bytes[0][i]) + bytes[1][i]) / 2);
    }
    bytes[2][3] = UINT8_MAX;
    std::memset(bytes[3], 0, 4);
  }
  std::memcpy(palette, bytes, sizeof(palette));
}

static uint32_t BC1Selectors(const uint8_t* block) {
  return uint32_t(block[4]) | (uint32_t(block[5]) << 8) | (uint32_t(block[6]) << 16) |
         (uint32_t(block[7]) << 24);
}

void ConvertTexelDXT1ToR8G8B8A8(xenos::Endian endian, void* output, const void* input,
                                size_t length) {
  uint8_t block[8];
  CopySwapBlock(endian, block, input, sizeof(block));
  uint32_t palette[4];
  BuildBC1Palette(block, true, palette);
  uint32_t selectors = BC1Selectors(block);
  auto* output_bytes = static_cast<uint8_t*>(output);
  for (uint32_t y = 0; y < 4; ++y, selectors >>= 8, output_bytes += length) {
    const uint32_t row[4] = {palette[selectors & 3], palette[(selectors >> 2) & 3],
                             palette[(selectors >> 4) & 3], palette[(selectors >> 6) & 3]};
    std::memcpy(output_bytes, row, sizeof(row));
  }
}

void ConvertTexelDXT1ToA1R5G5B5(xenos::Endian endian, void* output, const void* input,
                                size_t length) {
  // DXT1 stores 5:6:5 endpoints and 1-bit alpha, so 16 bits per texel keep
  // almost all of it (green loses its lowest bit) at half the RGBA8 size.
  uint8_t block[8];
  CopySwapBlock(endian, block, input, sizeof(block));
  uint32_t palette[4];
  BuildBC1Palette(block, true, palette);
  uint16_t packed[4];
  for (uint32_t i = 0; i < 4; ++i) {
    uint8_t texel[4];
    std::memcpy(texel, &palette[i], 4);
    packed[i] = uint16_t((texel[3] ? 0x8000u : 0u) | (uint32_t(texel[0] >> 3) << 10) |
                         (uint32_t(texel[1] >> 3) << 5) | uint32_t(texel[2] >> 3));
  }
  uint32_t selectors = BC1Selectors(block);
  auto* output_bytes = static_cast<uint8_t*>(output);
  for (uint32_t y = 0; y < 4; ++y, selectors >>= 8, output_bytes += length) {
    const uint16_t row[4] = {packed[selectors & 3], packed[(selectors >> 2) & 3],
                             packed[(selectors >> 4) & 3], packed[(selectors >> 6) & 3]};
    std::memcpy(output_bytes, row, sizeof(row));
  }
}

// Writes the color half of a BC2/BC3 block, taking each texel's alpha from
// `alpha` (row-major, 16 entries).
static void WriteBCColorsWithAlpha(const uint8_t* color_block, const uint8_t (&alpha)[16],
                                   uint8_t* output, size_t output_pitch) {
  uint32_t palette[4];
  BuildBC1Palette(color_block, false, palette);
  uint32_t selectors = BC1Selectors(color_block);
  for (uint32_t y = 0; y < 4; ++y, output += output_pitch) {
    uint8_t row[16];
    for (uint32_t x = 0; x < 4; ++x, selectors >>= 2) {
      std::memcpy(row + x * 4, &palette[selectors & 3], 4);
      row[x * 4 + 3] = alpha[y * 4 + x];
    }
    std::memcpy(output, row, sizeof(row));
  }
}

void ConvertTexelDXT2_3ToR8G8B8A8(xenos::Endian endian, void* output, const void* input,
                                  size_t length) {
  uint8_t block[16];
  CopySwapBlock(endian, block, input, sizeof(block));
  uint8_t alpha[16];
  for (uint32_t pixel = 0; pixel < 16; ++pixel) {
    alpha[pixel] = uint8_t(((block[pixel >> 1] >> ((pixel & 1) * 4)) & 15) * 17);
  }
  WriteBCColorsWithAlpha(block + 8, alpha, static_cast<uint8_t*>(output), length);
}

void ConvertTexelDXT4_5ToR8G8B8A8(xenos::Endian endian, void* output, const void* input,
                                  size_t length) {
  uint8_t block[16];
  CopySwapBlock(endian, block, input, sizeof(block));
  // The alpha half is already swapped, so decode it as little-endian.
  uint8_t alpha[16];
  ConvertTexelBC4ToR8(xenos::Endian::kNone, alpha, block, 4, 0, 1);
  WriteBCColorsWithAlpha(block + 8, alpha, static_cast<uint8_t*>(output), length);
}

void ConvertTexelDXT3AToR8G8B8A8(xenos::Endian endian, void* output, const void* input,
                                 size_t length) {
  // DXT3A is the alpha half of a DXT3 block; ConvertTexelDXT3AToDXT3 pairs it
  // with an all-zero color block, which decodes to black.
  uint8_t block[8];
  CopySwapBlock(endian, block, input, sizeof(block));
  auto* output_bytes = static_cast<uint8_t*>(output);
  for (uint32_t pixel = 0; pixel < 16; ++pixel) {
    uint8_t* texel = output_bytes + (pixel >> 2) * length + (pixel & 3) * 4;
    texel[0] = texel[1] = texel[2] = 0;
    texel[3] = uint8_t(((block[pixel >> 1] >> ((pixel & 1) * 4)) & 15) * 17);
  }
}

// https://github.com/BinomialLLC/crunch/blob/ea9b8d8c00c8329791256adafa8cf11e4e7942a2/inc/crn_decomp.h#L4108
static uint32_t TiledOffset2DRow(uint32_t y, uint32_t width, uint32_t log2_bpp) {
  uint32_t macro = ((y / 32) * (width / 32)) << (log2_bpp + 7);
  uint32_t micro = ((y & 6) << 2) << log2_bpp;
  return macro + ((micro & ~0xF) << 1) + (micro & 0xF) + ((y & 8) << (3 + log2_bpp)) +
         ((y & 1) << 4);
}

static uint32_t TiledOffset2DColumn(uint32_t x, uint32_t y, uint32_t log2_bpp,
                                    uint32_t base_offset) {
  uint32_t macro = (x / 32) << (log2_bpp + 7);
  uint32_t micro = (x & 7) << log2_bpp;
  uint32_t offset = base_offset + (macro + ((micro & ~0xF) << 1) + (micro & 0xF));
  return ((offset & ~0x1FF) << 3) + ((offset & 0x1C0) << 2) + (offset & 0x3F) + ((y & 16) << 7) +
         (((((y & 8) >> 2) + (x >> 3)) & 3) << 6);
}

void Untile(uint8_t* output_buffer, const uint8_t* input_buffer, const UntileInfo* untile_info) {
  SCOPE_profile_cpu_f("gpu");
  assert_not_null(untile_info);
  assert_not_null(untile_info->input_format_info);
  assert_not_null(untile_info->output_format_info);

  uint32_t input_bytes_per_block = untile_info->input_format_info->bytes_per_block();
  uint32_t output_bytes_per_block = untile_info->output_format_info->bytes_per_block();
  uint32_t output_pitch = untile_info->output_pitch * output_bytes_per_block;

  // Bytes per pixel
  auto log2_bpp =
      (input_bytes_per_block / 4) + ((input_bytes_per_block / 2) >> (input_bytes_per_block / 4));

  // Offset to the current row, in bytes.
  uint32_t output_row_offset = 0;
  for (uint32_t y = 0; y < untile_info->height; y++) {
    auto input_row_offset =
        TiledOffset2DRow(untile_info->offset_y + y, untile_info->input_pitch, log2_bpp);

    // Go block-by-block on this row.
    uint32_t output_offset = output_row_offset;

    for (uint32_t x = 0; x < untile_info->width; x++) {
      auto input_offset = TiledOffset2DColumn(untile_info->offset_x + x, untile_info->offset_y + y,
                                              log2_bpp, input_row_offset);
      input_offset >>= log2_bpp;

      untile_info->copy_callback(&output_buffer[output_offset],
                                 &input_buffer[input_offset * input_bytes_per_block],
                                 output_bytes_per_block);

      output_offset += output_bytes_per_block;
    }

    output_row_offset += output_pitch;
  }
}

}  // namespace rex::graphics::texture_conversion
