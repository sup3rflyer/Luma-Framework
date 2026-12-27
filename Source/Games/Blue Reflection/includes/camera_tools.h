#pragma once

#include "camera_math.h"
#ifndef BR_CAMERA_TOOLS_TEST // tests/camera_test.cpp has its own stand-ins for both
#include <safetyhook.hpp>
#include "culling_fix.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>

// Runtime byte-verified Camera & Free-Cam tools for Blue Reflection (2017 DX11):
//  - Installs lazily after SteamStub unpacks .text and ONLY inside BLUE_REFLECTION.exe after exact byte verification
//  - Hook 1 (BLUE_REFLECTION.exe+0xB338E, bytes: 48 83 C0 08 48 8B 54 24 68):
//      [rax+0x10..0x18] = float3 eyePos, [rax+0x20..0x28] = float3 lookAtPos
//      Supports Gameplay Zoom (down to full FPS 0.05x), Low-Angle Height Offset, Target Height Offset, and full 6-DOF Free Cam (F9).
//      Free Cam gamepad: LB/RB = zoom out/in, D-pad left/right = tilt, D-pad up/down = wider/narrower FOV, R3 = reset all three.
//  - Hook 2 (BLUE_REFLECTION.exe+0x4C8571, after verifying 14 bytes at +0x4C856B: F3 0F 10 44 24 48 F3 0F 59 05 D7 86 C5 00):
//      xmm0 = vertical FOV in radians (multiplied next by 0.5f at +0x1120C50). Supports smooth FOV Offset in degrees.
//  - Hook 3 (BLUE_REFLECTION.exe+0x86E883, after verifying 26 bytes at +0x86E87E): CameraCFieldMap derives its free-orbit yaw from
//      S_CAMERA::eye. rax = that eye, [rsp+0x30] = its orbit target. Hands it the eye from before our own changes.
//  - Hook 4 (BLUE_REFLECTION.exe+0x000AC1DE, after verifying 39 bytes at +0x000AC1D9): CameraCCostume::ApplyInput lower pitch clamp.
//      The international release changed CameraCCostume's lower pitch initializer (0x01104AC0 -> exe+0x0187F344) from DegToRad(-50)
//      to DegToRad(0), blocking downward tilt in the Dressing Room Model Viewer. Restores [this+0x324] = -m_maxPitch (-50 deg).
//  - Not every camera goes through hook 1: battles (CameraCPreset, 0x00865C90) write their pose elsewhere, and menus and loading screens
//      may have none. Whatever depends on it stops when it stays silent, see "PoseHookFreshness".
namespace CameraTools
{
   inline bool free_cam = false;
   inline bool unlock_low_angles = true;    // Dynamically unlocks the game's strict low-angle camera pitch clamp via right stick
   inline bool restore_dressing_room_tilt = true; // Restores original [-50, +50] deg vertical pitch in Dressing Room Model Viewer (clamped to 0 deg in international release)
   inline bool smooth_follow = true;        // Modern critically-damped camera follow ease-in/ease-out & subtle look-ahead
   inline float smooth_follow_strength = 0.65f; // 0 = off, 1 = cinematic silky follow
   inline bool cutscene_wiggle = false;     // Right stick looks around in cutscenes and glides back to the authored shot on release
   inline bool fix_stick_deadzones = true;  // Replaces game's sticky axial cross-deadzone on BOTH left & right sticks (fixes Common camera sticking!)
   inline bool dxr_collision = true;        // 16-ray DXR 1.1 frustum-envelope wall/floor/ceiling camera collision when DXR TLAS is active
   inline float free_cam_speed = 260.f;     // world units / sec (~2.6 m/s)
   inline float zoom_scale = 1.f;           // 0.05 (FPS close-up) .. 2.0
   inline float eye_height_offset = 0.f;    // negative = lower angles past floor clamp
   inline float target_height_offset = 0.f; // vertical look-at framing offset
   inline float fov_offset_deg = 0.f;       // -30 .. +45 degrees
   inline bool extended_far_clip = true;    // Extends S_CAMERA::zFar (up to 4 km) so distant mountains & horizons never clip out
   // DevIPC virtual controller override (lets automated tests drive camera stick input live!)
   inline bool virtual_pad_active = false;
   inline float virtual_rx = 0.f;
   inline float virtual_ry = 0.f;
   inline bool virtual_r3 = false;

   inline std::atomic<bool> installed = false;
   inline std::atomic<bool> cam_hook_ok = false;
   inline std::atomic<bool> fov_hook_ok = false;
   inline std::atomic<bool> pad_hook_ok = false;
   inline std::atomic<bool> yaw_hook_ok = false;
   inline std::atomic<bool> costume_pitch_hook_ok = false;
   inline std::atomic<bool> di_kbd_hook_ok = false;
   inline std::atomic<bool> event_check_ok = false;
   inline std::atomic<bool> game_tick_ok = false;  // The game's frame start time (exe+0x1B9BDE8) can be read
   inline std::atomic<bool> invert_flags_ok = false; // The game's Camera X/Y Invert settings (exe+0x1856854 / 0x1856850) can be read
   inline std::atomic<bool> cutscene_sync_active = false;
   inline std::atomic<bool> in_cutscene_last = false;
   inline std::atomic<bool> in_costume_preview = false;
   inline std::atomic<uint64_t> last_pad_input_ms = 0; // Updated on any real gamepad button/stick/trigger activity
   inline std::atomic<bool> block_game_controller = false;
   using DIKeyboardCallbackFn = HRESULT(*)(HRESULT orig_hr, uint8_t* keys256);
   inline std::atomic<DIKeyboardCallbackFn> di_kbd_callback = nullptr;
   inline thread_local bool in_internal_xinput_poll = false;
   inline std::atomic<uint32_t> active_calls = 0;
   inline std::atomic<uint32_t> cam_hits = 0;
   inline std::atomic<uint32_t> pose_hook_hits = 0;    // Every call of hook 1, also with a pose that we don't use
   inline std::atomic<bool> pose_hook_active = false;  // Hook 1 runs at the moment, updated once per present
   inline std::atomic<float> live_cam_dist = 320.f;
   inline std::atomic<float> live_vfov_rad = 0.78539816f;

   struct InternalXInputPollGuard
   {
      bool prev;
      InternalXInputPollGuard() : prev(in_internal_xinput_poll) { in_internal_xinput_poll = true; }
      ~InternalXInputPollGuard() { in_internal_xinput_poll = prev; }
   };

   struct ActiveCallGuard
   {
      ActiveCallGuard() { active_calls.fetch_add(1, std::memory_order_acquire); }
      ~ActiveCallGuard() { active_calls.fetch_sub(1, std::memory_order_release); }
   };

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
   using XInputGetStateFn = uint32_t(WINAPI*)(uint32_t, XInputState*);
   using FnGetEventMgr = void*(__fastcall*)(void*);
   using FnIsEventActive = uint8_t(__fastcall*)(void*);

   // Tells from the number of calls, once per present, whether a camera that we control is in use. False before the first call.
   // Faster displays than the game's own frame rate have presents without a call, hence the margin
   struct PoseHookFreshness
   {
      static constexpr uint32_t kStalePresents = 10;
      uint32_t last_hits = 0;
      uint32_t presents_since = kStalePresents;

      bool OnPresent(uint32_t hits)
      {
         if (hits != last_hits) presents_since = 0;
         else if (presents_since < kStalePresents) presents_since++;
         last_hits = hits;
         return presents_since < kStalePresents;
      }
   };

   struct State
   {
      safetyhook::MidHook cam_hook;
      safetyhook::MidHook fov_hook;
      safetyhook::MidHook pad_hook;
      safetyhook::MidHook yaw_hook;
      safetyhook::MidHook costume_pitch_hook;
      safetyhook::InlineHook di_get_state_hook;
      std::mutex di_init_mutex;
      uintptr_t exe_base = 0;
      float costume_orig_min_pitch = 0.f;
      FnGetEventMgr fn_get_event_mgr = nullptr;
      FnIsEventActive fn_is_event_active = nullptr;
      std::mutex mutex;
      bool has_game_cam = false;
      float game_eye[3] = {};
      float game_look[3] = {};
      bool free_initialized = false;
      float free_eye[3] = {};
      float free_yaw = 0.f;
      float free_pitch = 0.f;
      float free_zoom = 1.f;     // Optical magnification, 0.35 .. 4 (RB in, LB out)
      float free_fov_deg = 0.f;  // -35 .. +45 (D-pad up = wider)
      float free_roll_rad = 0.f; // -pi .. +pi (D-pad right = clockwise tilt)
      float free_up[4] = { 0.f, 1.f, 0.f, 0.f }; // Handed to the game's up-vector setter by pointer (see OnCameraHook)
      bool prev_pad_r3 = false;
      bool has_player_pos = false;
      float player_pos[3] = {};
      // Modern critically-damped follow camera smoother (gameplay only, instant snap on cuts/cutscenes)
      CameraMath::FollowSmoothState follow_smooth;
      // Live dynamic low-angle camera pitch unlock state (auto-detects Y-invert polarity!)
      CameraMath::OrbitState orbit;
      CameraMath::CutsceneWiggleState cutscene_wiggle;
      alignas(16) float cutscene_up[4] = {}; // Handed to the game's up-vector setter by pointer, like free_up
      // Camera time step, and the smoothing state from before this game frame's first pose (a second pose starts over from it)
      CameraMath::PoseClock clock;
      // Keeps our pose out of the game's own yaw, and tells the player's rotation apart from the camera's travel
      CameraMath::PoseFeedback feedback;
      CameraMath::OrbitStepTracker orbit_step;
      alignas(16) float readback_eye[4] = {}; // Handed to the game by pointer (see OnFieldYawHook)
      int64_t qpc_freq = 0;
      struct FrameStart
      {
         CameraMath::FollowSmoothState follow_smooth;
         CameraMath::OrbitState orbit;
         CameraMath::CutsceneWiggleState cutscene_wiggle;
         float smooth_coll_offset[3] = {};
         float probe_desired_eye[3] = {};
         bool has_probe = false;
      } frame_start;
      // DXR 16-ray 3D camera collision bridge (probe desired_eye -> smooth readback delta)
      bool has_probe = false;
      bool has_prev_probe = false;
      float probe_orig_look[3] = {};
      float probe_game_eye[3] = {};
      float probe_desired_eye[3] = {};
      float probe_prev_desired[3] = {};
      float probe_issued_desired[3] = {};
      bool has_dxr_coll = false;
      float dxr_safe_eye[3] = {};
      float dxr_coll_delta[3] = {};
      float dxr_wall_frac = 1.f;
      float smooth_coll_offset[3] = {};
      uint32_t dxr_coll_age = 999;
      // XInput state (loaded dynamically so no extra link library is required)
      HMODULE xinput_dll = nullptr;
      XInputGetStateFn xinput_get_state = nullptr;
      bool xinput_tried = false;
      uint64_t xinput_retry_tick[4] = {};
      uint32_t last_xinput_packet = 0;
      bool has_xinput_packet = false;
      float pad_lx = 0.f, pad_ly = 0.f, pad_rx = 0.f, pad_ry = 0.f, pad_lt = 0.f, pad_rt = 0.f;
      float raw_lx = 0.f, raw_ly = 0.f, raw_rx = 0.f, raw_ry = 0.f;
      bool has_xinput_pad = false;
      bool pad_lb = false, pad_rb = false, pad_l3 = false, pad_r3 = false;
      bool pad_start = false, pad_b = false;
      bool pad_up = false, pad_down = false, pad_left = false, pad_right = false;
      float last_dt = 1.f / 60.f; // Present to present: free cam, interface, and the camera's fallback
      bool prev_f9 = false;
      bool prev_pad_freecam_combo = false;
      bool wait_freecam_combo_release = false;
      uint32_t present_count = 0;
      PoseHookFreshness pose_freshness; // Only used by the thread that presents
      std::chrono::steady_clock::time_point last_tick = std::chrono::steady_clock::now();
      std::string status = "Waiting for game frame...";

      void ResetFreeLens()
      {
         free_zoom = 1.f;
         free_fov_deg = 0.f;
         free_roll_rad = 0.f;
      }
   };

   inline void NormalizeStickRadial(int16_t raw_x, int16_t raw_y, float& out_x, float& out_y, float deadzone = 0.12f)
   {
      const float x = std::clamp(float(raw_x) / 32767.f, -1.f, 1.f);
      const float y = std::clamp(float(raw_y) / 32767.f, -1.f, 1.f);
      const float mag = std::sqrt(x * x + y * y);
      if (mag <= deadzone) { out_x = out_y = 0.f; return; }
      const float scaled = std::clamp((mag - deadzone) / (1.f - deadzone), 0.f, 1.f);
      out_x = (x / mag) * scaled;
      out_y = (y / mag) * scaled;
   }

   inline void PollGamepad(State& s)
   {
      if (!s.xinput_tried)
      {
         s.xinput_tried = true;
         s.xinput_dll = LoadLibraryW(L"xinput1_4.dll");
         if (!s.xinput_dll) s.xinput_dll = LoadLibraryW(L"xinput1_3.dll");
         if (!s.xinput_dll) s.xinput_dll = LoadLibraryW(L"xinput9_1_0.dll");
         if (s.xinput_dll)
            s.xinput_get_state = reinterpret_cast<XInputGetStateFn>(GetProcAddress(s.xinput_dll, "XInputGetState"));
      }
      float lx = 0.f, ly = 0.f, rx = 0.f, ry = 0.f, lt = 0.f, rt = 0.f;
      float rlx = 0.f, rly = 0.f, rrx = 0.f, rry = 0.f;
      bool has_pad = false;
      bool lb = false, rb = false, l3 = false, r3 = false, btn_start = false, btn_b = false;
      bool d_up = false, d_down = false, d_left = false, d_right = false;
      if (s.xinput_get_state)
      {
         const InternalXInputPollGuard poll_guard;
         const uint64_t now_ms = GetTickCount64();
         for (uint32_t i = 0; i < 4; i++)
         {
            // Back off disconnected XInput slots for at least 1000 ms so empty slots aren't polled every frame. Each has a different wait, so they aren't all retried in the same frame
            if (!virtual_pad_active && s.xinput_retry_tick[i] != 0u && now_ms < s.xinput_retry_tick[i])
               continue;

            XInputState xs = {};
            if (s.xinput_get_state(i, &xs) == 0)
            {
               s.xinput_retry_tick[i] = 0u;
               has_pad = true;
               rlx = std::clamp(float(xs.Gamepad.sThumbLX) / 32767.f, -1.f, 1.f);
               rly = std::clamp(float(xs.Gamepad.sThumbLY) / 32767.f, -1.f, 1.f);
               rrx = std::clamp(float(xs.Gamepad.sThumbRX) / 32767.f, -1.f, 1.f);
               rry = std::clamp(float(xs.Gamepad.sThumbRY) / 32767.f, -1.f, 1.f);
               NormalizeStickRadial(xs.Gamepad.sThumbLX, xs.Gamepad.sThumbLY, lx, ly, 0.12f);
               NormalizeStickRadial(xs.Gamepad.sThumbRX, xs.Gamepad.sThumbRY, rx, ry, 0.12f);
               lt = xs.Gamepad.bLeftTrigger > 25 ? float(xs.Gamepad.bLeftTrigger - 25) / 230.f : 0.f;
               rt = xs.Gamepad.bRightTrigger > 25 ? float(xs.Gamepad.bRightTrigger - 25) / 230.f : 0.f;
               lb = (xs.Gamepad.wButtons & 0x0100u) != 0;
               rb = (xs.Gamepad.wButtons & 0x0200u) != 0;
               l3 = (xs.Gamepad.wButtons & 0x0040u) != 0;
               r3 = (xs.Gamepad.wButtons & 0x0080u) != 0;
               btn_start = (xs.Gamepad.wButtons & 0x0010u) != 0;
               btn_b = (xs.Gamepad.wButtons & 0x2000u) != 0;
               d_up = (xs.Gamepad.wButtons & 0x0001u) != 0;
               d_down = (xs.Gamepad.wButtons & 0x0002u) != 0;
               d_left = (xs.Gamepad.wButtons & 0x0004u) != 0;
               d_right = (xs.Gamepad.wButtons & 0x0008u) != 0;
               const bool pad_active = xs.Gamepad.wButtons != 0 ||
                                       xs.Gamepad.bLeftTrigger > 30 || xs.Gamepad.bRightTrigger > 30 ||
                                       std::fabs(rlx) > 0.18f || std::fabs(rly) > 0.18f ||
                                       std::fabs(rrx) > 0.18f || std::fabs(rry) > 0.18f;
               if (pad_active && (!s.has_xinput_packet || xs.dwPacketNumber != s.last_xinput_packet || xs.Gamepad.wButtons != 0 || lt > 0.1f || rt > 0.1f))
                  last_pad_input_ms.store(now_ms, std::memory_order_relaxed);
               s.last_xinput_packet = xs.dwPacketNumber;
               s.has_xinput_packet = true;
               break;
            }
            s.xinput_retry_tick[i] = now_ms + 1000u + i * 250u;
         }
      }
      if (virtual_pad_active)
      {
         rx = rrx = std::clamp(virtual_rx, -1.f, 1.f);
         ry = rry = std::clamp(virtual_ry, -1.f, 1.f);
         r3 = virtual_r3;
      }
      const std::lock_guard lock(s.mutex);
      s.pad_lx = lx; s.pad_ly = ly; s.pad_rx = rx; s.pad_ry = ry;
      s.raw_lx = rlx; s.raw_ly = rly; s.raw_rx = rrx; s.raw_ry = rry; s.has_xinput_pad = has_pad;
      s.pad_lt = lt; s.pad_rt = rt; s.pad_lb = lb; s.pad_rb = rb; s.pad_l3 = l3; s.pad_r3 = r3;
      s.pad_start = btn_start; s.pad_b = btn_b;
      s.pad_up = d_up; s.pad_down = d_down; s.pad_left = d_left; s.pad_right = d_right;
   }

   inline State& Get()
   {
      static State& s = *new State();
      return s;
   }

   inline bool GetRawLeftStick(float& out_lx, float& out_ly)
   {
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      if (!s.has_xinput_pad) return false;
      out_lx = s.raw_lx;
      out_ly = s.raw_ly;
      return true;
   }

   inline void GetQoLPadState(float& out_rt, bool& out_rb, bool& out_l3, bool& out_r3, bool& out_start, bool& out_b)
   {
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      out_rt = s.pad_rt;
      out_rb = s.pad_rb;
      out_l3 = s.pad_l3;
      out_r3 = s.pad_r3;
      out_start = s.pad_start;
      out_b = s.pad_b;
   }

   inline bool GetPlayerPos(float out_pos[3])
   {
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      if (!s.has_player_pos) return false;
      std::memcpy(out_pos, s.player_pos, 12);
      return true;
   }

   inline bool VerifyReadableBytes(const uint8_t* addr, const uint8_t* expected, size_t len)
   {
      if (!addr || !expected || len == 0) return false;
      MEMORY_BASIC_INFORMATION mbi = {};
      if (VirtualQuery(addr, &mbi, sizeof(mbi)) == 0) return false;
      if (mbi.State != MEM_COMMIT) return false;
      if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
      const DWORD p = mbi.Protect & 0xFF;
      if (p != PAGE_EXECUTE_READ && p != PAGE_EXECUTE_READWRITE && p != PAGE_EXECUTE_WRITECOPY && p != PAGE_READONLY && p != PAGE_READWRITE)
         return false;
      const uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
      const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
      if (a > end || len > end - a) return false;
      return std::memcmp(addr, expected, len) == 0;
   }

   inline bool IsNativeCutscene(const State& s, uintptr_t caller_rva)
   {
      // CameraCManual (0x00874025, scripted/cutscene cameras) & CameraCCostume (0x000AC3F4, costume preview)
      if (caller_rva == 0x00874025u || caller_rva == 0x000AC3F4u) return true;
      // 30 FPS letterboxed cutscenes (SyncInterval >= 2)
      if (cutscene_sync_active.load(std::memory_order_relaxed)) return true;
      // Native EventManager::IsEventActive() (covers 60 FPS dialogue & in-world scripted events too)
      if (event_check_ok.load(std::memory_order_acquire) && s.exe_base && s.fn_get_event_mgr && s.fn_is_event_active)
      {
         void* const app_mgr = *reinterpret_cast<void* const*>(s.exe_base + 0x0187F358u);
         if (app_mgr && *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(app_mgr) + 0x20u))
         {
            void* const ev_mgr = s.fn_get_event_mgr(app_mgr);
            if (ev_mgr && *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(ev_mgr) + 0x08u))
               return s.fn_is_event_active(ev_mgr) != 0u;
         }
      }
      return false;
   }

   __declspec(noinline) inline bool TryReadLivePlayerChestPos(uintptr_t exe_base, float out_chest[3]) noexcept
   {
      if (!exe_base) return false;
      __try
      {
         const uintptr_t fmworld = *reinterpret_cast<const uintptr_t*>(exe_base + 0x01B6FEB8u);
         if (fmworld < 0x10000u) return false;
         const uintptr_t fmplayer = *reinterpret_cast<const uintptr_t*>(fmworld + 0x7C0u);
         if (fmplayer < 0x10000u) return false;
         if (*reinterpret_cast<const uintptr_t*>(fmplayer) != exe_base + 0x01371628u) return false; // Verify FMPlayer vtable
         const auto* const pos = reinterpret_cast<const float*>(fmplayer + 0xA8u);
         const float px = pos[0], py = pos[1], pz = pos[2];
         if (!std::isfinite(px) || !std::isfinite(py) || !std::isfinite(pz)) return false;
         out_chest[0] = px;
         out_chest[1] = py + 110.f; // Hinako chest/shoulder pivot height
         out_chest[2] = pz;
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   inline bool ReadLivePlayerChestPos(uintptr_t exe_base, float out_chest[3])
   {
      return TryReadLivePlayerChestPos(exe_base, out_chest);
   }

   // CameraCFieldMap drives both the fixed school rooms and the freely orbiting Common. FieldPreStick (0x0086E540) only feeds
   // the right stick into its rotation when BOTH *(this->[+0x4B8] + 0x54) != 0 AND *(this + 0x4C0) != 0.
   // Its pose call returns to 0x0086DF59, where `this` still sits in the caller's home slot [rsp+0x1D0].
   // Returns 1 = free orbit, 0 = fixed/rail, -1 = unknown (another controller or an unexpected layout).
   __declspec(noinline) inline int TryReadNativeFreeOrbit(uintptr_t exe_base, uintptr_t hook_rsp) noexcept
   {
      if (!exe_base || hook_rsp < 0x10000u) return -1;
      __try
      {
         // Return address is at hook_rsp + 0x48, so the caller's rsp was hook_rsp + 0x50
         const uintptr_t self = *reinterpret_cast<const uintptr_t*>(hook_rsp + 0x50u + 0x1D0u);
         if (self < 0x10000u || *reinterpret_cast<const uintptr_t*>(self) != exe_base + 0x013C4C68u) return -1; // CameraCFieldMap vtable
         if (*reinterpret_cast<const uint8_t*>(self + 0x4C0u) == 0u) return 0;
         const uintptr_t area = *reinterpret_cast<const uintptr_t*>(self + 0x4B8u);
         if (area < 0x10000u) return -1;
         return *reinterpret_cast<const uint8_t*>(area + 0x54u) != 0u ? 1 : 0;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
   }

   inline int ReadNativeFreeOrbit(uintptr_t exe_base, uintptr_t caller_rva, uintptr_t hook_rsp)
   {
      if (!exe_base || caller_rva != 0x0086DF59u) return -1;
      return TryReadNativeFreeOrbit(exe_base, hook_rsp);
   }

   // Live in-game Camera X-Invert (0x000B1D20 -> exe+0x1856854) and Camera Y-Invert (0x000B1D30 -> exe+0x1856850) settings.
   // Returns 0 = Normal, 1 = Inverted, -1 = unknown.
   inline void ReadNativeInvertFlags(const State& s, int& out_invert_x, int& out_invert_y)
   {
      out_invert_x = -1;
      out_invert_y = -1;
      if (!invert_flags_ok.load(std::memory_order_acquire) || !s.exe_base) return;
      out_invert_y = (*reinterpret_cast<const volatile uint32_t*>(s.exe_base + 0x01856850u) != 0u) ? 1 : 0;
      out_invert_x = (*reinterpret_cast<const volatile uint32_t*>(s.exe_base + 0x01856854u) != 0u) ? 1 : 0;
   }

   // The time step the game itself gave the field camera for this pose. 0x0086DB60(this, dt, ...) keeps it in its home slot
   // [rsp+0x1D8], right behind the `this` that ReadNativeFreeOrbit has already checked. Returns < 0 when unknown.
   inline float ReadNativeCameraStep(int native_free_orbit, uintptr_t hook_rsp)
   {
      return native_free_orbit >= 0 ? *reinterpret_cast<const float*>(hook_rsp + 0x50u + 0x1D8u) : -1.f;
   }

   // The up vector the game is about to set: 4th argument of its pose call (0x000B3320 saves r9 to [rsp+0x20], [hook_rsp+0x68] by then).
   // The caller being recognised proves the stack layout.
   __declspec(noinline) inline bool TryReadCameraUp(uintptr_t hook_rsp, float out_up[3]) noexcept
   {
      if (hook_rsp < 0x10000u) return false;
      __try
      {
         const auto* const up = *reinterpret_cast<const float* const*>(hook_rsp + 0x68u);
         if (reinterpret_cast<uintptr_t>(up) < 0x10000u) return false;
         const float x = up[0], y = up[1], z = up[2];
         const float len2 = x * x + y * y + z * z;
         if (!std::isfinite(len2) || len2 < 1e-6f) return false;
         out_up[0] = x; out_up[1] = y; out_up[2] = z;
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   inline bool ReadCameraUp(uintptr_t caller_rva, uintptr_t hook_rsp, float out_up[3])
   {
      if (caller_rva == 0) return false;
      return TryReadCameraUp(hook_rsp, out_up);
   }

   // The field camera's current yaw (GetYaw 0x0087C780), pitch (GetPitch 0x0087C370), and native pitch clamp bounds
   // ([self+0x6D4] min, [self+0x6D0] max checked in FieldApplyYawPitch 0x0086DAEB..0x0086DB22), in radians.
   inline void ReadNativeOrbitAngles(uintptr_t hook_rsp, float& yaw, float& pitch, float& min_pitch, float& max_pitch, bool& has_bounds)
   {
      const uintptr_t self = *reinterpret_cast<const uintptr_t*>(hook_rsp + 0x50u + 0x1D0u); // Checked by ReadNativeFreeOrbit (readable 0x6DC)
      yaw = *reinterpret_cast<const float*>(self + 0x40u);
      pitch = *reinterpret_cast<const float*>(self + 0xA8u);
      max_pitch = *reinterpret_cast<const float*>(self + 0x6D0u);
      min_pitch = *reinterpret_cast<const float*>(self + 0x6D4u);
      has_bounds = std::isfinite(pitch) && std::isfinite(min_pitch) && std::isfinite(max_pitch) &&
                   min_pitch >= -1.6f && max_pitch <= 1.6f && max_pitch > min_pitch + 0.01f;
   }

   // CameraCFieldMap's free orbit, right before it turns S_CAMERA::eye (rax) into its yaw
   inline void OnFieldYawHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (ctx.rax < 0x10000) return;
      const auto* const eye = reinterpret_cast<const float*>(ctx.rax);
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      std::memcpy(s.readback_eye, eye, 16);
      if (s.feedback.Restore(ctx.rax - 0x10u, eye, s.readback_eye))
         ctx.rax = reinterpret_cast<uintptr_t>(s.readback_eye);
      s.orbit_step.OnReadBack(s.readback_eye, reinterpret_cast<const float*>(ctx.rsp + 0x30u));
   }

   // When the game started its current frame, on the performance counter. 0x00B9D120 measures its step against this value and
   // then stores it once per frame, for every camera. Returns 0 when unknown.
   inline int64_t ReadGameFrameTick(const State& s)
   {
      if (!game_tick_ok.load(std::memory_order_acquire)) return 0;
      const int64_t tick = *reinterpret_cast<const volatile int64_t*>(s.exe_base + 0x01B9BDE8u);
      LARGE_INTEGER now = {};
      QueryPerformanceCounter(&now);
      return tick > 0 && tick <= now.QuadPart && now.QuadPart - tick < s.qpc_freq * 10 ? tick : 0; // Rejects any other clock
   }

   inline void OnCameraHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      pose_hook_hits.fetch_add(1, std::memory_order_relaxed);
      if (ctx.rax < 0x10000) return;
      auto* const cam = reinterpret_cast<float*>(ctx.rax);
      float* const eye = cam + 4;  // +0x10
      float* const look = cam + 8; // +0x20
      if (!std::isfinite(eye[0]) || !std::isfinite(eye[1]) || !std::isfinite(eye[2]) ||
          !std::isfinite(look[0]) || !std::isfinite(look[1]) || !std::isfinite(look[2]))
         return;

      cam_hits.fetch_add(1, std::memory_order_relaxed);
      // Extend ktgl::S_CAMERA::zFar directly (+0x140=zNear, +0x144=zFar, +0x148=halfFovY, +0x14C=aspect)
      // so mProj, vD2Z (0x76FAB128 blouse), vP2V (heightfog), SkinSSS, RLR, and frustum culling stay 100% in sync!
      if (extended_far_clip)
      {
         const float zn = cam[0x140 / 4];
         const float zf = cam[0x144 / 4];
         const float hf = cam[0x148 / 4];
         const float ar = cam[0x14C / 4];
         if (std::isfinite(zn) && zn >= 1.f && zn <= 500.f &&
             std::isfinite(zf) && zf >= 5000.f && zf < 400000.f &&
             std::isfinite(hf) && hf > 0.05f && hf < 1.5f &&
             std::isfinite(ar) && ar > 0.4f && ar < 5.0f)
         {
            const float target_far = (std::min)(400000.f, zn * 8000.f);
            if (target_far > zf) cam[0x144 / 4] = target_far;
         }
      }
      CullingFix::SyncFreeCamRailWalls(free_cam);
      auto& s = Get();

      uintptr_t caller_rva = 0;
      if (s.exe_base && ctx.rsp >= 0x10000)
      {
         const uintptr_t ret_addr = *reinterpret_cast<const uintptr_t*>(ctx.rsp + 0x48u);
         if (ret_addr > s.exe_base && ret_addr - s.exe_base < 0x02005000u)
            caller_rva = ret_addr - s.exe_base;
      }
      in_costume_preview.store(caller_rva == 0x000AC3F4u, std::memory_order_relaxed);
      const bool in_cutscene = IsNativeCutscene(s, caller_rva);
      in_cutscene_last.store(in_cutscene, std::memory_order_relaxed);
      float live_player_chest[3] = {};
      const bool got_player = ReadLivePlayerChestPos(s.exe_base, live_player_chest);
      const int native_free_orbit = ReadNativeFreeOrbit(s.exe_base, caller_rva, ctx.rsp);
      const float native_dt = ReadNativeCameraStep(native_free_orbit, ctx.rsp);
      const int64_t game_tick = ReadGameFrameTick(s);

      const std::lock_guard lock(s.mutex);
      const CameraMath::PoseClock::Step step = s.clock.Advance(game_tick, s.qpc_freq, native_dt, s.last_dt);
      if (step.repeat)
      {
         s.follow_smooth = s.frame_start.follow_smooth;
         s.orbit = s.frame_start.orbit;
         s.cutscene_wiggle = s.frame_start.cutscene_wiggle;
         std::memcpy(s.smooth_coll_offset, s.frame_start.smooth_coll_offset, 12);
         std::memcpy(s.probe_desired_eye, s.frame_start.probe_desired_eye, 12);
         s.has_probe = s.frame_start.has_probe;
      }
      else
      {
         s.frame_start.follow_smooth = s.follow_smooth;
         s.frame_start.orbit = s.orbit;
         s.frame_start.cutscene_wiggle = s.cutscene_wiggle;
         std::memcpy(s.frame_start.smooth_coll_offset, s.smooth_coll_offset, 12);
         std::memcpy(s.frame_start.probe_desired_eye, s.probe_desired_eye, 12);
         s.frame_start.has_probe = s.has_probe;
      }
      std::memcpy(s.game_eye, eye, 12);
      std::memcpy(s.game_look, look, 12);
      s.has_game_cam = true;
      s.has_player_pos = got_player;
      if (got_player) std::memcpy(s.player_pos, live_player_chest, 12);
      float native_yaw = 0.f, native_pitch = 0.f, native_min_pitch = 0.f, native_max_pitch = 0.f;
      bool has_native_pitch_bounds = false;
      if (native_free_orbit == 1) ReadNativeOrbitAngles(ctx.rsp, native_yaw, native_pitch, native_min_pitch, native_max_pitch, has_native_pitch_bounds);
      int native_invert_x = -1, native_invert_y = -1;
      ReadNativeInvertFlags(s, native_invert_x, native_invert_y);
      const CameraMath::OrbitStep orbit_step = s.orbit_step.Take(native_free_orbit == 1, native_yaw, native_pitch, step.repeat);

      if (free_cam)
      {
         s.follow_smooth.Reset();
         s.cutscene_wiggle = {};
         if (!s.free_initialized)
         {
            std::memcpy(s.free_eye, eye, 12);
            const float dx = look[0] - eye[0], dy = look[1] - eye[1], dz = look[2] - eye[2];
            const float horiz = std::sqrt(dx * dx + dz * dz);
            s.free_yaw = std::atan2(dx, dz);
            s.free_pitch = std::atan2(dy, (std::max)(horiz, 1e-4f));
            s.free_initialized = true;
         }
         const float cp = std::cos(s.free_pitch), sp = std::sin(s.free_pitch);
         const float sy = std::sin(s.free_yaw), cy = std::cos(s.free_yaw);
         eye[0] = s.free_eye[0];
         eye[1] = s.free_eye[1];
         eye[2] = s.free_eye[2];
         look[0] = s.free_eye[0] + sy * cp * 200.f;
         look[1] = s.free_eye[1] + sp * 200.f;
         look[2] = s.free_eye[2] + cy * cp * 200.f;
         // S_CAMERA::up is at [rax+0x30], but the game copies it there right AFTER this hook (0x004C7050) from the pointer in
         // [rsp+0x68], which the displaced `mov rdx, [rsp+0x68]` is about to load. Writing [rax+0x30] here would be lost, so
         // point that argument slot at our own vector instead. The game passes its own up on every call, so nothing lingers.
         // Only when the caller was recognised, which proves the stack layout.
         if (caller_rva != 0)
         {
            CameraMath::FreeCamUp(s.free_yaw, s.free_pitch, s.free_roll_rad, s.free_up);
            s.free_up[3] = 0.f;
            *reinterpret_cast<uintptr_t*>(ctx.rsp + 0x68u) = reinterpret_cast<uintptr_t>(s.free_up);
         }
         s.smooth_coll_offset[0] = s.smooth_coll_offset[1] = s.smooth_coll_offset[2] = 0.f;
         s.has_dxr_coll = false;
         s.has_prev_probe = false;
         live_cam_dist.store(200.f, std::memory_order_relaxed);
         s.feedback.Publish(ctx.rax, s.game_eye, eye);
         return;
      }

      s.free_initialized = false;

      // Apply modern critically-damped follow camera ease-in/ease-out smoothing before orbit/wiggle
      {
         CameraMath::FollowSmoothParams fp;
         // Without the read-back hook a lagging eye would slow the Common's rotation to a crawl
         fp.enabled = smooth_follow && (native_free_orbit != 1 || yaw_hook_ok.load(std::memory_order_relaxed));
         fp.strength = smooth_follow_strength;
         fp.dt = step.dt;
         fp.is_cutscene = in_cutscene;
         fp.orbit = orbit_step;
         CameraMath::ApplyFollowSmoothing(s.follow_smooth, fp, eye, look);
      }

      const float smoothed_eye[3] = { eye[0], eye[1], eye[2] };
      const float smoothed_look[3] = { look[0], look[1], look[2] };

      CameraMath::OrbitParams op;
      op.unlock_low_angles = unlock_low_angles && !in_cutscene;
      op.zoom_scale = in_cutscene ? 1.f : zoom_scale;
      op.eye_height_offset = in_cutscene ? 0.f : eye_height_offset;
      op.target_height_offset = in_cutscene ? 0.f : target_height_offset;
      op.pad_rx = s.pad_rx;
      op.pad_ry = s.pad_ry;
      op.pad_r3 = s.pad_r3;
      op.dt = step.dt;
      op.has_player_pos = got_player;
      if (got_player) std::memcpy(op.player_pos, live_player_chest, 12);
      // s.game_* were captured before smoothing: scene detection must see the game's true camera
      op.has_raw_game = true;
      std::memcpy(op.raw_game_eye, s.game_eye, 12);
      std::memcpy(op.raw_game_look, s.game_look, 12);
      op.native_free_orbit = native_free_orbit;
      op.native_invert_x = native_invert_x;
      op.native_invert_y = native_invert_y;
      op.has_native_pitch_bounds = has_native_pitch_bounds;
      op.native_pitch = native_pitch;
      op.native_min_pitch = native_min_pitch;
      op.native_max_pitch = native_max_pitch;
      CameraMath::ApplyOrbitStep(s.orbit, op, eye, look);

      {
         CameraMath::CutsceneWiggleParams wp;
         wp.active = cutscene_wiggle && in_cutscene && caller_rva != 0x000AC3F4u; // The costume preview counts as a cutscene, but reads its eye back
         // Raw stick: pad_rx/ry already had a deadzone, a second one on top would swallow a quarter of the stick's way
         wp.pad_rx = s.raw_rx;
         wp.pad_ry = s.raw_ry;
         wp.pad_r3 = s.pad_r3;
         wp.dt = step.dt;
         float up[3] = {};
         const bool has_up = wp.active && ReadCameraUp(caller_rva, ctx.rsp, up);
         if (!has_up) up[1] = 1.f;
         if (CameraMath::ApplyCutsceneWiggle(s.cutscene_wiggle, wp, eye, look, up) && has_up)
         {
            // The game's own vector stays untouched, see the free cam above
            std::memcpy(s.cutscene_up, up, 12);
            *reinterpret_cast<uintptr_t*>(ctx.rsp + 0x68u) = reinterpret_cast<uintptr_t>(s.cutscene_up);
         }
      }

      // Detect camera cuts (> 150 cm jump in desired_eye) and reset smooth collision offset immediately
      if (s.has_probe)
      {
         const float cdx = eye[0] - s.probe_desired_eye[0];
         const float cdy = eye[1] - s.probe_desired_eye[1];
         const float cdz = eye[2] - s.probe_desired_eye[2];
         if (cdx * cdx + cdy * cdy + cdz * cdz > 150.f * 150.f)
         {
            s.smooth_coll_offset[0] = s.smooth_coll_offset[1] = s.smooth_coll_offset[2] = 0.f;
            s.dxr_coll_delta[0] = s.dxr_coll_delta[1] = s.dxr_coll_delta[2] = 0.f;
            s.has_dxr_coll = false;
            s.has_prev_probe = false;
            s.dxr_coll_age = 999;
         }
         else
         {
            std::memcpy(s.probe_prev_desired, s.probe_desired_eye, 12);
            s.has_prev_probe = true;
         }
      }

      // Publish desired post-orbit camera pose for DXR 16-ray 3D frustum-envelope collision probe
      std::memcpy(s.probe_orig_look, smoothed_look, 12);
      std::memcpy(s.probe_game_eye, smoothed_eye, 12);
      std::memcpy(s.probe_desired_eye, eye, 12);
      s.has_probe = true;

      // Apply smooth DXR 3D collision whenever an orbit/zoom/height/FOV offset is active and DXR probe is fresh (never in cutscenes)
      const bool has_offset = (std::fabs(s.orbit.extra_elev_rad) > 1e-3f) ||
                              (std::fabs(s.orbit.extra_yaw_rad) > 1e-3f) ||
                              (std::fabs(zoom_scale - 1.f) > 1e-3f) ||
                              (std::fabs(eye_height_offset) > 1e-2f) ||
                              (std::fabs(target_height_offset) > 1e-2f);
      const bool coll_active = !in_cutscene && dxr_collision && s.has_dxr_coll && s.dxr_coll_age < 8 &&
                               (has_offset || std::fabs(fov_offset_deg) > 1.f);
      const float dt = step.dt;
      if (coll_active)
      {
         const float* tgt = s.dxr_coll_delta;
         const float tgt_len2 = tgt[0] * tgt[0] + tgt[1] * tgt[1] + tgt[2] * tgt[2];
         const float cur_len2 = s.smooth_coll_offset[0] * s.smooth_coll_offset[0] +
                                s.smooth_coll_offset[1] * s.smooth_coll_offset[1] +
                                s.smooth_coll_offset[2] * s.smooth_coll_offset[2];
         // Fast pull-in when hitting a wall/pillar (never clip), gentle ease-out when leaving cover (zero jitter)
         const float rate = (tgt_len2 > cur_len2) ? 18.f : 9.f;
         const float alpha = 1.f - std::exp(-rate * dt);
         for (int i = 0; i < 3; i++)
            s.smooth_coll_offset[i] += (tgt[i] - s.smooth_coll_offset[i]) * alpha;
      }
      else
      {
         // Smoothly decay collision offset toward 0 instead of snapping
         const float alpha = 1.f - std::exp(-10.f * dt);
         for (int i = 0; i < 3; i++)
         {
            s.smooth_coll_offset[i] *= (1.f - alpha);
            if (std::fabs(s.smooth_coll_offset[i]) < 1e-3f) s.smooth_coll_offset[i] = 0.f;
         }
      }
      eye[0] += s.smooth_coll_offset[0];
      eye[1] += s.smooth_coll_offset[1];
      eye[2] += s.smooth_coll_offset[2];
      s.feedback.Publish(ctx.rax, s.game_eye, eye);

      // Publish final post-orbit/zoom/collision eye-to-look distance for Camera Fade-Sphere sizing
      {
         const float ddx = look[0] - eye[0], ddy = look[1] - eye[1], ddz = look[2] - eye[2];
         const float dist = std::sqrt(ddx * ddx + ddy * ddy + ddz * ddz);
         if (std::isfinite(dist) && dist > 10.f && dist < 5000.f)
            live_cam_dist.store(dist, std::memory_order_relaxed);
      }
   }

   inline bool GetDxrCollisionProbe(float orig_look[3], float game_eye[3], float desired_eye[3], float& vfov_rad)
   {
      if (!dxr_collision || free_cam || !pose_hook_active.load(std::memory_order_relaxed)) return false; // Without the hook the pose is an old one
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      if (!s.has_probe) return false;
      std::memcpy(orig_look, s.probe_orig_look, 12);
      std::memcpy(game_eye, s.probe_game_eye, 12);
      float pred[3] = { s.probe_desired_eye[0], s.probe_desired_eye[1], s.probe_desired_eye[2] };
      if (s.has_prev_probe)
      {
         const float vx = s.probe_desired_eye[0] - s.probe_prev_desired[0];
         const float vy = s.probe_desired_eye[1] - s.probe_prev_desired[1];
         const float vz = s.probe_desired_eye[2] - s.probe_prev_desired[2];
         const float vlen = std::sqrt(vx * vx + vy * vy + vz * vz);
         if (vlen > 1e-3f && vlen < 80.f)
         {
            const float scale = (std::min)(vlen * 0.12f, 10.f) / vlen;
            pred[0] += vx * scale;
            pred[1] += vy * scale;
            pred[2] += vz * scale;
         }
      }
      std::memcpy(desired_eye, pred, 12);
      std::memcpy(s.probe_issued_desired, pred, 12);
      vfov_rad = live_vfov_rad.load(std::memory_order_relaxed);
      return true;
   }

   inline void PublishDxrCollision(float safe_x, float safe_y, float safe_z, float wall_frac,
                                   float issued_x, float issued_y, float issued_z)
   {
      if (!std::isfinite(safe_x) || !std::isfinite(safe_y) || !std::isfinite(safe_z) ||
          !std::isfinite(issued_x) || !std::isfinite(issued_y) || !std::isfinite(issued_z)) return;
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      if (!s.has_probe) return;
      // Reject stale readback only if the camera itself jumped > 200 cm since this probe was issued (cut / room switch)
      const float pdx = s.probe_desired_eye[0] - issued_x;
      const float pdy = s.probe_desired_eye[1] - issued_y;
      const float pdz = s.probe_desired_eye[2] - issued_z;
      if (pdx * pdx + pdy * pdy + pdz * pdz > 200.f * 200.f) return;

      s.dxr_safe_eye[0] = safe_x;
      s.dxr_safe_eye[1] = safe_y;
      s.dxr_safe_eye[2] = safe_z;
      s.dxr_wall_frac = std::isfinite(wall_frac) ? std::clamp(wall_frac, 0.f, 1.f) : 1.f;

      const float dx = safe_x - issued_x;
      const float dy = safe_y - issued_y;
      const float dz = safe_z - issued_z;
      const float dlen = std::sqrt(dx * dx + dy * dy + dz * dz);
      if (dlen > 4000.f) return; // Sanity guard only; never discard valid long pullbacks at high zoom_scale!
      if (s.has_dxr_coll)
      {
         const float ddx = dx - s.dxr_coll_delta[0];
         const float ddy = dy - s.dxr_coll_delta[1];
         const float ddz = dz - s.dxr_coll_delta[2];
         if (ddx * ddx + ddy * ddy + ddz * ddz < 1.5f * 1.5f)
         {
            s.dxr_coll_age = 0;
            return;
         }
      }
      s.dxr_coll_delta[0] = dx;
      s.dxr_coll_delta[1] = dy;
      s.dxr_coll_delta[2] = dz;
      s.dxr_coll_age = 0;
      s.has_dxr_coll = true;
   }

   inline void OnFovHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      const float base_rad = ctx.xmm0.f32[0];
      if (!std::isfinite(base_rad) || base_rad <= 0.05f || base_rad >= 3.0f) return;
      float out_rad = base_rad;
      if (!in_cutscene_last.load(std::memory_order_relaxed) && std::fabs(fov_offset_deg) > 0.01f)
      {
         constexpr float kDegToRad = 3.14159265358979323846f / 180.f;
         out_rad = std::clamp(base_rad + fov_offset_deg * kDegToRad, 0.18f, 2.25f);
      }
      if (free_cam)
      {
         // Free cam lens stacks on the normal gameplay FOV and, unlike it, also works during cutscenes
         float fov_deg = 0.f, zoom = 1.f;
         {
            auto& s = Get();
            const std::lock_guard lock(s.mutex);
            fov_deg = s.free_fov_deg;
            zoom = s.free_zoom;
         }
         out_rad = CameraMath::FreeCamFov(out_rad, fov_deg, zoom);
      }
      if (out_rad != base_rad) ctx.xmm0.f32[0] = out_rad;
      live_vfov_rad.store(out_rad, std::memory_order_relaxed);
   }

   // CameraCCostume::ApplyInput (BLUE_REFLECTION.exe+0x000AC1DE) right before `movss xmm0, [rax+0x324]`:
   // rax = CameraCCostume* this; [rax+0x320] = m_maxPitch (+50 deg), [rax+0x324] = m_minPitch (0 deg in international release).
   // Mirroring m_maxPitch restores the original [-50, +50] deg vertical pitch range in the Dressing Room Model Viewer.
   inline void OnCostumePitchHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (ctx.rax < 0x10000u) return;
      auto* const self = reinterpret_cast<uint8_t*>(ctx.rax);
      const float max_pitch = *reinterpret_cast<const float*>(self + 0x320u);
      if (!std::isfinite(max_pitch) || max_pitch <= 0.1f || max_pitch >= 1.6f) return;
      auto& s = Get();
      *reinterpret_cast<float*>(self + 0x324u) = restore_dressing_room_tilt ? -max_pitch : s.costume_orig_min_pitch;
   }

   // Unified post-backend pad hook at CDX11StandardPad::Update+0x1A3 (BLUE_REFLECTION.exe+0x00DD5683).
   // Runs right after Steam Input, XInput, AND DirectInput8 (DIJOYSTATE2) populate [rdi+0x160..+0x20F]:
   //  1. When FreeCam is active: mutes all axes/POV/buttons so Hinako & game menus receive zero input.
   //  2. During normal gameplay (when fix_stick_deadzones is ON): replaces Koei Tecmo's huge axial cross-deadzone
   //     ([rdi+0x274..+0x280], shared by both left stick 0x160/0x164 AND Common right-stick camera 0x168/0x174!)
   //     with a smooth 12% circular radial deadzone so neither movement nor Common camera rotation ever sticks!
   inline void OnPadUpdateHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (ctx.rdi < 0x10000u) return;
      auto* const pad = reinterpret_cast<uint8_t*>(ctx.rdi);
      if (block_game_controller.load(std::memory_order_relaxed))
      {
         std::memset(pad + 0x160, 0x00, 0x20); // 8 axes (lX, lY, lZ, lRx, lRy, lRz, sliders) = 0 (centered)
         std::memset(pad + 0x180, 0xFF, 0x10); // 4 POV hats = 0xFFFFFFFF (-1 = centered)
         std::memset(pad + 0x190, 0x00, 0x80); // 128 buttons = 0 (released); keeps [rdi+0x15C] connected flag intact
         return;
      }
      auto* const dz = reinterpret_cast<int32_t*>(pad + 0x274);
      if (!fix_stick_deadzones)
      {
         // The pad constructor (0x00DD4AAD) writes these limits only once, so undo our zeroing when the option is turned off
         if (dz[0] == 0 && dz[1] == 0 && dz[2] == 0 && dz[3] == 0)
         {
            dz[0] = -38; dz[1] = 38;
            dz[2] = -37; dz[3] = 39;
         }
         return;
      }
      if (pad[0x15C] == 0) return;

      // Zero engine's per-axis cross-deadzone [pad+0x274..0x280] so PadReadStick (0x00C5B3F0)
      // and PadReadRightStick (0x00C5B530) never zero X or Y independently on smooth diagonal tilts!
      if (dz[0] <= 0 && dz[0] >= -110 && dz[1] >= 0 && dz[1] <= 110 &&
          dz[2] <= 0 && dz[2] >= -110 && dz[3] >= 0 && dz[3] <= 110)
      {
         dz[0] = 0; dz[1] = 0;
         dz[2] = 0; dz[3] = 0;
      }

      // Left stick (lX = +0x160, lY = +0x164) & Right stick / Common camera (lZ = +0x168, lRz = +0x174)
      auto* const axes = reinterpret_cast<int32_t*>(pad + 0x160);
      CameraMath::ApplyRadialDeadzone(axes[0], axes[1], 0.12f, true); // Left stick
      // Right stick (Common camera): the game's camera has its own 0.2 deadzone with a smooth ease-in after it (0x00870E70), so
      // rescaling here as well would turn half stick 38% slower than the unmodified game
      CameraMath::ApplyRadialDeadzone(axes[2], axes[5], 0.12f, false);
   }

   // DirectInput8 keyboard GetDeviceState hook (shared cleanly with Dev VirtualPad via di_kbd_callback):
   // Zeroes the game's 256-byte DirectInput keyboard buffer while FreeCam is active (in both Release and Development)
   // so FreeCam keys never move Hinako or open menus, while FreeCam's own GetAsyncKeyState() controls stay live.
   inline HRESULT WINAPI HookedDIGetDeviceState(void* self, DWORD cbData, void* lpvData)
   {
      const ActiveCallGuard guard;
      auto& s = Get();
      HRESULT hr = s.di_get_state_hook.stdcall<HRESULT>(self, cbData, lpvData);
      if (cbData == 256u && lpvData)
      {
         auto* const keys = static_cast<uint8_t*>(lpvData);
         if (auto cb = di_kbd_callback.load(std::memory_order_acquire))
            hr = cb(hr, keys);
         if (block_game_controller.load(std::memory_order_relaxed) && SUCCEEDED(hr))
            std::memset(keys, 0, 256);
      }
      return hr;
   }

   inline bool EnsureDirectInputKeyboardHook()
   {
      if (di_kbd_hook_ok.load(std::memory_order_acquire)) return true;
      auto& s = Get();
      const std::lock_guard lock(s.di_init_mutex);
      if (di_kbd_hook_ok.load(std::memory_order_relaxed)) return true;

      HMODULE dinput8 = GetModuleHandleW(L"dinput8.dll");
      if (!dinput8) return false;

      using DirectInput8CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, void**, IUnknown*);
      auto fnCreate = reinterpret_cast<DirectInput8CreateFn>(GetProcAddress(dinput8, "DirectInput8Create"));
      if (!fnCreate) return false;

      static constexpr GUID kIID_IDirectInput8A = { 0xBF798030, 0x483A, 0x4DA2, { 0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00 } };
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
      bool ok = false;
      if (SUCCEEDED(fnCreateDev(di, kGUID_SysKeyboard, &kbd, nullptr)) && kbd)
      {
         auto** kbd_vt = *reinterpret_cast<void***>(kbd);
         void* fnGetState = kbd_vt[9];
         auto fnKbdRelease = reinterpret_cast<ReleaseFn>(kbd_vt[2]);
         if (fnGetState)
         {
            auto h = safetyhook::InlineHook::create(fnGetState, reinterpret_cast<void*>(&HookedDIGetDeviceState), safetyhook::InlineHook::StartDisabled);
            if (h)
            {
               s.di_get_state_hook = std::move(*h);
               ok = static_cast<bool>(s.di_get_state_hook.enable());
               if (!ok) s.di_get_state_hook = {};
            }
         }
         fnKbdRelease(kbd);
      }
      fnDiRelease(di);
      di_kbd_hook_ok.store(ok, std::memory_order_release);
      return ok;
   }

   inline void TryInstall()
   {
      if (installed.load(std::memory_order_acquire)) return;
      auto& s = Get();
      if (++s.present_count < 30) return; // Wait until SteamStub has unpacked .text and rendering is active

      const HMODULE exe = GetModuleHandleW(L"BLUE_REFLECTION.exe");
      installed.store(true, std::memory_order_release);
      if (!exe)
      {
         const std::lock_guard lock(s.mutex);
         s.status = "Inactive (non-game host)";
         return;
      }

      const auto* base = reinterpret_cast<const uint8_t*>(exe);
      s.exe_base = reinterpret_cast<uintptr_t>(exe);
      static constexpr uint8_t kCamBytes[9] = { 0x48, 0x83, 0xC0, 0x08, 0x48, 0x8B, 0x54, 0x24, 0x68 };
      static constexpr uint8_t kFovBytes[14] = { 0xF3, 0x0F, 0x10, 0x44, 0x24, 0x48, 0xF3, 0x0F, 0x59, 0x05, 0xD7, 0x86, 0xC5, 0x00 };
      static constexpr uint8_t kAppMgrBytes[8] = { 0x48, 0x8B, 0x05, 0x91, 0x1B, 0x7B, 0x01, 0xC3 };
      static constexpr uint8_t kEventMgrBytes[24] = {
         0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x44,
         0x24, 0x30, 0x48, 0x8B, 0x48, 0x20, 0xE8, 0x1D, 0x74, 0x95, 0xFF, 0x48
      };
      static constexpr uint8_t kIsEventBytes[24] = {
         0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x38, 0xC6, 0x44, 0x24,
         0x20, 0x00, 0x48, 0x8B, 0x44, 0x24, 0x40, 0x48, 0x8B, 0x48, 0x08, 0xE8
      };
      if (VerifyReadableBytes(base + 0x000CD7C0u, kAppMgrBytes, sizeof(kAppMgrBytes)) &&
          VerifyReadableBytes(base + 0x006D6E60u, kEventMgrBytes, sizeof(kEventMgrBytes)) &&
          VerifyReadableBytes(base + 0x005DB8A0u, kIsEventBytes, sizeof(kIsEventBytes)))
      {
         s.fn_get_event_mgr = reinterpret_cast<FnGetEventMgr>(const_cast<uint8_t*>(base + 0x006D6E60u));
         s.fn_is_event_active = reinterpret_cast<FnIsEventActive>(const_cast<uint8_t*>(base + 0x005DB8A0u));
         event_check_ok.store(true, std::memory_order_release);
      }

      // 0x000B1D20: mov eax, [rip+0x17a4b2e]; ret -> Camera X-Invert (exe+0x01856854)
      // 0x000B1D30: mov eax, [rip+0x17a4b1a]; ret -> Camera Y-Invert (exe+0x01856850)
      static constexpr uint8_t kCamInvertXBytes[7] = { 0x8B, 0x05, 0x2E, 0x4B, 0x7A, 0x01, 0xC3 };
      static constexpr uint8_t kCamInvertYBytes[7] = { 0x8B, 0x05, 0x1A, 0x4B, 0x7A, 0x01, 0xC3 };
      if (VerifyReadableBytes(base + 0x000B1D20u, kCamInvertXBytes, sizeof(kCamInvertXBytes)) &&
          VerifyReadableBytes(base + 0x000B1D30u, kCamInvertYBytes, sizeof(kCamInvertYBytes)) &&
          VerifyReadableBytes(base + 0x01856850u, base + 0x01856850u, 8))
      {
         invert_flags_ok.store(true, std::memory_order_release);
      }

      // 0x00B9D224: mov rax, [rsp+0x30]; mov [rip+...], rax = the frame start time stored at exe+0x1B9BDE8
      static constexpr uint8_t kFrameTickBytes[12] = { 0x48, 0x8B, 0x44, 0x24, 0x30, 0x48, 0x89, 0x05, 0xB8, 0xEB, 0xFF, 0x00 };
      LARGE_INTEGER freq = {};
      if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0 && VerifyReadableBytes(base + 0x00B9D224u, kFrameTickBytes, sizeof(kFrameTickBytes)))
      {
         s.qpc_freq = freq.QuadPart;
         game_tick_ok.store(true, std::memory_order_release);
      }

      bool ok_cam = false, ok_fov = false;
      const bool bytes_cam = VerifyReadableBytes(base + 0xB338E, kCamBytes, sizeof(kCamBytes));
      int err_cam = -1;
      if (bytes_cam)
      {
         auto res = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0xB338E), OnCameraHook, safetyhook::MidHook::StartDisabled);
         if (res) { s.cam_hook = std::move(*res); ok_cam = static_cast<bool>(s.cam_hook.enable()); }
         else err_cam = static_cast<int>(res.error().type);
      }
      const bool bytes_fov = VerifyReadableBytes(base + 0x4C856B, kFovBytes, sizeof(kFovBytes));
      int err_fov = -1;
      if (bytes_fov)
      {
         // Hook at +0x4C8571 right after movss xmm0, [rsp+48] and before mulss xmm0, [0x1120C50]
         auto res = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x4C8571), OnFovHook, safetyhook::MidHook::StartDisabled);
         if (res) { s.fov_hook = std::move(*res); ok_fov = static_cast<bool>(s.fov_hook.enable()); }
         else err_fov = static_cast<int>(res.error().type);
      }

      static constexpr uint8_t kPadUpdateBytes[24] = {
         0x40, 0x38, 0x2E, 0x74, 0x5E, 0x4C, 0x8B, 0xB7, 0x90, 0x02, 0x00, 0x00,
         0x4D, 0x85, 0xF6, 0x74, 0x52, 0x49, 0x8B, 0x0E, 0x48, 0x83, 0xC1, 0x10
      };
      bool ok_pad = false;
      if (VerifyReadableBytes(base + 0x00DD5683u, kPadUpdateBytes, sizeof(kPadUpdateBytes)))
      {
         auto res = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x00DD5683u), OnPadUpdateHook, safetyhook::MidHook::StartDisabled);
         if (res) { s.pad_hook = std::move(*res); ok_pad = static_cast<bool>(s.pad_hook.enable()); }
      }

      // 0x0086E87E: call GetEye; mov rdx, rax; lea rcx, [rsp+0x120]; call copy; lea r8, [rsp+0x30]. Hooked right after GetEye.
      static constexpr uint8_t kFieldYawBytes[26] = {
         0xE8, 0xB5, 0x5D, 0x79, 0xFF, 0x48, 0x8B, 0xD0, 0x48, 0x8D, 0x8C, 0x24, 0x20,
         0x01, 0x00, 0x00, 0xE8, 0xC7, 0x2E, 0x7C, 0xFF, 0x4C, 0x8D, 0x44, 0x24, 0x30
      };
      bool ok_yaw = false;
      if (ok_cam && VerifyReadableBytes(base + 0x0086E87Eu, kFieldYawBytes, sizeof(kFieldYawBytes)))
      {
         auto res = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x0086E883u), OnFieldYawHook, safetyhook::MidHook::StartDisabled);
         if (res) { s.yaw_hook = std::move(*res); ok_yaw = static_cast<bool>(s.yaw_hook.enable()); }
      }
      if (ok_cam && !ok_yaw)
         reshade::log::message(reshade::log::level::warning, "Blue Reflection CameraTools: field camera yaw not hooked, follow smoothing stays off in free-orbit areas");

      // 0x000AC1D9: CameraCCostume::ApplyInput lower pitch clamp (`mov rax, [rsp+0x60]; movss xmm0, [rax+0x324]; comiss xmm0, [rsp+0x24]; jbe +0x13; ...`).
      // Hooked at 0x000AC1DE (8-byte `movss xmm0, [rax+0x324]`) so [rax+0x324] is updated live before the clamp executes.
      static constexpr uint8_t kCostumePitchBytes[39] = {
         0x48, 0x8B, 0x44, 0x24, 0x60, 0xF3, 0x0F, 0x10, 0x80, 0x24, 0x03, 0x00, 0x00,
         0x0F, 0x2F, 0x44, 0x24, 0x24, 0x76, 0x13, 0x48, 0x8B, 0x44, 0x24, 0x60, 0xF3,
         0x0F, 0x10, 0x80, 0x24, 0x03, 0x00, 0x00, 0xF3, 0x0F, 0x11, 0x44, 0x24, 0x24
      };
      bool ok_costume_pitch = false;
      if (VerifyReadableBytes(base + 0x000AC1D9u, kCostumePitchBytes, sizeof(kCostumePitchBytes)))
      {
         s.costume_orig_min_pitch = 0.f;
         if (VerifyReadableBytes(base + 0x0187F344u, base + 0x0187F344u, sizeof(float)))
         {
            const float orig_min = *reinterpret_cast<const float*>(base + 0x0187F344u);
            if (std::isfinite(orig_min) && orig_min >= -1.6f && orig_min <= 1.6f)
               s.costume_orig_min_pitch = orig_min;
         }
         auto res = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x000AC1DEu), OnCostumePitchHook, safetyhook::MidHook::StartDisabled);
         if (res) { s.costume_pitch_hook = std::move(*res); ok_costume_pitch = static_cast<bool>(s.costume_pitch_hook.enable()); }
      }

      yaw_hook_ok.store(ok_yaw, std::memory_order_release);
      costume_pitch_hook_ok.store(ok_costume_pitch, std::memory_order_release);
      cam_hook_ok.store(ok_cam, std::memory_order_release);
      fov_hook_ok.store(ok_fov, std::memory_order_release);
      pad_hook_ok.store(ok_pad, std::memory_order_release);
      (void)EnsureDirectInputKeyboardHook();
      {
         const std::lock_guard lock(s.mutex);
         if (ok_cam && ok_fov) s.status = "Active (Camera + FOV verified)";
         else if (ok_cam) s.status = "Active (Camera only)";
         else if (ok_fov) s.status = "Active (FOV only)";
         else
         {
            char buf[128];
            snprintf(buf, sizeof(buf), "Signature mismatch (bytes=%d/%d err=%d/%d)", int(bytes_cam), int(bytes_fov), err_cam, err_fov);
            s.status = buf;
         }
      }
      reshade::log::message(reshade::log::level::info, ("Blue Reflection CameraTools: " + s.status).c_str());
   }

   inline void ResetFreeCam()
   {
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      s.free_initialized = false;
      s.ResetFreeLens();
   }

   inline void SetFreeCamPose(float ex, float ey, float ez, float yaw, float pitch)
   {
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      if (!free_cam) s.ResetFreeLens(); // Entering free cam: never inherit zoom/FOV/tilt from an earlier session
      s.free_eye[0] = ex; s.free_eye[1] = ey; s.free_eye[2] = ez;
      s.free_yaw = yaw;
      s.free_pitch = std::clamp(pitch, -1.53f, 1.53f);
      s.free_initialized = true;
      free_cam = true;
   }

   inline void SetFreeCamLookAt(float ex, float ey, float ez, float lx, float ly, float lz)
   {
      const float dx = lx - ex, dy = ly - ey, dz = lz - ez;
      const float horiz = std::sqrt(dx * dx + dz * dz);
      SetFreeCamPose(ex, ey, ez, std::atan2(dx, dz), std::atan2(dy, (std::max)(horiz, 1e-4f)));
   }

   inline bool SetOrbitAroundGameLook(float d_yaw_deg, float d_pitch_deg, float dist_scale)
   {
      auto& s = Get();
      float ge[3], gl[3];
      {
         const std::lock_guard lock(s.mutex);
         if (!s.has_game_cam) return false;
         std::memcpy(ge, s.game_eye, 12);
         std::memcpy(gl, s.game_look, 12);
      }
      const float dx = ge[0] - gl[0], dy = ge[1] - gl[1], dz = ge[2] - gl[2];
      const float horiz = std::sqrt(dx * dx + dz * dz);
      const float dist = std::sqrt(horiz * horiz + dy * dy) * std::clamp(dist_scale, 0.08f, 4.f);
      constexpr float kDeg = 3.14159265358979323846f / 180.f;
      const float yaw = std::atan2(dx, dz) + d_yaw_deg * kDeg;
      const float elev = std::clamp(std::atan2(dy, (std::max)(horiz, 1e-4f)) + d_pitch_deg * kDeg, -1.45f, 1.45f);
      const float ce = std::cos(elev), se = std::sin(elev);
      const float ex = gl[0] + std::sin(yaw) * ce * dist;
      const float ey = gl[1] + se * dist;
      const float ez = gl[2] + std::cos(yaw) * ce * dist;
      SetFreeCamLookAt(ex, ey, ez, gl[0], gl[1], gl[2]);
      return true;
   }

   // Returns false if no camera that we control is in use. Then nothing may wait for it: free cam would do nothing but mute the game,
   // and the cutscene state would stay what it was at the last call
   inline bool UpdatePoseHookState(State& s)
   {
      const bool active = s.pose_freshness.OnPresent(pose_hook_hits.load(std::memory_order_relaxed));
      pose_hook_active.store(active, std::memory_order_relaxed);
      if (active) return true;
      in_cutscene_last.store(false, std::memory_order_relaxed);
      in_costume_preview.store(false, std::memory_order_relaxed);
      free_cam = false; // Also if the overlay or the dev tools turned it on
      s.wait_freecam_combo_release = false;
      block_game_controller.store(false, std::memory_order_release);
      const std::lock_guard lock(s.mutex);
      s.free_initialized = false;
      s.cutscene_wiggle = {};
      return false;
   }

   inline void OnPresent(uint32_t raw_sync_interval = 0u)
   {
      TryInstall();
      cutscene_sync_active.store(raw_sync_interval >= 2u, std::memory_order_relaxed);

      auto& s = Get();
      const auto now = std::chrono::steady_clock::now();
      const float dt = std::clamp(std::chrono::duration<float>(now - s.last_tick).count(), 0.f, 0.1f);
      s.last_tick = now;

      {
         const std::lock_guard lock(s.mutex);
         s.last_dt = dt;
         if (s.has_dxr_coll && s.dxr_coll_age < 999u)
            s.dxr_coll_age++;
      }

      const bool pose_active = UpdatePoseHookState(s);
      const bool cam_ok = cam_hook_ok.load(std::memory_order_relaxed) && pose_active;
      if (cam_ok && free_cam && !di_kbd_hook_ok.load(std::memory_order_acquire))
         (void)EnsureDirectInputKeyboardHook();

      // Only accept live hotkeys/physical gamepad when the game window is focused (virtual_pad bypasses focus for DevIPC tests)
      DWORD pid = 0;
      GetWindowThreadProcessId(GetForegroundWindow(), &pid);
      if (pid != GetCurrentProcessId())
      {
         s.prev_f9 = false;
         s.prev_pad_freecam_combo = false;
         s.wait_freecam_combo_release = false;
         s.prev_pad_r3 = true; // R3 already held when focus returns is not a new press
         block_game_controller.store(cam_ok && free_cam, std::memory_order_release);
         if (virtual_pad_active) PollGamepad(s);
         else
         {
            const std::lock_guard lock(s.mutex);
            s.pad_lx = s.pad_ly = s.pad_rx = s.pad_ry = s.pad_lt = s.pad_rt = 0.f;
            s.raw_lx = s.raw_ly = s.raw_rx = s.raw_ry = 0.f;
            s.has_xinput_pad = false;
            s.pad_lb = s.pad_rb = s.pad_l3 = s.pad_r3 = s.pad_start = s.pad_b = false;
            s.pad_up = s.pad_down = s.pad_left = s.pad_right = false;
         }
         return;
      }

      PollGamepad(s);

      bool pad_l3_now = false, pad_r3_now = false;
      {
         const std::lock_guard lock(s.mutex);
         pad_l3_now = s.pad_l3;
         pad_r3_now = s.pad_r3;
      }

      const bool f9 = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
      const bool pad_combo = pad_l3_now && pad_r3_now;
      const bool f9_edge = f9 && !s.prev_f9;
      const bool pad_edge = pad_combo && !s.prev_pad_freecam_combo;
      if ((f9_edge || pad_edge) && cam_ok)
      {
         free_cam = !free_cam;
         if (free_cam)
         {
            ResetFreeCam();
            s.wait_freecam_combo_release = false;
            if (!di_kbd_hook_ok.load(std::memory_order_acquire))
               (void)EnsureDirectInputKeyboardHook();
         }
         else if (pad_edge)
         {
            // Keep game controller muted until L3 & R3 are released so exiting FreeCam never fires R3 camera reset!
            s.wait_freecam_combo_release = true;
         }
      }
      s.prev_f9 = f9;
      s.prev_pad_freecam_combo = pad_combo;
      if (s.wait_freecam_combo_release && !pad_l3_now && !pad_r3_now)
         s.wait_freecam_combo_release = false;
      // R3 pressed on its own (L3 not held, so never part of the L3+R3 toggle)
      const bool r3_alone_edge = pad_r3_now && !s.prev_pad_r3 && !pad_l3_now;
      s.prev_pad_r3 = pad_r3_now;

      // Mute all controller & DirectInput keyboard input to the game while FreeCam is active (only while the camera hook runs!)
      block_game_controller.store(cam_ok && (free_cam || s.wait_freecam_combo_release), std::memory_order_release);

      if (!free_cam || !cam_ok) return;

      auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
      const std::lock_guard lock(s.mutex);
      if (!s.free_initialized) return;

      // LB/RB belong to zoom in free cam; move speed is Shift/Ctrl only
      const float mul = down(VK_SHIFT) ? 3.f : (down(VK_CONTROL) ? 0.25f : 1.f);
      const float fine = down(VK_CONTROL) ? 0.35f : 1.f;
      const float move = free_cam_speed * mul * dt;
      const float turn = 1.6f * fine * dt;

      const float zoom_in = (s.pad_rb ? 1.f : 0.f) - (s.pad_lb ? 1.f : 0.f);
      const float fov_in = (s.pad_up ? 1.f : 0.f) - (s.pad_down ? 1.f : 0.f);
      const float roll_in = (s.pad_right ? 1.f : 0.f) - (s.pad_left ? 1.f : 0.f);
      s.free_zoom = std::clamp(s.free_zoom * std::exp(zoom_in * 1.1f * dt), 0.35f, 4.f); // Exponential = constant perceived speed
      s.free_fov_deg = std::clamp(s.free_fov_deg + fov_in * 22.f * dt, -35.f, 45.f);
      s.free_roll_rad = CameraMath::WrapPi(s.free_roll_rad + roll_in * 0.8f * dt);
      if (r3_alone_edge) s.ResetFreeLens();

      if (down(VK_LEFT)) s.free_yaw += turn;
      if (down(VK_RIGHT)) s.free_yaw -= turn;
      if (down(VK_UP)) s.free_pitch = std::clamp(s.free_pitch + turn, -1.53f, 1.53f);
      if (down(VK_DOWN)) s.free_pitch = std::clamp(s.free_pitch - turn, -1.53f, 1.53f);

      s.free_yaw -= s.pad_rx * 2.1f * fine * dt;
      s.free_pitch = std::clamp(s.free_pitch + s.pad_ry * 1.8f * fine * dt, -1.53f, 1.53f);

      const float cp = std::cos(s.free_pitch), sp = std::sin(s.free_pitch);
      const float sy = std::sin(s.free_yaw), cy = std::cos(s.free_yaw);
      const float fx = sy * cp, fy = sp, fz = cy * cp;
      // Right vector (RH cross(fwd, up))
      const float rx = -cy, rz = sy;

      const float fwd = std::clamp((down('I') || down(VK_NUMPAD8) ? 1.f : 0.f) - (down('K') || down(VK_NUMPAD5) ? 1.f : 0.f) + s.pad_ly, -1.f, 1.f);
      const float strafe = std::clamp((down('L') || down(VK_NUMPAD6) ? 1.f : 0.f) - (down('J') || down(VK_NUMPAD4) ? 1.f : 0.f) + s.pad_lx, -1.f, 1.f);
      const float up = std::clamp((down('O') || down(VK_NUMPAD9) || down(VK_PRIOR) ? 1.f : 0.f) - (down('U') || down(VK_NUMPAD7) || down(VK_NEXT) ? 1.f : 0.f) + s.pad_rt - s.pad_lt, -1.f, 1.f);

      s.free_eye[0] += (fx * fwd + rx * strafe) * move;
      s.free_eye[1] += (fy * fwd + up) * move;
      s.free_eye[2] += (fz * fwd + rz * strafe) * move;
   }

   inline void Shutdown(bool process_terminating = false)
   {
      block_game_controller.store(false, std::memory_order_release);
      event_check_ok.store(false, std::memory_order_release);
      di_kbd_callback.store(nullptr, std::memory_order_release);
      if (process_terminating) return; // Avoid Windows Loader Lock deadlock on process termination
      auto& s = Get();
      if (s.cam_hook) (void)s.cam_hook.disable();
      if (s.fov_hook) (void)s.fov_hook.disable();
      if (s.pad_hook) (void)s.pad_hook.disable();
      if (s.yaw_hook) (void)s.yaw_hook.disable();
      if (s.costume_pitch_hook) (void)s.costume_pitch_hook.disable();
      if (s.di_get_state_hook) (void)s.di_get_state_hook.disable();
      const uint64_t deadline = GetTickCount64() + 50u;
      while (active_calls.load(std::memory_order_acquire) != 0u && GetTickCount64() < deadline)
         Sleep(0);
      s.cam_hook = {};
      s.fov_hook = {};
      s.pad_hook = {};
      s.yaw_hook = {};
      s.costume_pitch_hook = {};
      s.di_get_state_hook = {};
      costume_pitch_hook_ok.store(false, std::memory_order_release);
      di_kbd_hook_ok.store(false, std::memory_order_release);
      if (s.xinput_dll) { FreeLibrary(s.xinput_dll); s.xinput_dll = nullptr; s.xinput_get_state = nullptr; }
   }
}
