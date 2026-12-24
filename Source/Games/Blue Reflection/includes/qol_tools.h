#pragma once

#include <safetyhook.hpp>
#include "camera_tools.h"

#include <mmdeviceapi.h>
#include <audiopolicy.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

// Runtime byte-verified Quality-of-Life tools for Blue Reflection (2017 DX11):
//  1. Sprint (hold Shift / Right Trigger, tap L3 toggle, or Always Sprint):
//     Hook at FMBrainUser::ComputeMove+0x7B (BLUE_REFLECTION.exe+0x0089AC6B) smoothly scales max_step ([rsp+0x28]),
//     automatically scaling BOTH Real World and Common (Reflector) run speed & run animation rate with zero foot sliding.
//  2. Hinako True 360-Degree Analog Movement:
//     At the same hook (0x0089AC6B), replaces Koei Tecmo's aggressive axial cross-deadzone (0x00C5B3F0 + 0x00C595C0)
//     with a smooth circular radial deadzone from full 16-bit XInput (or raw DirectInput) analog stick values.
//  3. Cutscene Autoplay (toggleable in ImGui or F7 hotkey):
//     Hook at B3Balloon update (BLUE_REFLECTION.exe+0x00311A05) waits until typing finishes (state 4/5) AND any active
//     voice clip finishes, waits configurable autoplay_delay_sec, and silently triggers native auto-advance (no click SFX).
//     Never advances dialogue choice screens (BalloonSelectMode).
//  4. Skip FMV (always allow skipping any FMV with Esc / Space / Start / B):
//     Hooks at Movie::Update (BLUE_REFLECTION.exe+0x00748DF0 & +0x00748DFD) force m_bSkippable = 1 and accept standard skip inputs.
//  5. Battle Speed (off by default, F6): scales the engine's own frame time controller during battles only.
//  6. Extended NPC & effect draw distance: scales the per stage distances the engine reads from the stage file.
//  7. Skip Startup Logos: jumps the boot sequence (0x007CB1E0) to its native "done" state once loading has finished.
//  8. Mute in Background: mutes the game's own Windows audio session while another application has focus.
namespace QoLTools
{
   inline bool sprint_enabled = true;
   inline bool always_sprint = false;
   inline float sprint_multiplier = 1.45f;      // 1.10x .. 2.00x (animation rate scales proportionally!)
   inline bool smooth_360_movement = true;      // Replaces axial cross-deadzone with smooth circular 360-degree analog control
   inline bool cutscene_autoplay = false;       // Toggleable via ImGui, RB (during cutscenes/dialogue), or F7 hotkey
   inline float autoplay_delay_sec = 1.2f;      // Pause after voiced line finishes (also scales non-voiced reading time)
   inline bool autoplay_indicator = true;       // Draws subtle Blue Reflection autoplay arrow indicator during dialogue/cutscenes
   inline bool skip_fmv = true;                 // Unlocks skipping on all FMVs (Esc / Space / Start / B)

   inline bool battle_speed_enabled = false;    // Toggleable via ImGui or F6
   inline float battle_speed_scale = 1.5f;      // 1.0x .. 2.5x
   inline bool extended_draw_distance = true;   // Scales the stage's NPC/object/effect draw distances (usually 100 m)
   inline float draw_distance_scale = 2.0f;     // 1.0x .. 3.0x
   inline bool skip_startup_logos = true;       // Skips the logos shown after the boot loading finished (~6 s)
   inline bool mute_in_background = true;       // Mutes the game while another application has focus
   inline bool suppress_hotkeys = false;        // Set while native Settings menu is open so F6/F7/RB don't collide

   // Snapshot of live Cutscene Autoplay state for the built-in OSD arrow or an external GUI skin
   struct AutoplayHudState
   {
      bool enabled = false;             // Cutscene autoplay currently ON
      bool in_dialogue = false;         // Active dialogue balloon or cutscene
      bool visible = false;             // Indicator should be drawn right now (also briefly true on toggle off)
      bool voice_playing = false;       // Waiting for spoken voice clip to finish
      bool waiting_to_advance = false;  // Counting down delay after typing + voice finish
      float advance_progress = 0.f;     // 0..1 progress through post-line delay
      float toggle_flash = 0.f;         // 1..0 brief fade pulse after RB/F7 toggle
      float anim_time_sec = 0.f;        // Monotonic animation clock for chevron motion
   };

   // Optional override hook so a dedicated GUI/HUD layer can render its own custom Autoplay indicator
   using AutoplayHudRenderer = void(*)(const AutoplayHudState& state, float display_w, float display_h);
   inline AutoplayHudRenderer custom_autoplay_hud_renderer = nullptr;

   // DevIPC / automated test override for sprint
   inline std::atomic<bool> force_sprint_test = false;

   inline std::atomic<bool> installed = false;
   inline std::atomic<bool> move_hook_ok = false;
   inline std::atomic<bool> autoplay_hook_ok = false;
   inline std::atomic<bool> movie_hook_ok = false;
   inline std::atomic<uint32_t> active_calls = 0;

   inline std::atomic<bool> live_sprinting = false;
   inline std::atomic<float> live_sprint_scale = 1.f;
   inline std::atomic<bool> live_sprint_toggle = false;
   inline std::atomic<uint32_t> move_hits = 0;
   inline std::atomic<uint32_t> autoplay_advances = 0;
   inline std::atomic<uint32_t> fmv_skips = 0;

   inline std::atomic<bool> logo_hook_ok = false;
   inline std::atomic<uint32_t> logo_skips = 0;
   inline std::atomic<bool> live_in_battle = false;
   inline std::atomic<int32_t> live_battle_speed_pct = 100;  // What the engine's speed controller currently holds
   inline std::atomic<bool> live_draw_distance_extended = false;
   inline std::atomic<bool> live_background_muted = false;   // We are currently muting the game

   using FnIsVoicePlaying = uint8_t(__fastcall*)(void*);

   struct ActiveCallGuard
   {
      ActiveCallGuard() { active_calls.fetch_add(1, std::memory_order_acquire); }
      ~ActiveCallGuard() { active_calls.fetch_sub(1, std::memory_order_release); }
   };

   constexpr int32_t kVanillaSpeedPct = 100;
   // Distances in cm, in the order the stage file names them: chara, obj1, obj2, obj3, eff. "objLandmark" (+0x158, 2000 m) is left alone.
   constexpr uintptr_t kDrawDistanceOffsets[5] = { 0x148u, 0x14Cu, 0x150u, 0x154u, 0x15Cu };

   struct State
   {
      safetyhook::MidHook move_hook;
      safetyhook::MidHook autoplay_hook;
      safetyhook::MidHook movie_btn_hook;
      safetyhook::MidHook movie_skip_hook;
      safetyhook::MidHook logo_hook;
      bool logo_install_done = false;
      uint32_t logo_install_tries = 0;
      uintptr_t exe_base = 0;
      FnIsVoicePlaying fn_is_voice_playing = nullptr;

      // Sprint & hotkey state (updated on Present, read in hooks)
      std::atomic<bool> want_sprint = false;
      std::atomic<bool> fmv_skip_pressed = false;
      std::atomic<uint64_t> last_balloon_ms = 0;
      bool prev_l3 = false;
      bool prev_rb = false;
      bool prev_f7 = false;
      bool prev_f6 = false;
      bool prev_skip_key = false;
      float idle_timer = 0.f;
      float cur_sprint_scale = 1.f;
      std::chrono::steady_clock::time_point last_move_tick = std::chrono::steady_clock::now();

      // Cutscene autoplay state (game thread only inside B3Balloon hook)
      const void* last_balloon = nullptr;
      int32_t last_line_idx = -1;
      int32_t last_state = -1;
      bool line_had_voice = false;
      float line_typing_sec = 0.f;
      float line_wait_sec = 0.f;
      std::chrono::steady_clock::time_point last_balloon_tick = std::chrono::steady_clock::now();

      // Atomic HUD bridge (written by B3Balloon hook & OnPresent, read by OSD overlay & DevIPC)
      std::atomic<bool> hud_voice_playing = false;
      std::atomic<bool> hud_waiting = false;
      std::atomic<float> hud_progress = 0.f;
      std::atomic<uint64_t> last_toggle_ms = 0;
      std::atomic<bool> last_toggle_value = false;
      std::chrono::steady_clock::time_point start_tp = std::chrono::steady_clock::now();

      // Battle speed (Present thread only)
      bool we_modified_battle_speed = false;
      uintptr_t battle_speed_ctrl = 0;
      int32_t battle_speed_written = kVanillaSpeedPct;

      // Draw distance (Present thread only). A slot is ours when "orig" isn't 0
      uintptr_t draw_stage = 0;
      float draw_orig[5] = {};
      float draw_applied[5] = {};

      uint32_t present_count = 0;
      std::chrono::steady_clock::time_point last_present = std::chrono::steady_clock::now();
      std::string status = "Waiting for game frame...";
   };

   inline State& Get()
   {
      static State& s = *new State();
      return s;
   }

   inline bool IsAddressReadable(uintptr_t addr, size_t len)
   {
      if (addr < 0x10000u || len == 0) return false;
      MEMORY_BASIC_INFORMATION mbi = {};
      if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0) return false;
      if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
      const DWORD p = mbi.Protect & 0xFFu;
      if (p != PAGE_READONLY && p != PAGE_READWRITE && p != PAGE_WRITECOPY &&
          p != PAGE_EXECUTE_READ && p != PAGE_EXECUTE_READWRITE && p != PAGE_EXECUTE_WRITECOPY)
         return false;
      const uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
      return addr <= end && len <= (end - addr);
   }

   inline bool IsAddressWritable(uintptr_t addr, size_t len)
   {
      if (!IsAddressReadable(addr, len)) return false;
      MEMORY_BASIC_INFORMATION mbi = {};
      if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0) return false;
      const DWORD p = mbi.Protect & 0xFFu;
      return p == PAGE_READWRITE || p == PAGE_EXECUTE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_WRITECOPY;
   }

   // Runs right after 0x0054AEE0 (GetMoveStick) inside FMBrainUser::ComputeMove (0x0089AC6B):
   //  [rsp+0x2C] = float stick_x, [rsp+0x24] = float stick_y, [rsp+0x28] = float max_step (base_speed * dt)
   inline void OnComputeMoveHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (ctx.rsp < 0x10000u) return;
      move_hits.fetch_add(1, std::memory_order_relaxed);

      auto& s = Get();
      const auto now = std::chrono::steady_clock::now();
      const float dt = std::clamp(std::chrono::duration<float>(now - s.last_move_tick).count(), 0.001f, 0.1f);
      s.last_move_tick = now;

      auto* const stick_x = reinterpret_cast<float*>(ctx.rsp + 0x2Cu);
      auto* const stick_y = reinterpret_cast<float*>(ctx.rsp + 0x24u);
      auto* const max_step = reinterpret_cast<float*>(ctx.rsp + 0x28u);

      // 1. Hinako True 360-Degree Movement: replace axial cross-deadzone with smooth circular radial deadzone
      if (smooth_360_movement && !CameraTools::free_cam && !CameraTools::block_game_controller.load(std::memory_order_relaxed))
      {
         float raw_lx = 0.f, raw_ly = 0.f;
         bool have_analog = CameraTools::GetRawLeftStick(raw_lx, raw_ly);
         if (!have_analog && s.exe_base)
         {
            // Fallback for DirectInput-only gamepads: read raw [CDX11StandardPad + 0x160/0x164] if keyboard isn't overriding
            const uintptr_t kbd_x_addr = s.exe_base + 0x01B9F3A0u;
            const uintptr_t pad_ptr_addr = s.exe_base + 0x01B9E178u;
            if (IsAddressReadable(kbd_x_addr, 4) && IsAddressReadable(pad_ptr_addr, 8))
            {
               const int16_t kx = *reinterpret_cast<const int16_t*>(kbd_x_addr);
               const int16_t ky = *reinterpret_cast<const int16_t*>(kbd_x_addr + 2u);
               if (kx == 0 && ky == 0)
               {
                  const uintptr_t pad = *reinterpret_cast<const uintptr_t*>(pad_ptr_addr);
                  if (pad >= 0x10000u && IsAddressReadable(pad + 0x15Cu, 0x10u) &&
                      *reinterpret_cast<const int8_t*>(pad + 0x15Cu) != 0)
                  {
                     const int32_t lx_i = *reinterpret_cast<const int32_t*>(pad + 0x160u);
                     const int32_t ly_i = *reinterpret_cast<const int32_t*>(pad + 0x164u);
                     raw_lx = std::clamp(float(lx_i) / 128.f, -1.f, 1.f);
                     raw_ly = std::clamp(float(-1 - ly_i) / 128.f, -1.f, 1.f);
                     have_analog = true;
                  }
               }
            }
         }

         if (have_analog)
         {
            const float mag = std::sqrt(raw_lx * raw_lx + raw_ly * raw_ly);
            constexpr float kRadialDeadzone = 0.13f;
            if (mag > kRadialDeadzone)
            {
               const float r_norm = std::clamp((mag - kRadialDeadzone) / (1.f - kRadialDeadzone), 0.f, 1.f);
               // Smooth analog walk-to-run ramp mapped cleanly above FMBrainUser's internal 0.20 length cutoff
               const float r_curved = std::pow(r_norm, 1.10f);
               const float out_mag = 0.205f + 0.795f * r_curved;
               *stick_x = (raw_lx / mag) * out_mag;
               *stick_y = (raw_ly / mag) * out_mag;
            }
            else if (std::fabs(*stick_x) < 0.01f && std::fabs(*stick_y) < 0.01f)
            {
               *stick_x = 0.f;
               *stick_y = 0.f;
            }
         }
      }

      // 2. Sprint: smoothly scale max_step (both speed & run animation rate scale together in UserModeRealWorld & UserModeReflector)
      const float smag = std::sqrt((*stick_x) * (*stick_x) + (*stick_y) * (*stick_y));
      const bool is_moving = smag > 0.20f;
      if (is_moving)
      {
         s.idle_timer = 0.f;
      }
      else
      {
         s.idle_timer += dt;
         if (s.idle_timer > 0.6f)
            live_sprint_toggle.store(false, std::memory_order_relaxed);
      }

      const bool want = sprint_enabled && !CameraTools::free_cam && !CameraTools::in_cutscene_last.load(std::memory_order_relaxed) &&
                        is_moving && (s.want_sprint.load(std::memory_order_relaxed) || force_sprint_test.load(std::memory_order_relaxed));
      const float target_scale = want ? std::clamp(sprint_multiplier, 1.0f, 2.2f) : 1.0f;
      const float damp = 1.f - std::exp(-10.f * dt);
      s.cur_sprint_scale += (target_scale - s.cur_sprint_scale) * damp;
      if (std::fabs(s.cur_sprint_scale - 1.f) < 1e-3f && !want) s.cur_sprint_scale = 1.f;

      if (std::isfinite(*max_step) && *max_step > 0.f && *max_step < 5000.f)
         *max_step *= s.cur_sprint_scale;

      live_sprinting.store(want, std::memory_order_relaxed);
      live_sprint_scale.store(s.cur_sprint_scale, std::memory_order_relaxed);
   }

   // Runs inside B3Balloon update (0x00311A05) right before native m_bAutoMode check:
   //  [rsp+0x50] = B3Balloon*, [rsp+0x20] = uint8 confirm_advance, [rsp+0x21] = uint8 is_auto_advance (suppresses click SFX!)
   inline void OnBalloonAutoplayHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      auto& s = Get();
      s.last_balloon_ms.store(GetTickCount64(), std::memory_order_relaxed);
      if (ctx.rsp < 0x10000u) return;

      const auto now = std::chrono::steady_clock::now();
      const float dt = std::clamp(std::chrono::duration<float>(now - s.last_balloon_tick).count(), 0.001f, 0.1f);
      s.last_balloon_tick = now;

      const uintptr_t balloon = *reinterpret_cast<const uintptr_t*>(ctx.rsp + 0x50u);
      if (balloon < 0x10000u || !IsAddressReadable(balloon + 0x6D8u, 0x70u)) return;

      auto* const confirm_flag = reinterpret_cast<uint8_t*>(ctx.rsp + 0x20u);
      auto* const auto_flag = reinterpret_cast<uint8_t*>(ctx.rsp + 0x21u);

      const int32_t state = *reinterpret_cast<const int32_t*>(balloon + 0x710u);
      const int32_t line_idx = *reinterpret_cast<const int32_t*>(balloon + 0x714u);
      const uint8_t can_advance = *reinterpret_cast<const uint8_t*>(balloon + 0x730u);
      const uint8_t is_paused = *reinterpret_cast<const uint8_t*>(balloon + 0x733u);

      // Detect a new dialogue line (distinct from typing state 2/3 -> ready state 4/5 on the same line!)
      const bool new_line = (reinterpret_cast<const void*>(balloon) != s.last_balloon) ||
                            (line_idx != s.last_line_idx) ||
                            (*confirm_flag != 0) ||
                            (state < 4 && s.last_state >= 4);
      if (new_line)
      {
         s.last_balloon = reinterpret_cast<const void*>(balloon);
         s.last_line_idx = line_idx;
         s.last_state = state;
         s.line_had_voice = false;
         s.line_typing_sec = 0.f;
         s.line_wait_sec = 0.f;
         s.hud_voice_playing.store(false, std::memory_order_relaxed);
         s.hud_waiting.store(false, std::memory_order_relaxed);
         s.hud_progress.store(0.f, std::memory_order_relaxed);
         return;
      }

      if (state != s.last_state)
      {
         s.last_state = state;
         s.line_wait_sec = 0.f;
      }

      // Check voice playback continuously (even while text is still typing) so we know whether this line is voiced.
      // Note: balloon+0x6D8 is the persistent voice channel object (always non-null), NOT per-line presence!
      void* const voice_obj = *reinterpret_cast<void* const*>(balloon + 0x6D8u);
      const bool voice_now = (voice_obj != nullptr && s.fn_is_voice_playing != nullptr && s.fn_is_voice_playing(voice_obj) != 0);
      if (voice_now) s.line_had_voice = true;
      s.hud_voice_playing.store(voice_now, std::memory_order_relaxed);

      // Accumulate typing duration while typewriter is active (directly proportional to text length for unvoiced reading time)
      if (state < 4 && is_paused == 0)
         s.line_typing_sec = (std::min)(s.line_typing_sec + dt, 10.f);

      if (!cutscene_autoplay)
      {
         s.line_wait_sec = 0.f;
         s.hud_waiting.store(false, std::memory_order_relaxed);
         s.hud_progress.store(0.f, std::memory_order_relaxed);
         return;
      }

      // Only auto-advance in state 4 (ready for next line) or state 5 (ready to close balloon) when advance is allowed and unpaused
      if ((state != 4 && state != 5) || can_advance == 0 || is_paused != 0)
      {
         s.line_wait_sec = 0.f;
         s.hud_waiting.store(false, std::memory_order_relaxed);
         s.hud_progress.store(0.f, std::memory_order_relaxed);
         return;
      }

      // Voice-aware: never cut off spoken dialogue lines
      if (voice_now)
      {
         s.line_wait_sec = 0.f;
         s.hud_waiting.store(false, std::memory_order_relaxed);
         s.hud_progress.store(0.f, std::memory_order_relaxed);
         return;
      }

      s.line_wait_sec += dt;
      // Voiced lines wait autoplay_delay_sec after speech ends; unvoiced lines wait proportional to typing duration
      // (~2.6s for short remarks up to ~6.0s for full multi-line textboxes at default 1.2s delay, scaled by the slider).
      const float base_delay = std::clamp(autoplay_delay_sec, 0.2f, 5.0f);
      float required_delay = base_delay;
      if (!s.line_had_voice)
      {
         const float scale = base_delay / 1.2f;
         const float read_sec = 2.0f + std::clamp(s.line_typing_sec * 1.6f, 0.6f, 4.0f);
         required_delay = std::clamp(read_sec * scale, 1.5f, 8.0f);
      }

      s.hud_waiting.store(true, std::memory_order_relaxed);
      s.hud_progress.store(std::clamp(s.line_wait_sec / (std::max)(required_delay, 0.05f), 0.f, 1.f), std::memory_order_relaxed);

      if (s.line_wait_sec >= required_delay)
      {
         *confirm_flag = 1;
         *auto_flag = 1; // Suppresses manual confirm click SFX (0x103)
         s.line_wait_sec = 0.f;
         s.hud_waiting.store(false, std::memory_order_relaxed);
         s.hud_progress.store(0.f, std::memory_order_relaxed);
         autoplay_advances.fetch_add(1, std::memory_order_relaxed);
      }
   }

   inline AutoplayHudState GetAutoplayHudState(bool hide_hud = false)
   {
      auto& s = Get();
      AutoplayHudState out;
      const uint64_t now_ms = GetTickCount64();
      const uint64_t balloon_ms = s.last_balloon_ms.load(std::memory_order_relaxed);
      const bool balloon_active = (balloon_ms != 0u && now_ms - balloon_ms < 500u);
      const bool in_dialogue = balloon_active || CameraTools::in_cutscene_last.load(std::memory_order_relaxed);

      out.enabled = cutscene_autoplay;
      out.in_dialogue = in_dialogue;
      out.voice_playing = balloon_active && s.hud_voice_playing.load(std::memory_order_relaxed);
      out.waiting_to_advance = balloon_active && cutscene_autoplay && s.hud_waiting.load(std::memory_order_relaxed);
      out.advance_progress = out.waiting_to_advance ? s.hud_progress.load(std::memory_order_relaxed) : 0.f;

      const uint64_t tog_ms = s.last_toggle_ms.load(std::memory_order_relaxed);
      if (tog_ms != 0u && now_ms >= tog_ms && (now_ms - tog_ms) < 1600u)
         out.toggle_flash = 1.f - float(now_ms - tog_ms) / 1600.f;

      out.anim_time_sec = std::chrono::duration<float>(std::chrono::steady_clock::now() - s.start_tp).count();
      const bool suppressed = hide_hud || CameraTools::free_cam || !autoplay_indicator;
      // Show while enabled in dialogue/cutscene, or briefly on RB/F7 toggle so player gets immediate feedback
      out.visible = !suppressed && ((out.enabled && in_dialogue) || out.toggle_flash > 0.01f);
      return out;
   }

   // Minimal Blue Reflection-styled OSD arrow badge (drawn via ReShade "OSD" foreground draw list).
   // External GUI themes can override this cleanly by assigning QoLTools::custom_autoplay_hud_renderer.
   inline void DrawAutoplayOverlay(bool hide_hud = false)
   {
      const AutoplayHudState hud = GetAutoplayHudState(hide_hud);
      if (!hud.visible) return;

      const ImVec2 disp = ImGui::GetIO().DisplaySize;
      if (disp.x < 320.f || disp.y < 240.f) return;

      if (custom_autoplay_hud_renderer)
      {
         custom_autoplay_hud_renderer(hud, disp.x, disp.y);
         return;
      }

      ImDrawList* const dl = ImGui::GetForegroundDrawList(static_cast<ImGuiViewport*>(nullptr));
      if (!dl) return;

      const float sc = disp.y / 1080.f;
      const float alpha = hud.enabled ? 1.f : std::clamp(hud.toggle_flash * 1.4f, 0.f, 1.f);
      if (alpha <= 0.01f) return;

      // Sleek angled Blue Reflection parallelogram pill in bottom-right above prompt bar
      const float w = (hud.enabled ? 114.f : 134.f) * sc;
      const float h = 30.f * sc;
      const float skew = 9.f * sc;
      const float x1 = disp.x - 42.f * sc;
      const float y1 = disp.y - 68.f * sc;
      const float x0 = x1 - w;
      const float y0 = y1 - h;

      const ImVec2 p0(x0 + skew, y0);
      const ImVec2 p1(x1, y0);
      const ImVec2 p2(x1 - skew, y1);
      const ImVec2 p3(x0, y1);

      const auto rgba = [alpha](uint8_t r, uint8_t g, uint8_t b, float a) -> ImU32
      {
         return IM_COL32(r, g, b, int(std::clamp(a * alpha, 0.f, 1.f) * 255.f));
      };

      // Frosted dark-blue backdrop + crisp Kishida sky-blue accent border
      dl->AddQuadFilled(p0, p1, p2, p3, rgba(12, 24, 44, 0.72f));
      dl->AddQuad(p0, p1, p2, p3, hud.enabled ? rgba(96, 196, 255, 0.85f) : rgba(160, 175, 195, 0.65f), 1.5f * sc);

      // Animated double-chevron play arrow (>>) on the left side of the pill
      const float cy = 0.5f * (y0 + y1);
      const float tri_h = 6.2f * sc;
      const float tri_w = 8.2f * sc;
      const float pulse = 0.5f + 0.5f * std::sin(hud.anim_time_sec * (hud.voice_playing ? 4.5f : 3.0f));
      const float shift = hud.enabled ? (pulse * 2.2f * sc) : 0.f;
      const float ax = x0 + 18.f * sc + shift;

      const ImU32 arrow_col1 = hud.enabled ? rgba(110, 212, 255, 0.55f + 0.45f * pulse) : rgba(170, 180, 195, 0.55f);
      const ImU32 arrow_col2 = hud.enabled ? rgba(215, 244, 255, 0.95f) : rgba(170, 180, 195, 0.55f);
      dl->AddTriangleFilled(ImVec2(ax, cy - tri_h), ImVec2(ax + tri_w, cy), ImVec2(ax, cy + tri_h), arrow_col1);
      dl->AddTriangleFilled(ImVec2(ax + tri_w * 0.82f, cy - tri_h), ImVec2(ax + tri_w * 1.82f, cy), ImVec2(ax + tri_w * 0.82f, cy + tri_h), arrow_col2);

      // Crisp label
      const char* const label = hud.enabled ? "AUTO" : "AUTO OFF";
      ImFont* const font = ImGui::GetFont();
      const float font_sz = 16.5f * sc;
      const ImVec2 text_pos(x0 + 44.f * sc, cy - font_sz * 0.52f);
      dl->AddText(font, font_sz, ImVec2(text_pos.x + 1.f * sc, text_pos.y + 1.f * sc), rgba(0, 0, 0, 0.65f), label, nullptr, 0.f, nullptr);
      dl->AddText(font, font_sz, text_pos, hud.enabled ? rgba(235, 248, 255, 0.96f) : rgba(190, 200, 215, 0.85f), label, nullptr, 0.f, nullptr);

      // Bottom edge progress bar when counting down, or soft breathing glow while waiting on voice
      if (hud.enabled)
      {
         const float bar_y = y1 - 2.0f * sc;
         const float bar_x0 = x0 + 4.f * sc;
         const float bar_w = (w - skew - 6.f * sc);
         if (hud.waiting_to_advance && hud.advance_progress > 0.01f)
         {
            dl->AddLine(ImVec2(bar_x0, bar_y), ImVec2(bar_x0 + bar_w * hud.advance_progress, bar_y), rgba(110, 215, 255, 0.95f), 2.2f * sc);
         }
         else if (hud.voice_playing)
         {
            dl->AddLine(ImVec2(bar_x0, bar_y), ImVec2(bar_x0 + bar_w, bar_y), rgba(110, 215, 255, 0.25f + 0.35f * pulse), 1.8f * sc);
         }
      }
   }

   // Runs at Movie::Update+0x40 (0x00748DF0) right after the game's skip-button query:
   inline void OnMovieButtonHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!skip_fmv) return;
      auto& s = Get();
      if (s.fmv_skip_pressed.exchange(false, std::memory_order_acq_rel))
         ctx.rax = 1;
   }

   // Runs at Movie::Update+0x4D (0x00748DFD) right after movzx eax, byte ptr [this+0x78] (m_bSkippable):
   inline void OnMovieSkippableHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!skip_fmv) return;
      ctx.rax = 1;
      fmv_skips.fetch_add(1, std::memory_order_relaxed);
   }

   // Runs at the start of SequenceBoot::Update (0x007CB1E0), rcx = this, [this+0x30] = state:
   //  0..6 wait for the boot files (left alone), 7..12 fade/hold the logos, 0xD = done (the only value SequenceBoot's owner checks for).
   // The game itself jumps from 1 to 0xD when it boots without logos.
   inline void OnBootSequenceHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!skip_startup_logos || ctx.rcx < 0x10000u || !IsAddressWritable(ctx.rcx + 0x30u, 8)) return;
      int32_t& st = *reinterpret_cast<int32_t*>(ctx.rcx + 0x30u);
      if (st >= 7 && st <= 12)
      {
         st = 0xD;
         logo_skips.fetch_add(1, std::memory_order_relaxed);
      }
   }

   inline bool InstallLogoHook(uintptr_t exe_base)
   {
      auto& s = Get();
      static constexpr uint8_t kBootBytes[24] = {
         0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48,
         0x81, 0xEC, 0x58, 0x01, 0x00, 0x00, 0x48, 0xC7, 0x84, 0x24, 0x08, 0x01
      };
      auto* const target = reinterpret_cast<uint8_t*>(exe_base + 0x007CB1E0u);
      if (!CameraTools::VerifyReadableBytes(target, kBootBytes, sizeof(kBootBytes))) return false;
      s.logo_install_done = true;
      auto res = safetyhook::MidHook::create(target, OnBootSequenceHook, safetyhook::MidHook::StartDisabled);
      if (res)
      {
         s.logo_hook = std::move(*res);
         logo_hook_ok.store(static_cast<bool>(s.logo_hook.enable()), std::memory_order_release);
      }
      return logo_hook_ok.load(std::memory_order_relaxed);
   }

   // The logos are over long before the other hooks go in at Present 32, so this one goes in as soon as the code is unpacked
   inline void TryInstallLogoHook()
   {
      auto& s = Get();
      if (s.logo_install_done) return;
      const HMODULE exe = GetModuleHandleW(L"BLUE_REFLECTION.exe");
      if (!exe || ++s.logo_install_tries > 600u)
      {
         s.logo_install_done = true;
         return;
      }
      s.exe_base = reinterpret_cast<uintptr_t>(exe);
      InstallLogoHook(s.exe_base);
   }

   // The engine multiplies its frame time by [ctrl+0x8]%, which it refreshes from [ctrl+0xC] every frame (0x006D6B60, 0x006D6C20).
   // Battles are recognised by [app+0xD8], the longest frame time allowed: 1.0 during battles (0x0085888E), 0.05005 otherwise.
   inline void UpdateBattleSpeed(bool allow = true)
   {
      auto& s = Get();
      uintptr_t ctrl = 0;
      bool in_battle = false;
      if (s.exe_base && IsAddressReadable(s.exe_base + 0x01B9BCB8u, 8))
      {
         const uintptr_t app = *reinterpret_cast<const uintptr_t*>(s.exe_base + 0x01B9BCB8u);
         if (IsAddressReadable(app + 0xD8u, 4) && IsAddressReadable(app + 0x2A8u, 8))
         {
            in_battle = std::fabs(*reinterpret_cast<const float*>(app + 0xD8u) - 1.f) < 0.01f;
            ctrl = *reinterpret_cast<const uintptr_t*>(app + 0x2A8u);
            if (!IsAddressWritable(ctrl, 0x18)) ctrl = 0;
         }
      }
      live_in_battle.store(in_battle, std::memory_order_relaxed);
      if (ctrl != s.battle_speed_ctrl)
      {
         s.battle_speed_ctrl = ctrl;
         s.we_modified_battle_speed = false;
      }
      if (!ctrl)
      {
         live_battle_speed_pct.store(kVanillaSpeedPct, std::memory_order_relaxed);
         return;
      }

      int32_t& speed = *reinterpret_cast<int32_t*>(ctrl + 0xCu);
      // Never touch a value that is neither the default nor our own
      const bool ours = s.we_modified_battle_speed && speed == s.battle_speed_written;
      if (allow && battle_speed_enabled && in_battle)
      {
         const float scale = std::isfinite(battle_speed_scale) ? std::clamp(battle_speed_scale, 1.f, 2.5f) : 1.f;
         const int32_t wanted = std::clamp(int32_t(std::lround(scale * 100.f)), 100, 250);
         if (ours || speed == kVanillaSpeedPct)
         {
            if (speed != wanted) speed = wanted;
            s.battle_speed_written = wanted;
            s.we_modified_battle_speed = true;
         }
         else s.we_modified_battle_speed = false;
      }
      else if (s.we_modified_battle_speed)
      {
         if (ours) speed = kVanillaSpeedPct;
         s.we_modified_battle_speed = false;
      }
      live_battle_speed_pct.store(speed, std::memory_order_relaxed);
   }

   // The stage constructor sets every distance to -1 (unlimited), then the stage file sets them once. The engine reads them every frame,
   // so scaling them in place is enough, and any value that isn't the one we wrote is a new vanilla one.
   inline void UpdateDrawDistance(bool allow = true)
   {
      auto& s = Get();
      uintptr_t stage = 0;
      if (s.exe_base && IsAddressReadable(s.exe_base + 0x0187F2A0u, 8))
      {
         stage = *reinterpret_cast<const uintptr_t*>(s.exe_base + 0x0187F2A0u);
         if (!IsAddressWritable(stage + 0x148u, 0x18)) stage = 0;
      }
      if (stage != s.draw_stage)
      {
         s.draw_stage = stage;
         std::fill(std::begin(s.draw_orig), std::end(s.draw_orig), 0.f);
      }
      bool extended = false;
      if (stage)
      {
         const float scale = (allow && extended_draw_distance && std::isfinite(draw_distance_scale)) ? std::clamp(draw_distance_scale, 1.f, 3.f) : 1.f;
         for (size_t i = 0; i < std::size(kDrawDistanceOffsets); i++)
         {
            float& value = *reinterpret_cast<float*>(stage + kDrawDistanceOffsets[i]);
            const float current = value;
            if (s.draw_orig[i] == 0.f || current != s.draw_applied[i])
            {
               s.draw_orig[i] = 0.f;
               if (!(current >= 1000.f && current <= 500000.f)) continue; // Also skips -1 (unlimited) and NaN
               s.draw_orig[i] = current;
               s.draw_applied[i] = current;
            }
            const float wanted = s.draw_orig[i] * scale;
            if (current != wanted) value = wanted;
            s.draw_applied[i] = wanted;
            extended |= wanted != s.draw_orig[i];
         }
      }
      live_draw_distance_extended.store(extended, std::memory_order_relaxed);
   }

   // Mutes the game's own audio sessions (the ones in the Windows volume mixer) while another application has focus.
   // Every COM call runs on a short lived thread, started only when the focus changes (or to retry with a growing delay), so Present never waits for the audio service.
   // Windows remembers the mute of an application across launches: a marker file says that the mute is ours, so that
   // the next launch undoes it if the game was closed or killed while it was in the background.
   namespace BackgroundMute
   {
      enum class Op : int { Mute, Unmute, Recover };

      struct Data
      {
         std::timed_mutex mutex;                   // Guards "muted" and "mta_cookie"
         std::vector<ISimpleAudioVolume*> muted;   // Sessions that weren't muted before we muted them
         CO_MTA_USAGE_COOKIE mta_cookie = nullptr; // Keeps "muted" valid after the thread that got them is gone
         std::atomic<bool> busy = false;
         std::atomic<bool> applied = false;
         std::atomic<bool> recovered = false;
         std::atomic<bool> stopped = false;

         // Present thread only
         bool started = false;
         bool wanted = false;
         bool recover = false;
         uint32_t tries = 0;
         uint64_t next_try_ms = 0;
         uint64_t last_focus_ms = 0;
      };

      inline Data& GetData()
      {
         static Data& d = *new Data();
         return d;
      }

      inline std::wstring GetMarkerPath()
      {
         wchar_t dir[MAX_PATH + 1] = {};
         const DWORD len = GetTempPathW(DWORD(std::size(dir)), dir);
         if (len == 0 || len >= std::size(dir)) return {};
         return std::wstring(dir) + L"luma-blue-reflection-muted.flag";
      }
      inline bool HasMarker()
      {
         const std::wstring path = GetMarkerPath();
         return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
      }
      inline void SetMarker(bool set)
      {
         const std::wstring path = GetMarkerPath();
         if (path.empty()) return;
         if (!set)
         {
            DeleteFileW(path.c_str());
            return;
         }
         const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
         if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
      }

      // Calls "func" with the volume of every audio session of this process, on every active output. Returns how many there were
      template<typename F>
      uint32_t ForEachSession(F&& func)
      {
         uint32_t found = 0;
         IMMDeviceEnumerator* enumerator = nullptr;
         if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator))) || !enumerator)
            return 0;
         IMMDeviceCollection* devices = nullptr;
         UINT device_count = 0;
         if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices)) && devices)
            devices->GetCount(&device_count);
         for (UINT i = 0; i < device_count; i++)
         {
            IMMDevice* device = nullptr;
            IAudioSessionManager2* manager = nullptr;
            IAudioSessionEnumerator* sessions = nullptr;
            int session_count = 0;
            if (SUCCEEDED(devices->Item(i, &device)) && device &&
                SUCCEEDED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_INPROC_SERVER, nullptr, reinterpret_cast<void**>(&manager))) && manager &&
                SUCCEEDED(manager->GetSessionEnumerator(&sessions)) && sessions)
               sessions->GetCount(&session_count);
            for (int j = 0; j < session_count; j++)
            {
               IAudioSessionControl* control = nullptr;
               IAudioSessionControl2* control2 = nullptr;
               ISimpleAudioVolume* volume = nullptr;
               DWORD pid = 0;
               if (SUCCEEDED(sessions->GetSession(j, &control)) && control &&
                   SUCCEEDED(control->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(&control2))) && control2 &&
                   SUCCEEDED(control2->GetProcessId(&pid)) && pid == GetCurrentProcessId() &&
                   SUCCEEDED(control->QueryInterface(__uuidof(ISimpleAudioVolume), reinterpret_cast<void**>(&volume))) && volume)
               {
                  found++;
                  func(volume);
               }
               if (volume) volume->Release();
               if (control2) control2->Release();
               if (control) control->Release();
            }
            if (sessions) sessions->Release();
            if (manager) manager->Release();
            if (device) device->Release();
         }
         if (devices) devices->Release();
         enumerator->Release();
         return found;
      }

      // Needs "mutex". "release" is false inside DllMain, where the interfaces are better leaked than torn down
      inline void UnmuteOurs(Data& d, bool release)
      {
         bool ok = true;
         for (ISimpleAudioVolume* volume : d.muted)
         {
            ok &= SUCCEEDED(volume->SetMute(FALSE, nullptr));
            if (release) volume->Release();
         }
         if (!d.muted.empty() && ok) SetMarker(false);
         d.muted.clear();
         d.applied.store(false, std::memory_order_release);
         live_background_muted.store(false, std::memory_order_relaxed);
      }

      inline void Run(Data& d, Op op)
      {
         const std::lock_guard lock(d.mutex);
         if (op == Op::Unmute)
         {
            UnmuteOurs(d, true);
            return;
         }
         if (!d.mta_cookie && FAILED(CoIncrementMTAUsage(&d.mta_cookie))) return;
         const bool left_muted = HasMarker(); // By a previous launch. Its mute is ours, not the user's
         if (op == Op::Recover)
         {
            bool ok = true;
            const uint32_t found = ForEachSession([&](ISimpleAudioVolume* volume) { if (left_muted) ok &= SUCCEEDED(volume->SetMute(FALSE, nullptr)); });
            if (found != 0 && ok)
            {
               SetMarker(false);
               d.recovered.store(true, std::memory_order_release);
            }
            return;
         }
         const uint32_t found = ForEachSession([&](ISimpleAudioVolume* volume)
         {
            BOOL old_mute = FALSE;
            if (FAILED(volume->GetMute(&old_mute)) || (old_mute && !left_muted)) return; // Muted by the user: not ours to undo
            if (!old_mute)
            {
               SetMarker(true);
               if (FAILED(volume->SetMute(TRUE, nullptr))) return;
            }
            volume->AddRef();
            d.muted.push_back(volume);
         });
         if (found == 0) return; // The game hasn't opened its audio yet
         d.applied.store(true, std::memory_order_release);
         d.recovered.store(true, std::memory_order_release);
         live_background_muted.store(!d.muted.empty(), std::memory_order_relaxed);
      }

      struct Job
      {
         Op op;
         HMODULE module;
      };

      inline DWORD WINAPI ThreadMain(void* param)
      {
         const Job job = *static_cast<Job*>(param);
         delete static_cast<Job*>(param);
         {
            auto& d = GetData();
            const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            // RPC_E_CHANGED_MODE: somebody else already set this thread up, COM is usable but isn't ours to uninitialize
            if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) Run(d, job.op);
            if (SUCCEEDED(hr)) CoUninitialize();
            d.busy.store(false, std::memory_order_release);
         }
         FreeLibraryAndExitThread(job.module, 0);
      }

      inline void Start(Data& d, Op op)
      {
         // The thread holds a reference on this module, so it can't be unloaded under it
         HMODULE module = nullptr;
         if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&ThreadMain), &module)) return;
         d.busy.store(true, std::memory_order_release);
         Job* const job = new Job{ op, module };
         if (const HANDLE thread = CreateThread(nullptr, 0, ThreadMain, job, 0, nullptr))
         {
            CloseHandle(thread);
            return;
         }
         delete job;
         d.busy.store(false, std::memory_order_release);
         FreeLibrary(module);
      }

      // "foreground" is null for a moment while Windows switches between windows, that isn't a focus loss yet
      inline void Update(bool focused, bool has_foreground, uint64_t now_ms)
      {
         auto& d = GetData();
         if (d.stopped.load(std::memory_order_acquire)) return;
         if (!d.started)
         {
            d.started = true;
            d.last_focus_ms = now_ms;
            d.recover = HasMarker();
         }
         if (focused) d.last_focus_ms = now_ms;
         const bool background = !focused && (has_foreground || now_ms - d.last_focus_ms > 500u);
         const bool wanted = mute_in_background && background;
         if (wanted != d.wanted)
         {
            d.wanted = wanted;
            d.tries = 0;
            d.next_try_ms = 0;
         }
         if (d.recovered.load(std::memory_order_acquire)) d.recover = false;
         const bool applied = d.applied.load(std::memory_order_acquire);
         if (wanted == applied && (wanted || !d.recover)) return;
         if (d.busy.load(std::memory_order_acquire) || now_ms < d.next_try_ms) return;
         // Only repeats while the game has no audio session yet: after 1, 2, 4, 8, then every 15 seconds
         d.next_try_ms = now_ms + (std::min)(1000ull << (std::min)(d.tries++, 4u), 15000ull);
         Start(d, wanted ? Op::Mute : (applied ? Op::Unmute : Op::Recover));
      }

      // Runs inside DllMain: only calls the interfaces we already have, no COM setup and no waiting on threads
      inline void Shutdown()
      {
         auto& d = GetData();
         d.stopped.store(true, std::memory_order_release);
         const std::unique_lock lock(d.mutex, std::chrono::milliseconds(100));
         if (lock.owns_lock()) UnmuteOurs(d, false);
      }
   }

   inline void TryInstall()
   {
      TryInstallLogoHook();
      if (installed.load(std::memory_order_acquire)) return;
      auto& s = Get();
      if (++s.present_count < 32) return;

      const HMODULE exe = GetModuleHandleW(L"BLUE_REFLECTION.exe");
      installed.store(true, std::memory_order_release);
      if (!exe)
      {
         s.status = "Inactive (non-game host)";
         return;
      }

      const auto* base = reinterpret_cast<const uint8_t*>(exe);
      s.exe_base = reinterpret_cast<uintptr_t>(exe);

      // 1. FMBrainUser::ComputeMove+0x7B (0x0089AC6B) — Sprint + True 360-degree movement
      static constexpr uint8_t kMoveBytes[16] = {
         0xF3, 0x0F, 0x10, 0x4C, 0x24, 0x2C, 0x48, 0x8D,
         0x4C, 0x24, 0x40, 0xE8, 0xE9, 0xEC, 0x79, 0xFF
      };
      bool ok_move = false;
      if (CameraTools::VerifyReadableBytes(base + 0x0089AC6Bu, kMoveBytes, sizeof(kMoveBytes)))
      {
         auto res = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x0089AC6Bu), OnComputeMoveHook, safetyhook::MidHook::StartDisabled);
         if (res) { s.move_hook = std::move(*res); ok_move = static_cast<bool>(s.move_hook.enable()); }
      }

      // 2. B3Balloon auto-advance check (0x00311A05) — Voice-aware Cutscene Autoplay
      static constexpr uint8_t kBalloonBytes[17] = {
         0x48, 0x8B, 0x4C, 0x24, 0x50, 0xE8, 0x08, 0xEE,
         0xD3, 0xFF, 0x0F, 0xB6, 0xC0, 0x85, 0xC0, 0x74, 0x2C
      };
      bool ok_auto = false;
      if (CameraTools::VerifyReadableBytes(base + 0x00311A05u, kBalloonBytes, sizeof(kBalloonBytes)))
      {
         if (IsAddressReadable(s.exe_base + 0x00322400u, 8))
            s.fn_is_voice_playing = reinterpret_cast<FnIsVoicePlaying>(const_cast<uint8_t*>(base + 0x00322400u));
         auto res = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x00311A05u), OnBalloonAutoplayHook, safetyhook::MidHook::StartDisabled);
         if (res) { s.autoplay_hook = std::move(*res); ok_auto = static_cast<bool>(s.autoplay_hook.enable()); }
      }

      // 3. Movie::Update (0x00748DF0 & 0x00748DFD) — Skip any FMV
      static constexpr uint8_t kMovieBytes[16] = {
         0x48, 0x8B, 0x44, 0x24, 0x30, 0x0F, 0xB6, 0x40,
         0x78, 0x85, 0xC0, 0x74, 0x0E, 0x48, 0x8B, 0x44
      };
      static constexpr uint8_t kMovieBtnBytes[7] = {
         0x0F, 0xB6, 0xC0, 0x85, 0xC0, 0x74, 0x1B
      };
      bool ok_movie = false;
      if (CameraTools::VerifyReadableBytes(base + 0x00748DF4u, kMovieBytes, sizeof(kMovieBytes)))
      {
         auto res = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x00748DFDu), OnMovieSkippableHook, safetyhook::MidHook::StartDisabled);
         if (res) { s.movie_skip_hook = std::move(*res); ok_movie = static_cast<bool>(s.movie_skip_hook.enable()); }
         if (ok_movie && CameraTools::VerifyReadableBytes(base + 0x00748DEDu, kMovieBtnBytes, sizeof(kMovieBtnBytes)))
         {
            auto res2 = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x00748DF0u), OnMovieButtonHook, safetyhook::MidHook::StartDisabled);
            if (res2) { s.movie_btn_hook = std::move(*res2); (void)s.movie_btn_hook.enable(); }
         }
      }

      move_hook_ok.store(ok_move, std::memory_order_release);
      autoplay_hook_ok.store(ok_auto, std::memory_order_release);
      movie_hook_ok.store(ok_movie, std::memory_order_release);

      char buf[128];
      snprintf(buf, sizeof(buf), "Active (Move/Sprint=%d Autoplay=%d SkipFMV=%d SkipLogos=%d)", int(ok_move), int(ok_auto), int(ok_movie), int(logo_hook_ok.load()));
      s.status = buf;
      reshade::log::message(reshade::log::level::info, ("Blue Reflection QoLTools: " + s.status).c_str());
   }

   inline void OnPresent()
   {
      TryInstall();
      CameraTools::fix_stick_deadzones = smooth_360_movement;
      UpdateBattleSpeed();
      UpdateDrawDistance();
      auto& s = Get();

      DWORD pid = 0;
      const HWND foreground = GetForegroundWindow();
      GetWindowThreadProcessId(foreground, &pid);
      const bool focused = (pid == GetCurrentProcessId());
      if (s.exe_base) BackgroundMute::Update(focused, foreground != nullptr, GetTickCount64());

      if (!focused)
      {
         s.prev_l3 = false;
         s.prev_rb = false;
         s.prev_f7 = false;
         s.prev_f6 = false;
         s.prev_skip_key = false;
         s.want_sprint.store(always_sprint, std::memory_order_relaxed);
         return;
      }

      // Sprint & cutscene inputs from gamepad
      float rt = 0.f;
      bool rb = false, l3 = false, r3 = false, btn_start = false, btn_b = false;
      CameraTools::GetQoLPadState(rt, rb, l3, r3, btn_start, btn_b);

      // F7 hotkey (anytime) or RB (during cutscenes / active dialogue balloons, never interfering with FreeSpace! RB in exploration) toggles Cutscene Autoplay
      const bool f7 = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
      const uint64_t now_ms = GetTickCount64();
      const uint64_t balloon_ms = s.last_balloon_ms.load(std::memory_order_relaxed);
      const bool in_dialogue_or_cutscene = CameraTools::in_cutscene_last.load(std::memory_order_relaxed) ||
                                           (balloon_ms != 0u && now_ms - balloon_ms < 500u);
      const bool rb_autoplay_edge = rb && !s.prev_rb && in_dialogue_or_cutscene && !CameraTools::free_cam;
      if (!suppress_hotkeys && ((f7 && !s.prev_f7) || rb_autoplay_edge))
      {
         cutscene_autoplay = !cutscene_autoplay;
         s.last_toggle_ms.store(now_ms, std::memory_order_relaxed);
         s.last_toggle_value.store(cutscene_autoplay, std::memory_order_relaxed);
      }
      s.prev_f7 = f7;
      s.prev_rb = rb;

      const bool f6 = (GetAsyncKeyState(VK_F6) & 0x8000) != 0;
      if (!suppress_hotkeys && f6 && !s.prev_f6) battle_speed_enabled = !battle_speed_enabled;
      s.prev_f6 = f6;

      const bool l3_only = l3 && !r3 && !CameraTools::free_cam;
      if (l3_only && !s.prev_l3)
      {
         const bool next = !live_sprint_toggle.load(std::memory_order_relaxed);
         live_sprint_toggle.store(next, std::memory_order_relaxed);
      }
      s.prev_l3 = l3_only;

      const bool shift_held = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
      const bool rt_held = rt > 0.35f;
      const bool sprint_now = always_sprint || shift_held || rt_held || live_sprint_toggle.load(std::memory_order_relaxed);
      s.want_sprint.store(sprint_now, std::memory_order_relaxed);

      // FMV skip input edge: Esc / Space / Gamepad Start / Gamepad B
      const bool skip_now = ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) ||
                            ((GetAsyncKeyState(VK_SPACE) & 0x8000) != 0) ||
                            btn_start || btn_b;
      if (skip_now && !s.prev_skip_key)
         s.fmv_skip_pressed.store(true, std::memory_order_release);
      else if (!skip_now)
         s.fmv_skip_pressed.store(false, std::memory_order_relaxed);
      s.prev_skip_key = skip_now;
   }

   inline void Shutdown(bool process_terminating = false)
   {
      if (process_terminating) return;
      auto& s = Get();
      UpdateBattleSpeed(false);
      UpdateDrawDistance(false);
      BackgroundMute::Shutdown();
      if (s.logo_hook) (void)s.logo_hook.disable();
      if (s.move_hook) (void)s.move_hook.disable();
      if (s.autoplay_hook) (void)s.autoplay_hook.disable();
      if (s.movie_btn_hook) (void)s.movie_btn_hook.disable();
      if (s.movie_skip_hook) (void)s.movie_skip_hook.disable();
      const uint64_t deadline = GetTickCount64() + 50u;
      while (active_calls.load(std::memory_order_acquire) != 0u && GetTickCount64() < deadline)
         Sleep(0);
      s.move_hook = {};
      s.autoplay_hook = {};
      s.movie_btn_hook = {};
      s.movie_skip_hook = {};
      s.logo_hook = {};
      logo_hook_ok.store(false, std::memory_order_release);
      move_hook_ok.store(false, std::memory_order_release);
      autoplay_hook_ok.store(false, std::memory_order_release);
      movie_hook_ok.store(false, std::memory_order_release);
   }
}
