#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

// Rebuilds the smooth gradients that an 8 bit shading ramp rounded to steps, for storage in 16 bits.
//
// Every texel is only known to be within half a code of the stored value. Out of all the curves that fit in that range, this takes the tautest one,
// so slow gradients become straight slopes instead of plateaus, while hard toon edges (more than one code apart) can't move.
// The result rounds back to exactly the original 8 bit ramp, so the art is untouched by construction.
namespace RampRebuild
{
   constexpr int iterations = 600;
   constexpr float relaxation = 1.85f;

   // "codes" and "out" are one channel of one row. The output is in 8 bit codes (0-255).
   inline void RebuildChannel(const uint8_t* codes, size_t stride, int width, float* out)
   {
      std::vector<float> low(width), high(width);
      for (int x = 0; x < width; x++)
      {
         const float code = codes[x * stride];
         out[x] = code;
         // Keep pure black and white exact. Stay a hair within the rounding range, so that 16 bit rounding can't cross it.
         const bool pinned = code <= 0.f || code >= 255.f;
         low[x] = pinned ? code : code - 0.49f;
         high[x] = pinned ? code : code + 0.49f;
      }
      for (int i = 0; i < iterations; i++)
      {
         float change = 0.f;
         for (int x = 0; x < width; x++)
         {
            const float left = out[x > 0 ? x - 1 : x];
            const float right = out[x < width - 1 ? x + 1 : x];
            // The ends only have one neighbor
            const float target = (x == 0) ? right : (x == width - 1) ? left : (left + right) * 0.5f;
            const float value = std::clamp(out[x] + (target - out[x]) * relaxation, low[x], high[x]);
            change = (std::max)(change, std::fabs(value - out[x]));
            out[x] = value;
         }
         if (change < 0.0005f)
            break;
      }
   }

   // RGBA8 in, RGBA16 UNORM out (tightly packed). Rows are independent ramps, so they are never blended with each other.
   // With "decode_srgb", the output is linear (there's no 16 bit sRGB format to sample it with).
   inline std::vector<uint16_t> Rebuild(const uint8_t* data, size_t row_pitch, int width, int height, bool decode_srgb = false)
   {
      std::vector<uint16_t> result(size_t(width) * height * 4);
      std::vector<float> channel(width);
      for (int y = 0; y < height; y++)
      {
         const uint8_t* row = data + y * row_pitch;
         uint16_t* out = result.data() + size_t(y) * width * 4;
         // Most rows are copies of the previous one
         if (y > 0 && std::memcmp(row, row - row_pitch, size_t(width) * 4) == 0)
         {
            std::memcpy(out, out - size_t(width) * 4, size_t(width) * 4 * sizeof(uint16_t));
            continue;
         }
         for (int c = 0; c < 4; c++)
         {
            if (c < 3)
               RebuildChannel(row + c, 4, width, channel.data());
            for (int x = 0; x < width; x++)
            {
               float value = (c < 3 ? channel[x] : float(row[x * 4 + c])) / 255.f;
               if (decode_srgb && c < 3)
                  value = value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f);
               out[x * 4 + c] = uint16_t(std::clamp(value, 0.f, 1.f) * 65535.f + 0.5f);
            }
         }
      }
      return result;
   }
}
