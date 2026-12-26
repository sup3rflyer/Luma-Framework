#pragma once

#include "render_scale.h"

// The game minimizes its window when another program gets the focus, and asks for exclusive fullscreen when it is back (its window procedure at 0x00A2B760, for WM_ACTIVATEAPP).
// That is what exclusive fullscreen needs, but the mod shows the game in a borderless window: with several displays it was gone after every click on another one. This skips all of it.
// It also strips DISCL_NOWINKEY (0x10) from the game's DirectInput keyboard cooperative level (0x00C5A16A, 0x16 -> 0x06) so the Windows key works normally while the game is focused.
namespace FocusFix
{
   constexpr uint32_t site = 0x00A2B791; // test byte ptr [rbx + 0x2EA0], 1; je +0x3E; cmp byte ptr [rbx + 0x2F48], 0; jne +0x35; test r8w, r8w; jne +0xB; lea edx, [rbp - 0x16]
   constexpr uint32_t jump_offset = 7;   // The first jump, "je" becomes "jmp"

   // 0x00C5A16A: mov r9d, 0x16 (DISCL_NONEXCLUSIVE | DISCL_FOREGROUND | DISCL_NOWINKEY); mov r8, rax; mov rdx, [rip+0xF43FF6]; mov rcx, [rip+0xF44187]; call 0xD0BD40
   constexpr uint32_t winkey_site = 0x00C5A16A;
   constexpr uint32_t winkey_imm_offset = 2;
   constexpr uint32_t kbd_wrapper_global = 0x01B9E308; // *[*(exe + 0x1B9E308)] = IDirectInputDevice8A*

   inline bool IsReadable(uintptr_t addr, size_t len)
   {
      if (addr < 0x10000u || len == 0) return false;
      MEMORY_BASIC_INFORMATION info = {};
      if (VirtualQuery(reinterpret_cast<const void*>(addr), &info, sizeof(info)) == 0 || info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
         return false;
      return len <= uintptr_t(info.BaseAddress) + info.RegionSize - addr;
   }

   // If DirectInput already initialized its keyboard before our code patch ran, update the live device's cooperative level (DISCL_NONEXCLUSIVE | DISCL_FOREGROUND = 0x06).
   inline void ApplyWinKeyLive(HWND hwnd)
   {
      static bool live_done = false;
      if (live_done || !hwnd || !IsWindow(hwnd)) return;
      auto* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
      if (!base) return;
      const uintptr_t slot = reinterpret_cast<uintptr_t>(base) + kbd_wrapper_global;
      if (!IsReadable(slot, sizeof(uintptr_t))) return;
      const uintptr_t wrapper = *reinterpret_cast<const uintptr_t*>(slot);
      if (!IsReadable(wrapper, sizeof(uintptr_t))) return;
      void* const di_dev = *reinterpret_cast<void* const*>(wrapper);
      if (!IsReadable(reinterpret_cast<uintptr_t>(di_dev), sizeof(uintptr_t))) return;
      void* const* const vtbl = *reinterpret_cast<void* const* const*>(di_dev);
      if (!IsReadable(reinterpret_cast<uintptr_t>(vtbl), 14 * sizeof(void*))) return;

      using UnacquireFn = HRESULT(STDMETHODCALLTYPE*)(void*);
      using SetCoopFn = HRESULT(STDMETHODCALLTYPE*)(void*, HWND, DWORD);
      auto unacquire = reinterpret_cast<UnacquireFn>(vtbl[8]);
      auto set_coop = reinterpret_cast<SetCoopFn>(vtbl[13]);
      if (!unacquire || !set_coop) return;

      (void)unacquire(di_dev);
      const HRESULT hr = set_coop(di_dev, hwnd, 0x06u); // DISCL_NONEXCLUSIVE (0x02) | DISCL_FOREGROUND (0x04)
      if (SUCCEEDED(hr))
      {
         live_done = true;
         reshade::log::message(reshade::log::level::info, "Blue Reflection: cleared DISCL_NOWINKEY on live DirectInput keyboard (Windows key enabled)");
      }
   }

   inline void OnInitSwapchain(reshade::api::swapchain* swapchain)
   {
      HWND hwnd = game_window;
      if (swapchain)
      {
         if (auto* native = reinterpret_cast<IDXGISwapChain*>(swapchain->get_native()))
         {
            DXGI_SWAP_CHAIN_DESC desc = {};
            if (SUCCEEDED(native->GetDesc(&desc)) && desc.OutputWindow) hwnd = desc.OutputWindow;
         }
      }
      ApplyWinKeyLive(hwnd);
   }

   // Once, when the game created its device
   inline void Install()
   {
      static bool done = false;
      if (done) return;
      done = true;
      auto* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
      if (!base) return;
      constexpr uint8_t original[] = { 0xF6, 0x83, 0xA0, 0x2E, 0x00, 0x00, 0x01, 0x74, 0x3E, 0x80, 0xBB, 0x48, 0x2F, 0x00, 0x00, 0x00, 0x75, 0x35, 0x66, 0x45, 0x85, 0xC0, 0x75, 0x0B, 0x8D, 0x55, 0xEA };
      constexpr uint8_t always = 0xEB;
      const bool success = RenderScale::Matches(base + site, original, sizeof(original)) && RenderScale::WriteCode(base + site + jump_offset, &always, 1);
      reshade::log::message(success ? reshade::log::level::info : reshade::log::level::warning, success ? "Blue Reflection: the window stays open when another program gets the focus" : "Blue Reflection: the window is minimized when another program gets the focus (unknown version of the game)");

      constexpr uint8_t winkey_orig[] = {
         0x41, 0xB9, 0x16, 0x00, 0x00, 0x00, 0x4C, 0x8B, 0xC0,
         0x48, 0x8B, 0x15, 0xF6, 0x3F, 0xF4, 0x00,
         0x48, 0x8B, 0x0D, 0x87, 0x41, 0xF4, 0x00,
         0xE8, 0xBA, 0x1B, 0x0B, 0x00
      };
      constexpr uint8_t no_nowinkey = 0x06;
      const bool winkey_ok = RenderScale::Matches(base + winkey_site, winkey_orig, sizeof(winkey_orig)) && RenderScale::WriteCode(base + winkey_site + winkey_imm_offset, &no_nowinkey, 1);
      reshade::log::message(winkey_ok ? reshade::log::level::info : reshade::log::level::warning, winkey_ok ? "Blue Reflection: stripped DISCL_NOWINKEY from DirectInput keyboard (Windows key enabled)" : "Blue Reflection: could not patch DirectInput DISCL_NOWINKEY (unknown version of the game)");
   }
}
