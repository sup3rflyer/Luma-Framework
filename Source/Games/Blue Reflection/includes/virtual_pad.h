#pragma once

#if DEVELOPMENT

#include <safetyhook.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

// In-process virtual XInput gamepad + background-safe DirectInput8 keyboard injector strictly for DEVELOPMENT + luma-snapshots.txt QA.
// Hooks:
//   1. XINPUT1_3.dll / xinput1_4.dll!XInputGetState
//   2. dinput8.dll IDirectInputDevice8A::GetDeviceState (256-byte keyboard array) & Acquire
// Lets tools/br_remote.py and the mod-qa MCP server navigate menus, walk Hinako, and test cameras completely in-process
// WITHOUT calling OS SendInput or stealing foreground mouse/keyboard focus while the user works on other monitors!
namespace VirtualPad
{
   struct XInputGamepad
   {
      uint16_t wButtons;
      uint8_t bLeftTrigger;
      uint8_t bRightTrigger;
      int16_t sThumbLX;
      int16_t sThumbLY;
      int16_t sThumbRX;
      int16_t sThumbRY;
   };

   struct XInputState
   {
      uint32_t dwPacketNumber;
      XInputGamepad Gamepad;
   };

   struct State
   {
      safetyhook::InlineHook xinput13_hook;
      safetyhook::InlineHook xinput14_hook;
      safetyhook::InlineHook di_acquire_hook;
      std::mutex mutex;
      bool active = false;
      int remaining_frames = 0; // Auto-releases after N presents so virtual input can never get stuck
      float lx = 0.f, ly = 0.f, rx = 0.f, ry = 0.f, lt = 0.f, rt = 0.f;
      uint16_t buttons = 0;
      uint32_t packet_num = 1;
      bool di_active = false;
      std::array<uint8_t, 256> di_keys = {};
      bool installed = false;
      bool hook_ok = false;
      bool di_hook_ok = false;
      std::atomic<uint32_t> xinput_calls = 0;
      std::atomic<uint32_t> di_kbd_calls = 0;
   };

   inline State& Get()
   {
      static State& s = *new State();
      return s;
   }

   inline int16_t FloatToStick(float v)
   {
      v = std::clamp(v, -1.f, 1.f);
      return int16_t(v >= 0.f ? v * 32767.f : v * 32768.f);
   }

   inline uint16_t ParseButtons(const std::string& spec)
   {
      if (spec.empty() || spec == "0" || spec == "none" || spec == "-") return 0;
      if (spec.size() > 2 && spec[0] == '0' && (spec[1] == 'x' || spec[1] == 'X'))
         return uint16_t(std::strtoul(spec.c_str(), nullptr, 16));
      uint16_t mask = 0;
      size_t pos = 0;
      while (pos < spec.size())
      {
         size_t next = spec.find_first_of(",+|;", pos);
         std::string tok = (next == std::string::npos) ? spec.substr(pos) : spec.substr(pos, next - pos);
         for (char& c : tok) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
         if (tok == "up" || tok == "dpad_up") mask |= 0x0001u;
         else if (tok == "down" || tok == "dpad_down") mask |= 0x0002u;
         else if (tok == "left" || tok == "dpad_left") mask |= 0x0004u;
         else if (tok == "right" || tok == "dpad_right") mask |= 0x0008u;
         else if (tok == "start" || tok == "menu") mask |= 0x0010u;
         else if (tok == "back" || tok == "select" || tok == "view") mask |= 0x0020u;
         else if (tok == "l3" || tok == "ls") mask |= 0x0040u;
         else if (tok == "r3" || tok == "rs") mask |= 0x0080u;
         else if (tok == "lb" || tok == "l1") mask |= 0x0100u;
         else if (tok == "rb" || tok == "r1") mask |= 0x0200u;
         else if (tok == "a" || tok == "confirm") mask |= 0x1000u;
         else if (tok == "b" || tok == "cancel") mask |= 0x2000u;
         else if (tok == "x") mask |= 0x4000u;
         else if (tok == "y") mask |= 0x8000u;
         if (next == std::string::npos) break;
         pos = next + 1;
      }
      return mask;
   }

   // DirectInput8 DIK_* keycodes matching Documents/KoeiTecmo/BLUE REFLECTION/BRsetting.ini
   inline uint8_t LookupDIK(std::string tok)
   {
      for (char& c : tok) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
      if (tok == "esc" || tok == "escape") return 0x01;
      if (tok == "enter" || tok == "return" || tok == "start") return 0x1C;
      if (tok == "k" || tok == "confirm" || tok == "a_btn" || tok == "cross") return 0x25;
      if (tok == "l" || tok == "cancel" || tok == "b_btn" || tok == "circle") return 0x26;
      if (tok == "j" || tok == "x_btn" || tok == "square") return 0x24;
      if (tok == "i" || tok == "y_btn" || tok == "triangle" || tok == "menu") return 0x17;
      if (tok == "q" || tok == "lb" || tok == "l1") return 0x10;
      if (tok == "e" || tok == "rb" || tok == "r1") return 0x12;
      if (tok == "u" || tok == "lt" || tok == "l2") return 0x16;
      if (tok == "o" || tok == "rt" || tok == "r2") return 0x18;
      if (tok == "f" || tok == "l3") return 0x21;
      if (tok == "h" || tok == "r3") return 0x23;
      if (tok == "n" || tok == "select" || tok == "back") return 0x31;
      if (tok == "w" || tok == "move_up") return 0x11;
      if (tok == "s" || tok == "move_down") return 0x1F;
      if (tok == "a" || tok == "move_left") return 0x1E;
      if (tok == "d" || tok == "move_right") return 0x20;
      if (tok == "t" || tok == "cam_up") return 0x14;
      if (tok == "g" || tok == "cam_down") return 0x22;
      if (tok == "r" || tok == "cam_left") return 0x13;
      if (tok == "y" || tok == "cam_right") return 0x15;
      if (tok == "up" || tok == "dpad_up") return 0xC8;
      if (tok == "down" || tok == "dpad_down") return 0xD0;
      if (tok == "left" || tok == "dpad_left") return 0xCB;
      if (tok == "right" || tok == "dpad_right") return 0xCD;
      if (tok.size() > 2 && tok[0] == '0' && tok[1] == 'x')
         return uint8_t(std::strtoul(tok.c_str(), nullptr, 16) & 0xFFu);
      return 0;
   }

   inline bool FillVirtualState(uint32_t user_index, XInputState* out)
   {
      auto& s = Get();
      s.xinput_calls.fetch_add(1, std::memory_order_relaxed);
      if (user_index != 0 || !out) return false;
      const std::lock_guard lock(s.mutex);
      if (!s.active) return false;
      std::memset(out, 0, sizeof(*out));
      out->dwPacketNumber = s.packet_num;
      out->Gamepad.wButtons = s.buttons;
      out->Gamepad.bLeftTrigger = uint8_t(std::clamp(s.lt, 0.f, 1.f) * 255.f);
      out->Gamepad.bRightTrigger = uint8_t(std::clamp(s.rt, 0.f, 1.f) * 255.f);
      out->Gamepad.sThumbLX = FloatToStick(s.lx);
      out->Gamepad.sThumbLY = FloatToStick(s.ly);
      out->Gamepad.sThumbRX = FloatToStick(s.rx);
      out->Gamepad.sThumbRY = FloatToStick(s.ry);
      return true;
   }

   inline uint32_t WINAPI HookedXInput13GetState(uint32_t user_index, XInputState* out)
   {
      if (FillVirtualState(user_index, out)) return 0; // ERROR_SUCCESS
      return Get().xinput13_hook.stdcall<uint32_t>(user_index, out);
   }

   inline uint32_t WINAPI HookedXInput14GetState(uint32_t user_index, XInputState* out)
   {
      if (FillVirtualState(user_index, out)) return 0; // ERROR_SUCCESS
      return Get().xinput14_hook.stdcall<uint32_t>(user_index, out);
   }

   inline HRESULT WINAPI HookedDIAcquire(void* self)
   {
      auto& s = Get();
      const HRESULT hr = s.di_acquire_hook.stdcall<HRESULT>(self);
      if (FAILED(hr))
      {
         const std::lock_guard lock(s.mutex);
         if (s.di_active) return S_OK; // Allow background key injection without OS foreground focus!
      }
      return hr;
   }

   // Invoked from CameraTools::HookedDIGetDeviceState (single shared DirectInput8 GetDeviceState hook)
   inline HRESULT OnDIKeyboardState(HRESULT hr, uint8_t* dst)
   {
      auto& s = Get();
      s.di_kbd_calls.fetch_add(1, std::memory_order_relaxed);
      const std::lock_guard lock(s.mutex);
      if (s.di_active)
      {
         if (FAILED(hr)) std::memset(dst, 0, 256);
         for (size_t i = 0; i < 256; i++)
            if (s.di_keys[i]) dst[i] = 0x80u;
         return S_OK;
      }
      return hr;
   }

   inline bool TryInstallDirectInputHooks(State& s)
   {
      HMODULE dinput8 = GetModuleHandleW(L"dinput8.dll");
      if (!dinput8) return false;

      using DirectInput8CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, void**, IUnknown*);
      auto fnCreate = reinterpret_cast<DirectInput8CreateFn>(GetProcAddress(dinput8, "DirectInput8Create"));
      if (!fnCreate) return false;

      // IID_IDirectInput8A = {BF798030-483A-4DA2-AA99-5D64ED369700}
      static constexpr GUID kIID_IDirectInput8A = { 0xBF798030, 0x483A, 0x4DA2, { 0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00 } };
      // GUID_SysKeyboard   = {6F1D2B61-D5A0-11CF-BFC7-444553540000}
      static constexpr GUID kGUID_SysKeyboard   = { 0x6F1D2B61, 0xD5A0, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };

      void* di = nullptr;
      if (FAILED(fnCreate(GetModuleHandleW(nullptr), 0x0800u, kIID_IDirectInput8A, &di, nullptr)) || !di)
         return false;

      auto** di_vt = *reinterpret_cast<void***>(di);
      using CreateDeviceFn = HRESULT(WINAPI*)(void*, REFGUID, void**, IUnknown*);
      using ReleaseFn = ULONG(WINAPI*)(void*);
      auto fnCreateDev = reinterpret_cast<CreateDeviceFn>(di_vt[3]);
      auto fnDiRelease = reinterpret_cast<ReleaseFn>(di_vt[2]);

      void* kbd = nullptr;
      bool acquire_ok = false;
      if (SUCCEEDED(fnCreateDev(di, kGUID_SysKeyboard, &kbd, nullptr)) && kbd)
      {
         auto** kbd_vt = *reinterpret_cast<void***>(kbd);
         void* fnAcquire = kbd_vt[7];
         auto fnKbdRelease = reinterpret_cast<ReleaseFn>(kbd_vt[2]);
         if (fnAcquire)
         {
            auto h1 = safetyhook::InlineHook::create(fnAcquire, reinterpret_cast<void*>(HookedDIAcquire), safetyhook::InlineHook::StartDisabled);
            if (h1)
            {
               s.di_acquire_hook = std::move(*h1);
               acquire_ok = static_cast<bool>(s.di_acquire_hook.enable());
               if (!acquire_ok) s.di_acquire_hook = {};
            }
         }
         fnKbdRelease(kbd);
      }
      fnDiRelease(di);

      const bool get_state_ok = CameraTools::EnsureDirectInputKeyboardHook();
      if (get_state_ok)
         CameraTools::di_kbd_callback.store(&OnDIKeyboardState, std::memory_order_release);
      return acquire_ok && get_state_ok;
   }

   inline void TryInstall()
   {
      auto& s = Get();
      if (s.installed || FrameSnapshot::root.empty()) return;
      if (!GetModuleHandleW(L"BLUE_REFLECTION.exe")) { s.installed = true; return; }
      s.installed = true;

      bool ok = false;
      if (HMODULE m13 = GetModuleHandleW(L"XINPUT1_3.dll"))
      {
         void* fn = reinterpret_cast<void*>(GetProcAddress(m13, MAKEINTRESOURCEA(2)));
         if (!fn) fn = reinterpret_cast<void*>(GetProcAddress(m13, "XInputGetState"));
         if (fn)
         {
            auto h = safetyhook::InlineHook::create(fn, reinterpret_cast<void*>(HookedXInput13GetState), safetyhook::InlineHook::StartDisabled);
            if (h)
            {
               s.xinput13_hook = std::move(*h);
               if (s.xinput13_hook.enable()) ok = true;
               else s.xinput13_hook = {};
            }
         }
      }
      if (HMODULE m14 = GetModuleHandleW(L"xinput1_4.dll"))
      {
         void* fn = reinterpret_cast<void*>(GetProcAddress(m14, "XInputGetState"));
         if (fn)
         {
            auto h = safetyhook::InlineHook::create(fn, reinterpret_cast<void*>(HookedXInput14GetState), safetyhook::InlineHook::StartDisabled);
            if (h)
            {
               s.xinput14_hook = std::move(*h);
               if (s.xinput14_hook.enable()) ok = true;
               else s.xinput14_hook = {};
            }
         }
      }
      s.hook_ok = ok;
      s.di_hook_ok = TryInstallDirectInputHooks(s);
      reshade::log::message(
         reshade::log::level::info,
         (std::string("Blue Reflection VirtualPad: XInput=") + (s.hook_ok ? "hooked" : "none") +
          ", DirectInput8=" + (s.di_hook_ok ? "hooked (background-safe)" : "none")).c_str());
   }

   inline void Set(float lx, float ly, float rx, float ry, uint16_t buttons, int duration_frames, float lt = 0.f, float rt = 0.f)
   {
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      s.lx = std::clamp(lx, -1.f, 1.f);
      s.ly = std::clamp(ly, -1.f, 1.f);
      s.rx = std::clamp(rx, -1.f, 1.f);
      s.ry = std::clamp(ry, -1.f, 1.f);
      s.lt = std::clamp(lt, 0.f, 1.f);
      s.rt = std::clamp(rt, 0.f, 1.f);
      s.buttons = buttons;
      s.remaining_frames = std::clamp(duration_frames, 1, 1800);
      s.active = true;
      s.packet_num++;

      // Keep CameraTools in sync so virtual right-stick & R3 drive CameraMath identically to a real Xbox pad
      CameraTools::virtual_pad_active = true;
      CameraTools::virtual_rx = s.rx;
      CameraTools::virtual_ry = s.ry;
      CameraTools::virtual_r3 = (buttons & 0x0080u) != 0;
   }

   inline bool SetKeys(const std::string& keys_csv, int duration_frames)
   {
      auto& s = Get();
      std::array<uint8_t, 256> next_keys = {};
      bool any = false;
      float rx = 0.f, ry = 0.f;
      bool r3 = false;

      size_t pos = 0;
      while (pos < keys_csv.size())
      {
         size_t next = keys_csv.find_first_of(",+|;", pos);
         std::string tok = (next == std::string::npos) ? keys_csv.substr(pos) : keys_csv.substr(pos, next - pos);
         const uint8_t dik = LookupDIK(tok);
         if (dik != 0)
         {
            next_keys[dik] = 1;
            any = true;
            if (dik == 0x14) ry = 1.f;       // T = CAMERA_UP
            else if (dik == 0x22) ry = -1.f; // G = CAMERA_DOWN
            else if (dik == 0x15) rx = 1.f;  // Y = CAMERA_RIGHT
            else if (dik == 0x13) rx = -1.f; // R = CAMERA_LEFT
            else if (dik == 0x23) r3 = true; // H = R3 Reset
         }
         if (next == std::string::npos) break;
         pos = next + 1;
      }

      const std::lock_guard lock(s.mutex);
      s.di_keys = next_keys;
      s.di_active = any;
      if (any)
      {
         s.remaining_frames = std::clamp(duration_frames, 1, 1800);
         if (rx != 0.f || ry != 0.f || r3)
         {
            CameraTools::virtual_pad_active = true;
            CameraTools::virtual_rx = rx;
            CameraTools::virtual_ry = ry;
            CameraTools::virtual_r3 = r3;
         }
      }
      return any;
   }

   inline void Release()
   {
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      s.active = false;
      s.di_active = false;
      s.di_keys.fill(0);
      s.remaining_frames = 0;
      s.lx = s.ly = s.rx = s.ry = s.lt = s.rt = 0.f;
      s.buttons = 0;
      s.packet_num++;
      CameraTools::virtual_pad_active = false;
      CameraTools::virtual_rx = CameraTools::virtual_ry = 0.f;
      CameraTools::virtual_r3 = false;
   }

   inline void TickPresent()
   {
      TryInstall();
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      if (!s.active && !s.di_active) return;
      // Emergency human override: pressing Escape immediately cancels any automated input
      if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0)
      {
         s.active = false; s.di_active = false; s.di_keys.fill(0);
         s.remaining_frames = 0; s.buttons = 0;
         s.lx = s.ly = s.rx = s.ry = s.lt = s.rt = 0.f;
         CameraTools::virtual_pad_active = false;
         CameraTools::virtual_rx = CameraTools::virtual_ry = 0.f;
         CameraTools::virtual_r3 = false;
         return;
      }
      if (s.remaining_frames > 0 && --s.remaining_frames == 0)
      {
         s.active = false;
         s.di_active = false;
         s.di_keys.fill(0);
         s.lx = s.ly = s.rx = s.ry = s.lt = s.rt = 0.f;
         s.buttons = 0;
         s.packet_num++;
         CameraTools::virtual_pad_active = false;
         CameraTools::virtual_rx = CameraTools::virtual_ry = 0.f;
         CameraTools::virtual_r3 = false;
      }
   }

   inline bool IsHooked() { return Get().hook_ok; }
   inline bool IsDIHooked() { return Get().di_hook_ok; }
   inline bool IsActive() { auto& s = Get(); const std::lock_guard lock(s.mutex); return s.active || s.di_active; }
   inline uint32_t GetDIKbdCalls() { return Get().di_kbd_calls.load(std::memory_order_relaxed); }
   inline uint32_t GetXInputCalls() { return Get().xinput_calls.load(std::memory_order_relaxed); }
}

#endif // DEVELOPMENT
