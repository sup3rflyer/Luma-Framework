#pragma once

// The game copies the lit scene (linear) into the 8 bit buffer of the finished image, draws the characters on top, and uses that as the source of its screen space reflections.
// 8 bit cuts everything off at 1. We store that buffer as 16 bit float, so without this, bright things would reflect brighter than in the original.
// All the variants of the reflections shader end with a single "mov o0.xyzw, rN.xyzw", where "rN" is the sampled color and a 0-1 weight, so "mov_sat" restores the original range
// (and turns NaN into 0, as the 8 bit buffer did) while keeping the extra precision.
namespace SaturateOutput
{
   inline std::atomic<uint32_t> patched_count = 0;

   inline bool IsTarget(uint32_t shader_hash)
   {
      switch (shader_hash) // "rlr", all the shaders that read "sScene"
      {
      case 0x30BF4818u:
      case 0x2556063Cu:
      case 0x55DEED4Du:
      case 0x23EFE1FCu:
      case 0xC5CCB60Cu:
      case 0x86ABBD07u:
      case 0xD3DCD384u:
      case 0xC2873B67u:
         return true;
      }
      return false;
   }

   // "tokens" starts after the version and length of the "SHEX" chunk. Returns false (with nothing changed) unless there's exactly one match.
   inline bool Patch(uint32_t* tokens, size_t count)
   {
      constexpr uint32_t opcode_custom_data = 53, opcode_mov = 54, saturate_bit = 1u << 13;
      uint32_t* match = nullptr;
      for (size_t i = 0; i < count;)
      {
         const uint32_t opcode = tokens[i] & 0x7FF;
         const size_t length = opcode == opcode_custom_data ? (i + 1 < count ? tokens[i + 1] : 0) : ((tokens[i] >> 24) & 0x7F);
         if (length == 0 || i + length > count) return false; // Not what we expected, leave the shader alone
         if (opcode == opcode_mov && length == 5)
         {
            const uint32_t dst = tokens[i + 1], src = tokens[i + 3];
            const bool dst_output_xyzw = ((dst >> 12) & 0xFF) == 2 && ((dst >> 4) & 0xF) == 0xF && tokens[i + 2] == 0;
            const bool src_temp_xyzw = ((src >> 12) & 0xFF) == 0 && ((src >> 4) & 0xFF) == 0xE4 && !(src >> 31);
            if (dst_output_xyzw && src_temp_xyzw)
            {
               if (match) return false;
               match = &tokens[i];
            }
         }
         i += length;
      }
      if (!match) return false;
      *match |= saturate_bit;
      return true;
   }
}
