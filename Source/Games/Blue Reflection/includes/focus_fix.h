#pragma once

#include "render_scale.h"

// The game minimizes its window when another program gets the focus, and asks for exclusive fullscreen when it is back (its window procedure at 0x00A2B760, for WM_ACTIVATEAPP).
// That is what exclusive fullscreen needs, but the mod shows the game in a borderless window: with several displays it was gone after every click on another one. This skips all of it.
namespace FocusFix
{
   constexpr uint32_t site = 0x00A2B791; // test byte ptr [rbx + 0x2EA0], 1; je +0x3E; cmp byte ptr [rbx + 0x2F48], 0; jne +0x35; test r8w, r8w; jne +0xB; lea edx, [rbp - 0x16]
   constexpr uint32_t jump_offset = 7;   // The first jump, "je" becomes "jmp"

   // Once, when the game created its device
   inline void Install()
   {
      static bool done = false;
      if (done) return;
      done = true;
      auto* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(L"BLUE_REFLECTION.exe"));
      if (!base) return;
      constexpr uint8_t original[] = { 0xF6, 0x83, 0xA0, 0x2E, 0x00, 0x00, 0x01, 0x74, 0x3E, 0x80, 0xBB, 0x48, 0x2F, 0x00, 0x00, 0x00, 0x75, 0x35, 0x66, 0x45, 0x85, 0xC0, 0x75, 0x0B, 0x8D, 0x55, 0xEA };
      constexpr uint8_t always = 0xEB;
      const bool success = RenderScale::Matches(base + site, original, sizeof(original)) && RenderScale::WriteCode(base + site + jump_offset, &always, 1);
      reshade::log::message(success ? reshade::log::level::info : reshade::log::level::warning, success ? "Blue Reflection: the window stays open when another program gets the focus" : "Blue Reflection: the window is minimized when another program gets the focus (unknown version of the game)");
   }
}
