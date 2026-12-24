#pragma once

#include "render_scale.h"

// Hair, ribbons and skirts ("ktgl::CVerletClothObject", update at 0x00B3A740) move in steps of 1/60 second. The game collects the time of its frames (+0x178), but takes at most
// one step per frame. Below 60 fps they moved in slow motion, half as fast at 30 fps, and the time that was left over piled up. As soon as a display with more than 60 Hz
// got more than 60 fps again, they moved twice as fast until it was used up. The code can do several steps per frame, only the limit was 1. Nothing changes at 60 fps and above.
namespace ClothFix
{
   constexpr uint32_t limit_site = 0x00B3A7FF; // mov edi, 1; movaps xmm11, xmm7
   constexpr uint8_t most_steps = 4;           // Down to 15 fps

   // Once, when the game created its device
   inline void Install()
   {
      static bool done = false;
      if (done) return;
      done = true;
      auto* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(L"BLUE_REFLECTION.exe"));
      if (!base) return;
      constexpr uint8_t original[] = { 0xBF, 0x01, 0x00, 0x00, 0x00, 0x44, 0x0F, 0x28, 0xDF };
      const bool success = RenderScale::Matches(base + limit_site, original, sizeof(original)) && RenderScale::WriteCode(base + limit_site + 1, &most_steps, 1);
      reshade::log::message(success ? reshade::log::level::info : reshade::log::level::warning, success ? "Blue Reflection: hair and cloth keep their speed below 60 fps" : "Blue Reflection: hair and cloth below 60 fps not fixed (unknown version of the game)");
   }
}
