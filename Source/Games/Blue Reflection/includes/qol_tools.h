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
//     Up to 4x. The step per frame is limited, see GetSprintStep().
//  2. Hinako True 360-Degree Analog Movement:
//     At the same hook (0x0089AC6B), replaces Koei Tecmo's aggressive axial cross-deadzone (0x00C5B3F0 + 0x00C595C0)
//     with a smooth circular radial deadzone from full 16-bit XInput (or raw DirectInput) analog stick values.
//  3. Cutscene Autoplay (RB in dialogue, F7, or the settings):
//     Hook at B3Balloon's input handling (BLUE_REFLECTION.exe+0x00311A05). Voiced lines move on a short beat after the voice really ended, the others after
//     a reading time that depends on the text, see AutoplayPacer. Uses the game's own silent auto-advance (no click SFX).
//     Choices belong to another class (BalloonSelectMode) that never runs this code, so they are never answered.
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
   inline float sprint_multiplier = 1.45f;      // 1x .. 4x (animation rate scales proportionally!)
   inline bool smooth_360_movement = true;      // Replaces axial cross-deadzone with smooth circular 360-degree analog control
   inline bool fix_foot_slide = true;           // Matches walk/run animation playback rate to Hinako's measured G1MS+G1A foot stance velocity
   inline bool cutscene_autoplay = false;       // Toggleable via ImGui, RB (during cutscenes), or F7 hotkey
   inline float autoplay_delay_sec = 1.0f;      // Pace: scales the pause after a voice (0.50 s at 1) and the reading time of unvoiced lines
   inline bool autoplay_indicator = true;       // Draws the autoplay badge during cutscenes (auto-hides on no player input)
   inline int autoplay_button_family = 1;       // Button name on the badge: 1 = RB, 2 = R1, 3 = R (as ControllerPrompts::GetActiveFamily())
   inline std::atomic<bool> last_input_is_gamepad = false; // Tracks whether the last active input was gamepad vs keyboard/mouse
   inline bool skip_fmv = true;                 // Unlocks skipping on all FMVs (Esc / Space / Start / B)

   inline bool battle_speed_enabled = false;    // Toggleable via ImGui or F6
   inline float battle_speed_scale = 1.5f;      // 1.0x .. 2.5x
   inline bool battle_speed_indicator = true;   // Draws a compact speed badge to the right of the battle timeline when sped up
   inline bool extended_draw_distance = true;   // Scales the stage's NPC/object/effect draw distances (usually 100 m)
   inline float draw_distance_scale = 2.0f;     // 1.0x .. 3.0x
   inline bool skip_startup_logos = true;       // Skips the logos shown after the boot loading finished (~6 s)
   inline bool mute_in_background = true;       // Mutes the game while another application has focus
   inline bool suppress_hotkeys = false;        // Set while native Settings menu is open so F6/F7/RB don't collide

   // Snapshot of live Cutscene Autoplay state for the built-in badge or an external GUI skin
   struct AutoplayHudState
   {
      bool enabled = false;             // Cutscene autoplay currently ON
      bool in_dialogue = false;         // Active dialogue balloon or cutscene
      bool line_active = false;         // A line is on screen (not just a cutscene, or a choice)
      bool visible = false;             // Indicator should be drawn right now (also briefly true on toggle off)
      bool input_active = false;        // Recent player input (controller/keyboard/mouse/toggle); fades out when idle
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
   inline std::atomic<bool> foot_slide_hook_ok = false;
   inline std::atomic<bool> autoplay_hook_ok = false;
   inline std::atomic<bool> movie_hook_ok = false;
   inline std::atomic<uint32_t> active_calls = 0;

   inline std::atomic<bool> live_sprinting = false;
   inline std::atomic<float> live_sprint_scale = 1.f;
   inline std::atomic<bool> live_sprint_toggle = false;
   inline std::atomic<int32_t> live_move_motion_id = 0;
   inline std::atomic<float> live_move_speed_cm_s = 0.f;
   inline std::atomic<float> live_anim_rate = 1.f;
   inline std::atomic<float> live_vanilla_anim_rate = 1.f;
   inline std::atomic<bool> live_battle_speed_hud_visible = false;
   inline std::atomic<uint32_t> move_hits = 0;
   inline std::atomic<uint32_t> autoplay_advances = 0;
   inline std::atomic<uint32_t> fmv_skips = 0;

   inline std::atomic<bool> logo_hook_ok = false;
   inline std::atomic<uint32_t> logo_skips = 0;
   inline std::atomic<bool> live_in_battle = false;
   inline std::atomic<bool> live_battle_on_top = false;       // GameModeBattle is top of Core's stack (not covered by pause/menu)
   inline std::atomic<bool> live_in_battle_result = false;    // Victory animation / results screen / boss death sequence
   inline std::atomic<bool> live_in_choice = false;           // Choice/selection prompt is active (hides Autoplay indicator)
   inline std::atomic<uint32_t> live_choice_source_rva = 0;   // Active choice mode/hook RVA (0 when no choice is open)
   inline std::atomic<uint32_t> live_last_balloon_caller_rva = 0; // Return RVA of last B3Balloon::HandleInput caller (0x30A5FA = B3BalloonManager)
   inline std::atomic<int32_t> live_battle_speed_pct = 100;   // What the engine's speed controller currently holds
   inline std::atomic<bool> live_draw_distance_extended = false;
   inline std::atomic<bool> live_background_muted = false;   // We are currently muting the game
#if DEVELOPMENT // Both belong to event_launcher.h
   inline std::atomic<bool> external_speed_override = false; // Somebody else owns the speed of the game, so UpdateBattleSpeed doesn't write it
   inline std::atomic<bool> dev_instant_dialogue = false;    // Every line moves on as soon as the game lets it
#endif

   using FnIsVoicePlaying = uint8_t(__fastcall*)(int32_t);

   struct ActiveCallGuard
   {
      ActiveCallGuard() { active_calls.fetch_add(1, std::memory_order_acquire); }
      ~ActiveCallGuard() { active_calls.fetch_sub(1, std::memory_order_release); }
   };

   constexpr int32_t kVanillaSpeedPct = 100;
   // Distances in cm, in the order the stage file names them: chara, obj1, obj2, obj3, eff. "objLandmark" (+0x158, 2000 m) is left alone.
   constexpr uintptr_t kDrawDistanceOffsets[5] = { 0x148u, 0x14Cu, 0x150u, 0x154u, 0x15Cu };

   inline float ClampSetting(float value, float low, float high, float fallback)
   {
      return std::isfinite(value) ? std::clamp(value, low, high) : fallback;
   }

   // Sprint. The character controller (0x00AEB9D0) sweeps the move against the stage, so walls hold at any speed, but it seems to gather small separate
   // colliders (doors, props) around the start position only. Vanilla never steps further than 32.5 cm (650 cm/s with the engine's longest 50 ms frame),
   // so sprinting stops growing at 45 cm per frame: 4x is complete from 60 fps in the school (26.7 cm) and in The Common (43.3 cm), and is reduced below that.
   constexpr float kMinSprint = 1.f;
   constexpr float kMaxSprint = 4.f;
   constexpr float kMaxSprintStepCm = 45.f;
   inline float GetSprintStep(float vanilla_step, float scale)
   {
      if (!std::isfinite(vanilla_step) || vanilla_step <= 0.f || vanilla_step >= 5000.f) return vanilla_step;
      const float step = vanilla_step * ClampSetting(scale, kMinSprint, kMaxSprint, 1.f);
      return (std::min)(step, (std::max)(vanilla_step, kMaxSprintStepCm));
   }

   // Reading weight of a UTF-8 dialogue line: 1 per letter or space, 2.2 per kana, kanji or hangul, 1.5 per button icon. <CR>, <CLxx>... count as nothing.
   inline float CountReadingChars(const char* text, size_t length)
   {
      float count = 0.f;
      for (size_t i = 0; i < length;)
      {
         const uint8_t c = uint8_t(text[i]);
         if (c == '<')
         {
            size_t end = i + 1;
            while (end < length && end - i <= 8 && ((text[end] >= 'A' && text[end] <= 'Z') || (text[end] >= '0' && text[end] <= '9'))) end++;
            if (end < length && end > i + 1 && text[end] == '>')
            {
               if (text[i + 1] == 'I' && text[i + 2] == 'M') count += 1.5f;
               i = end + 1;
               continue;
            }
         }
         if (c < 0x20)
         {
            i++;
            continue;
         }
         const size_t bytes = c < 0xC0 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
         uint32_t code = bytes == 1 ? c : c & (0x7Fu >> bytes);
         size_t used = 1;
         while (used < bytes && i + used < length && (uint8_t(text[i + used]) & 0xC0) == 0x80) code = (code << 6) | (uint8_t(text[i + used++]) & 0x3Fu);
         i += used;
         const bool wide = used == bytes && ((code >= 0x3041 && code <= 0x30FF) || (code >= 0x3400 && code <= 0x9FFF) || (code >= 0xAC00 && code <= 0xD7A3) ||
                                             (code >= 0xF900 && code <= 0xFAFF) || (code >= 0x20000 && code <= 0x3FFFF));
         count += wide ? 2.2f : 1.f;
      }
      return count;
   }

   // Decides when autoplay moves on. Knows nothing about the game's memory, so it can be tested on its own
   struct AutoplayPacer
   {
      enum class Phase : int { Idle, Text, Voice, Countdown };

      struct Input
      {
         uintptr_t balloon = 0;
         int32_t line = -1;
         int32_t state = 0;          // B3Balloon+0x710: 1 opening, 2 and 3 line starting, 4 ready, 5 ready (last line), 6 closing
         bool can_advance = false;
         bool held = false;          // Paused by the game, or a menu is open
         bool advancing = false;     // Something else already moves on: manual confirm, an advance on its way, or fast skip
         bool has_voice = false;     // The line has a voice clip
         bool voice_playing = false; // That clip is audible right now
         bool other_voice = false;   // A voice that doesn't belong to the line (event script)
         float reading_chars = 0.f;
         float dt = 0.f;
         float pace = 1.f;           // "autoplay_delay_sec"
         bool enabled = false;
      };

      static constexpr float kVoiceBeat = 0.50f;       // From the end of the voice to the next line
      static constexpr float kVoiceDebounce = 0.14f;   // Silence shorter than this isn't the end of the voice
      static constexpr float kVoiceStartWait = 1.5f;   // A clip that didn't start by then is missing: the line is paced as unvoiced
      static constexpr float kOtherVoiceLimit = 20.f;
      static constexpr float kVoicedReading = 0.50f;   // Part of the reading time that also applies to voiced lines (short clip, long text)
      static constexpr float kAdvanceLatch = 1.f;      // The game takes a frame or two to react to an advance. Never ask twice for the same line

      uintptr_t balloon = 0;
      int32_t line = -1;
      int32_t state = 0;
      bool voice_heard = false;
      float line_sec = 0.f;
      float ready_sec = 0.f;
      float quiet_sec = 0.f;
      float other_voice_sec = 0.f;
      float latch_sec = 0.f;
      float countdown_sec = 0.f;
      Phase phase = Phase::Idle;
      float progress = 0.f;

      static float GetReadingTime(float chars, float pace) { return std::clamp(1.00f + chars * 0.044f, 1.55f, 7.2f) * pace; }

      bool IsNewLine(uintptr_t new_balloon, int32_t new_line, int32_t new_state) const
      {
         return new_balloon != balloon || new_line != line || (new_state < 4 && state >= 4);
      }

      void Stop(Phase new_phase)
      {
         phase = new_phase;
         progress = quiet_sec = countdown_sec = 0.f;
      }

      // Call once per game frame. True = move on now
      bool Step(const Input& in)
      {
         if (IsNewLine(in.balloon, in.line, in.state))
         {
            *this = {};
            balloon = in.balloon;
            line = in.line;
         }
         state = in.state;
         const float dt = std::clamp(in.dt, 0.f, 0.1f);
         line_sec += dt;

         if (in.advancing)
         {
            latch_sec = kAdvanceLatch;
            Stop(Phase::Idle);
            return false;
         }
         if (latch_sec > 0.f)
         {
            latch_sec -= dt;
            Stop(Phase::Idle);
            return false;
         }

         const bool own_voice = in.has_voice && in.voice_playing;
         voice_heard |= own_voice;
         const bool voice_pending = in.has_voice && !voice_heard && line_sec < kVoiceStartWait;
         const bool other_voice = !in.has_voice && in.other_voice && other_voice_sec < kOtherVoiceLimit;
         if (other_voice) other_voice_sec += dt;

         if ((in.state != 4 && in.state != 5) || !in.can_advance || in.held)
         {
            Stop(own_voice || other_voice ? Phase::Voice : Phase::Text);
            return false;
         }
         ready_sec += dt;
         if (own_voice || voice_pending || other_voice)
         {
            Stop(Phase::Voice);
            return false;
         }
         if (!in.enabled)
         {
            Stop(Phase::Idle);
            return false;
         }

         quiet_sec += dt;
         const float pace = ClampSetting(in.pace, 0.2f, 5.f, 1.f);
         const float reading = GetReadingTime(in.reading_chars, pace) * (voice_heard ? kVoicedReading : 1.f);
         const float beat = (std::max)(kVoiceBeat * pace, kVoiceDebounce + 0.1f);
         const float remaining = (std::max)(beat - quiet_sec, reading - ready_sec);
         countdown_sec = (std::max)(countdown_sec, remaining + dt);
         if (remaining <= 0.f)
         {
            latch_sec = kAdvanceLatch;
            Stop(Phase::Idle);
            return true;
         }
         const bool debounce = (voice_heard || other_voice_sec > 0.f) && quiet_sec < kVoiceDebounce;
         phase = debounce ? Phase::Voice : Phase::Countdown;
         progress = debounce ? 0.f : std::clamp(1.f - remaining / countdown_sec, 0.f, 1.f);
         return false;
      }
   };

   // The game has its own "Text Auto-Advance" setting, and while it is on, RB also flips the game's flag. This keeps the flag and our toggle the same,
   // whichever of the two sees the button first, and also follows pads and keys that only the game can read.
   struct AutoplayNativeSync
   {
      static constexpr float kHoldTime = 0.3f;

      bool started = false;
      bool agreed = false;
      float push_sec = 0.f;
      float differs_sec = 0.f;

      // Returns true when "ours" was changed. Every dialogue starts with the flag from the save file, which isn't somebody pressing a button
      bool Step(bool& ours, bool& native, bool dialogue_starts, float dt)
      {
         if (!started)
         {
            started = true;
            agreed = ours || native;
            const bool changed = ours != agreed;
            ours = native = agreed;
            return changed;
         }
         if (ours != agreed || dialogue_starts) // We were toggled: insist for a moment, as the game may still react to the same button
         {
            agreed = ours;
            push_sec = kHoldTime;
         }
         if (push_sec > 0.f)
         {
            push_sec -= dt;
            differs_sec = 0.f;
            native = agreed;
         }
         else if (native == agreed) differs_sec = 0.f;
         else if ((differs_sec += dt) >= kHoldTime) // Only the game was toggled
         {
            differs_sec = 0.f;
            ours = agreed = native;
            return true;
         }
         return false;
      }
   };

   struct State
   {
      safetyhook::MidHook move_hook;
      safetyhook::MidHook anim_rw_hook;
      safetyhook::MidHook anim_rfl_hook;
      safetyhook::MidHook rfl_thresh_hook;
      safetyhook::MidHook autoplay_hook;
      safetyhook::MidHook choice_hook;
      safetyhook::MidHook movie_btn_hook;
      safetyhook::MidHook movie_skip_hook;
      safetyhook::MidHook logo_hook;
      bool logo_install_done = false;
      uint32_t logo_install_tries = 0;
      uintptr_t exe_base = 0;
      FnIsVoicePlaying fn_is_voice_playing = nullptr;      // By voice handle
      FnIsVoicePlaying fn_is_voice_slot_playing = nullptr; // By slot. 0 is used by dialogue and by event scripts
      const int32_t* auto_setting = nullptr;               // The game's "Text Auto-Advance" setting, 1 = on

      // Sprint & hotkey state (updated on Present, read in hooks)
      std::atomic<bool> want_sprint = false;
      std::atomic<bool> fmv_skip_pressed = false;
      std::atomic<uint64_t> last_balloon_ms = 0;
      std::atomic<uint64_t> last_choice_ms = 0;
      bool prev_l3 = false;
      bool prev_rb = false;
      bool prev_f7 = false;
      bool prev_f6 = false;
      bool prev_skip_key = false;
      float idle_timer = 0.f;
      float cur_sprint_scale = 1.f;
      std::chrono::steady_clock::time_point last_move_tick = std::chrono::steady_clock::now();

      // Cutscene autoplay state (game thread only inside B3Balloon hook)
      AutoplayPacer pacer;
      AutoplayNativeSync native_sync;
      int32_t line_voice = -1;
      bool line_has_voice = false;
      float line_chars = 0.f;
      std::chrono::steady_clock::time_point last_balloon_tick = std::chrono::steady_clock::now();

      // Atomic HUD bridge (written by B3Balloon hook & OnPresent, read by OSD overlay & DevIPC)
      std::atomic<bool> hud_voice_playing = false;
      std::atomic<bool> hud_waiting = false;
      std::atomic<float> hud_progress = 0.f;
      std::atomic<uint64_t> last_toggle_ms = 0;
      std::atomic<uint64_t> last_player_input_ms = 0;
      DWORD last_win32_input_tick = 0;
      bool has_win32_input_tick = false;
      std::chrono::steady_clock::time_point start_tp = std::chrono::steady_clock::now();

      // Badge (Present thread only)
      float hud_opacity = 0.f;
      float hud_shown_progress = 0.f;
      float hud_draw_time = 0.f;

      // Walk/run foot-slide sync state (game thread inside UpdateMove hooks)
      uintptr_t anim_prev_chara = 0;
      float anim_prev_pos[3] = {};
      bool anim_has_prev_pos = false;
      float anim_prev_req_speed = 0.f;
      int32_t anim_prev_mot = -1;
      float anim_smooth_rate = 1.f;

      // Battle speed (Present thread only)
      bool battle_speed_rt_held = false;
      bool we_modified_battle_speed = false;
      uintptr_t battle_speed_ctrl = 0;
      int32_t battle_speed_written = kVanillaSpeedPct;
      std::atomic<uint64_t> last_battle_toggle_ms = 0;
      float battle_hud_opacity = 0.f;
      float battle_hud_draw_time = 0.f;
      bool prev_battle_speed_active = false;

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
      if (addr < 0x10000u || len == 0) return false;
      MEMORY_BASIC_INFORMATION mbi = {};
      if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0) return false;
      if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
      const DWORD p = mbi.Protect & 0xFFu;
      if (p != PAGE_READWRITE && p != PAGE_EXECUTE_READWRITE && p != PAGE_WRITECOPY && p != PAGE_EXECUTE_WRITECOPY)
         return false;
      const uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
      return addr <= end && len <= (end - addr);
   }

   __declspec(noinline) inline bool TryReadDirectInputLeftStick(uintptr_t exe_base, int32_t& out_lx, int32_t& out_ly) noexcept
   {
      out_lx = out_ly = 0;
      if (!exe_base) return false;
      __try
      {
         const int16_t kx = *reinterpret_cast<const int16_t*>(exe_base + 0x01B9F3A0u);
         const int16_t ky = *reinterpret_cast<const int16_t*>(exe_base + 0x01B9F3A2u);
         if (kx != 0 || ky != 0) return false;
         const uintptr_t pad = *reinterpret_cast<const uintptr_t*>(exe_base + 0x01B9E178u);
         if (pad < 0x10000u || *reinterpret_cast<const int8_t*>(pad + 0x15Cu) == 0) return false;
         out_lx = *reinterpret_cast<const int32_t*>(pad + 0x160u);
         out_ly = *reinterpret_cast<const int32_t*>(pad + 0x164u);
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   __declspec(noinline) inline bool TryReadBrainCharaMotion(uintptr_t brain, uintptr_t& out_chara, int32_t& out_mot_id) noexcept
   {
      out_chara = 0;
      out_mot_id = 0;
      if (brain < 0x10000u) return false;
      __try
      {
         const uintptr_t chara = *reinterpret_cast<const uintptr_t*>(brain + 0x20u);
         if (chara < 0x10000u) return false;
         out_chara = chara;
         out_mot_id = *reinterpret_cast<const int32_t*>(chara + 0x8Cu);
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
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
            int32_t lx_i = 0, ly_i = 0;
            if (TryReadDirectInputLeftStick(s.exe_base, lx_i, ly_i))
            {
               raw_lx = std::clamp(float(lx_i) / 128.f, -1.f, 1.f);
               raw_ly = std::clamp(float(-1 - ly_i) / 128.f, -1.f, 1.f);
               have_analog = true;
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
      const float target_scale = want ? ClampSetting(sprint_multiplier, kMinSprint, kMaxSprint, 1.45f) : 1.0f;
      const float damp = 1.f - std::exp(-10.f * dt);
      s.cur_sprint_scale += (target_scale - s.cur_sprint_scale) * damp;
      if (std::fabs(s.cur_sprint_scale - 1.f) < 1e-3f && !want) s.cur_sprint_scale = 1.f;

      const float vanilla_step = *max_step;
      *max_step = GetSprintStep(vanilla_step, s.cur_sprint_scale);
      const float applied_scale = vanilla_step > 0.f ? *max_step / vanilla_step : s.cur_sprint_scale;

      live_sprinting.store(want, std::memory_order_relaxed);
      live_sprint_scale.store(std::isfinite(applied_scale) ? applied_scale : 1.f, std::memory_order_relaxed);
   }

   // Exact contact-weighted sole stance velocities (cm/s at 1.0x playback) measured from Hinako's G1MS skeletons & G1A_0042 splines:
   //  - School (PC00_Scl.g1m):     Walk 0x0B (PC00_00011.g1a, 1.50s) = 101.61 cm/s | Run 0x15 (PC00_00021.g1a, 0.75s) = 443.35 cm/s
   //  - Common (PC00_Rfl.g1m):     Walk 0x0B (PC00_03011.g1a, 1.50s) = 103.64 cm/s | Run 0x15 (PC00_03021.g1a, 0.75s) = 448.46 cm/s
   // Vanilla multiplied speed_m_s by 0.58 (walk) / 0.14 (run) and floored at 1.0f (0x6C1B20), clamping all runs up to 714 cm/s at 1.0x
   // (+49% ice-skating at Common's 650 cm/s) and all walks below 172 cm/s at 1.0x while leaving fast walks ~40% too slow.
   constexpr float kWalkStanceRealWorld = 101.61f;
   constexpr float kRunStanceRealWorld  = 443.35f;
   constexpr float kWalkStanceReflector = 103.64f;
   constexpr float kRunStanceReflector  = 448.46f;
   constexpr float kReflectorWalkToRunCmS = 240.0f; // Matches Real World's 0.6 * 400 = 240 cm/s transition instead of Common's 390 cm/s
   constexpr float kReflectorRunToWalkCmS = 215.0f; // Hysteresis prevents rapid walk/run flicker right at the stick boundary

   // Shared handler for MidHooks at 0x00899A7B (UserModeRealWorld) and 0x0089A2D8 (UserModeReflector), right before SetMotionSpeed:
   //  [rsp+0x38] = req_speed_cm_s, [rsp+0x44] = vanilla anim_rate, [rsp+0xA0] = world pos[3], [rsp+0x168] = FMBrainUser*, [rsp+0x170] = dt.
   inline void ApplyFootSlideSync(safetyhook::Context& ctx, bool is_reflector)
   {
      const ActiveCallGuard guard;
      if (ctx.rsp < 0x10000u) return;

      const float req_speed = *reinterpret_cast<const float*>(ctx.rsp + 0x38u);
      auto* const rate_ptr = reinterpret_cast<float*>(ctx.rsp + 0x44u);
      const float vanilla_rate = *rate_ptr;
      const float dt = *reinterpret_cast<const float*>(ctx.rsp + 0x170u);
      const uintptr_t brain = *reinterpret_cast<const uintptr_t*>(ctx.rsp + 0x168u);
      uintptr_t chara = 0;
      int32_t mot_id = 0;
      if (!TryReadBrainCharaMotion(brain, chara, mot_id)) return;
      const auto* const pos = reinterpret_cast<const float*>(ctx.rsp + 0xA0u);

      auto& s = Get();
      float eff_speed = std::isfinite(req_speed) && req_speed > 0.f ? req_speed : 0.f;

      // Track true post-collision displacement so oblique wall-sliding slows leg speed to match real ground travel
      if (std::isfinite(pos[0]) && std::isfinite(pos[1]) && std::isfinite(pos[2]))
      {
         if (s.anim_has_prev_pos && s.anim_prev_chara == chara && dt >= 0.001f && dt <= 0.1f)
         {
            const float dx = pos[0] - s.anim_prev_pos[0];
            const float dy = pos[1] - s.anim_prev_pos[1];
            const float dz = pos[2] - s.anim_prev_pos[2];
            const float actual_3d = std::sqrt(dx * dx + dy * dy + dz * dz) / dt;
            const float teleport_cap = (std::max)(eff_speed * 2.5f + 200.f, 3500.f);
            if (std::isfinite(actual_3d) && actual_3d <= teleport_cap && s.anim_prev_req_speed > 20.f && actual_3d < eff_speed)
               eff_speed = (std::max)(actual_3d, eff_speed * 0.30f);
         }
         s.anim_prev_chara = chara;
         s.anim_prev_pos[0] = pos[0];
         s.anim_prev_pos[1] = pos[1];
         s.anim_prev_pos[2] = pos[2];
         s.anim_has_prev_pos = true;
         s.anim_prev_req_speed = std::isfinite(req_speed) ? req_speed : 0.f;
      }

      live_move_motion_id.store(mot_id, std::memory_order_relaxed);
      live_move_speed_cm_s.store(eff_speed, std::memory_order_relaxed);
      live_vanilla_anim_rate.store(vanilla_rate, std::memory_order_relaxed);

      // Only adjust walk (0x0B) and run (0x15); idle (0x00), fidgets (0x3C/0x46), and jump land (0x65) stay 100% vanilla
      if (!fix_foot_slide || (mot_id != 0x0B && mot_id != 0x15) || eff_speed <= 0.1f)
      {
         s.anim_prev_mot = mot_id;
         live_anim_rate.store(vanilla_rate, std::memory_order_relaxed);
         return;
      }

      const bool is_walk = (mot_id == 0x0B);
      const float v_stance = is_walk ? (is_reflector ? kWalkStanceReflector : kWalkStanceRealWorld)
                                     : (is_reflector ? kRunStanceReflector : kRunStanceRealWorld);
      // Keep exact 1:1 foot-slide sync at normal walk/run speeds, while capping sprint animation cadence gently
      // (+14% per doubling, e.g. 2x sprint -> ~1.03x in School / ~1.65x in Common) so movement stays full 2x
      // without cartoonishly frantic legs, while still slowing smoothly on oblique wall contact via eff_speed.
      const float sprint_scale = (std::max)(s.cur_sprint_scale, 1.0f);
      float anim_speed = eff_speed;
      if (sprint_scale > 1.01f)
      {
         const float base_speed = eff_speed / sprint_scale;
         const float cadence_boost = 1.0f + 0.14f * std::log2(sprint_scale);
         anim_speed = (std::min)(eff_speed, base_speed * cadence_boost);
      }
      const float max_rate = is_walk ? 1.65f : (is_reflector ? 1.65f : 1.35f);
      const float target_rate = std::clamp(anim_speed / v_stance, is_walk ? 0.35f : 0.45f, max_rate);

      if (s.anim_prev_mot != mot_id || !(dt >= 0.0005f && dt <= 0.1f))
         s.anim_smooth_rate = target_rate;
      else
         s.anim_smooth_rate += (target_rate - s.anim_smooth_rate) * (1.f - std::exp(-28.f * dt));
      s.anim_prev_mot = mot_id;

      *rate_ptr = s.anim_smooth_rate;
      live_anim_rate.store(s.anim_smooth_rate, std::memory_order_relaxed);
   }

   inline void OnRealWorldAnimRateHook(safetyhook::Context& ctx) { ApplyFootSlideSync(ctx, false); }
   inline void OnReflectorAnimRateHook(safetyhook::Context& ctx) { ApplyFootSlideSync(ctx, true); }

   // MidHook at 0x0089A0F7 in UserModeReflector::UpdateMove, right before "comiss xmm1, xmm0" where xmm0 = base_speed * 0.6 (390 cm/s).
   // Lowers the Common walk-to-run transition to 240 cm/s (215 cm/s when decelerating from run) so Hinako breaks into a natural jog instead
   // of speed-walking up to 390 cm/s (3.76x walk cycle speed).
   inline void OnReflectorWalkRunThreshHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!fix_foot_slide || ctx.rsp < 0x10000u) return;
      const int32_t cur_mot = *reinterpret_cast<const int32_t*>(ctx.rsp + 0x58u);
      const float cap = (cur_mot == 0x15) ? kReflectorRunToWalkCmS : kReflectorWalkToRunCmS;
      if (ctx.xmm0.f32[0] > cap) ctx.xmm0.f32[0] = cap;
   }

   inline void StopAutoplayHud(State& s)
   {
      s.hud_voice_playing.store(false, std::memory_order_relaxed);
      s.hud_waiting.store(false, std::memory_order_relaxed);
      s.hud_progress.store(0.f, std::memory_order_relaxed);
   }

   // The line on screen: [balloon+0x6F0] = vector of 0x50 byte entries, entry+0x1C = voice index (-1 = none), entry+0x28 = std::string (inline below 16 bytes)
   inline bool ReadBalloonLine(uintptr_t balloon, int32_t line, bool& has_voice, float& reading_chars)
   {
      const uintptr_t vec = *reinterpret_cast<const uintptr_t*>(balloon + 0x6F0u);
      if (line < 0 || !IsAddressReadable(vec, 0x10)) return false;
      const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(vec);
      const uintptr_t end = *reinterpret_cast<const uintptr_t*>(vec + 8u);
      const uintptr_t entry = begin + uintptr_t(line) * 0x50u;
      if (end <= begin || entry + 0x50u > end || !IsAddressReadable(entry, 0x50)) return false;
      has_voice = *reinterpret_cast<const int32_t*>(balloon + 0x724u) != -1 && *reinterpret_cast<const int32_t*>(entry + 0x1Cu) != -1;
      const size_t size = *reinterpret_cast<const size_t*>(entry + 0x38u);
      const size_t capacity = *reinterpret_cast<const size_t*>(entry + 0x40u);
      if (size > capacity || size > 4096u) return false;
      const uintptr_t text = capacity < 16u ? entry + 0x28u : *reinterpret_cast<const uintptr_t*>(entry + 0x28u);
      if (size != 0 && !IsAddressReadable(text, size)) return false;
      reading_chars = CountReadingChars(reinterpret_cast<const char*>(text), size);
      return true;
   }

   // Runs once per frame inside B3Balloon's input handling (0x00311A05), right before the game's own auto-advance check:
   //  [rsp+0x48] = caller return address, [rsp+0x50] = B3Balloon*, [rsp+0x20] = uint8 confirm_advance, [rsp+0x21] = uint8 is_auto_advance (suppresses click SFX!)
   // B3Balloon: +0x710 state, +0x714 line, +0x720 voice handle (-1 once it ended), +0x724 voice base of the message (-1 = unvoiced),
   //  +0x730 can advance, +0x731 advance on its way, +0x733 paused, +0x737 fast skip, +0x739 game's auto flag, +0x73B voice playing, +0x740 game's countdown.
   // The whole line is shown at once (there is no typewriter), and state 4/5 means that it is on screen and waits for a button.
   // Only B3BalloonManager (return RVA 0x0030A5FA) drives story cutscenes, scripted events, and hangouts (and is the only caller
   // that ever sets native auto-advance); overworld mission NPCs (FMStateTalk 0x9A2E4E/0x9A3461), field messages (FMStateMessage),
   // simple events (FMStateSimpleEvent), Common balloons, Save/Load, and Title must never autoplay.
   inline void OnBalloonAutoplayHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      auto& s = Get();
      if (ctx.rsp < 0x10000u) return;

      const uintptr_t ret_addr = *reinterpret_cast<const uintptr_t*>(ctx.rsp + 0x48u);
      const uint32_t ret_rva = (s.exe_base && ret_addr > s.exe_base && (ret_addr - s.exe_base) < 0x10000000u)
         ? static_cast<uint32_t>(ret_addr - s.exe_base) : 0u;
      live_last_balloon_caller_rva.store(ret_rva, std::memory_order_relaxed);
      constexpr uint32_t kStoryBalloonManagerRetRva = 0x0030A5FAu;
      if (ret_rva != kStoryBalloonManagerRetRva)
      {
         StopAutoplayHud(s);
         return;
      }

      s.last_balloon_ms.store(GetTickCount64(), std::memory_order_relaxed);

      const auto now = std::chrono::steady_clock::now();
      const float since_last = std::chrono::duration<float>(now - s.last_balloon_tick).count();
      const float dt = std::clamp(since_last, 0.f, 0.1f);
      s.last_balloon_tick = now;

      const uintptr_t balloon = *reinterpret_cast<const uintptr_t*>(ctx.rsp + 0x50u);
      if (balloon < 0x10000u || !IsAddressWritable(balloon + 0x6D8u, 0x70u))
      {
         StopAutoplayHud(s);
         return;
      }
      const auto byte_at = [balloon](uintptr_t offset) -> uint8_t& { return *reinterpret_cast<uint8_t*>(balloon + offset); };
      const auto int_at = [balloon](uintptr_t offset) { return *reinterpret_cast<const int32_t*>(balloon + offset); };
      auto* const confirm_flag = reinterpret_cast<uint8_t*>(ctx.rsp + 0x20u);
      auto* const auto_flag = reinterpret_cast<uint8_t*>(ctx.rsp + 0x21u);

      // Follow the game's own auto-advance (only if it is turned on in the game's settings)
      if (s.auto_setting != nullptr && *s.auto_setting == 1)
      {
         bool ours = cutscene_autoplay;
         bool native = byte_at(0x739u) != 0;
         if (s.native_sync.Step(ours, native, since_last > 0.4f || int_at(0x710u) == 1, dt))
         {
            cutscene_autoplay = ours;
            if (!live_in_battle.load(std::memory_order_relaxed))
            {
               const uint64_t t_ms = GetTickCount64();
               s.last_toggle_ms.store(t_ms, std::memory_order_relaxed);
               s.last_player_input_ms.store(t_ms, std::memory_order_relaxed);
            }
         }
         byte_at(0x739u) = native ? 1 : 0;
      }
      else s.native_sync = {};
      // The game's pacing (0.1 s per byte of text, nothing after a voice) must not cut in while ours is active
      if (cutscene_autoplay && byte_at(0x739u) != 0) *reinterpret_cast<float*>(balloon + 0x740u) = 1.f;

      AutoplayPacer::Input in;
      in.balloon = balloon;
      in.line = int_at(0x714u);
      in.state = int_at(0x710u);
      if (s.pacer.IsNewLine(balloon, in.line, in.state) || in.state != s.pacer.state)
      {
         if (s.pacer.IsNewLine(balloon, in.line, in.state)) s.line_voice = -1;
         s.line_has_voice = false;
         s.line_chars = 40.f; // Average line, in case it can't be read
         if (!ReadBalloonLine(balloon, in.line, s.line_has_voice, s.line_chars)) s.line_has_voice = int_at(0x720u) >= 0;
      }
      if (int_at(0x720u) >= 0) s.line_voice = int_at(0x720u);

      in.can_advance = byte_at(0x730u) != 0;
      in.held = byte_at(0x733u) != 0 || suppress_hotkeys;
      in.advancing = *confirm_flag != 0 || byte_at(0x731u) != 0 || byte_at(0x737u) != 0;
      in.has_voice = s.line_has_voice;
      if (s.line_has_voice && in.state >= 3) // Before that, the handle can still be the one of the previous line
      {
         // The game forgets the handle as soon as it sees the voice stopped, so ask about the one this line started with
         if (s.fn_is_voice_playing) in.voice_playing = s.line_voice >= 0 && s.fn_is_voice_playing(s.line_voice) != 0;
         else in.voice_playing = int_at(0x720u) >= 0 && byte_at(0x73Bu) != 0;
      }
      else if (!s.line_has_voice) in.other_voice = s.fn_is_voice_slot_playing != nullptr && s.fn_is_voice_slot_playing(0) != 0;
      in.reading_chars = s.line_chars;
      in.dt = dt;
      in.pace = autoplay_delay_sec;
      in.enabled = cutscene_autoplay;

      bool advance = s.pacer.Step(in);
#if DEVELOPMENT
      if (dev_instant_dialogue.load(std::memory_order_acquire) && !advance && in.can_advance && !in.held && !in.advancing && (in.state == 4 || in.state == 5) && s.pacer.latch_sec <= 0.f)
      {
         s.pacer.latch_sec = AutoplayPacer::kAdvanceLatch;
         advance = true;
      }
#endif
      if (advance)
      {
         *confirm_flag = 1;
         *auto_flag = 1; // Suppresses manual confirm click SFX (0x103)
         autoplay_advances.fetch_add(1, std::memory_order_relaxed);
      }
      s.hud_voice_playing.store(s.pacer.phase == AutoplayPacer::Phase::Voice, std::memory_order_relaxed);
      s.hud_waiting.store(s.pacer.phase == AutoplayPacer::Phase::Countdown, std::memory_order_relaxed);
      s.hud_progress.store(s.pacer.progress, std::memory_order_relaxed);
   }

   // Fires every frame inside BalloonSelect::Update (0x0026B5AE) strictly AFTER all 6 active/visible/running/unpaused/non-null
   // guards pass (BalloonSelectMode stays mounted on the mode stack even when closed during hangouts like Tropical Resort).
   inline void OnBalloonSelectHook(safetyhook::Context&)
   {
      const ActiveCallGuard guard;
      Get().last_choice_ms.store(GetTickCount64(), std::memory_order_relaxed);
   }

   inline AutoplayHudState GetAutoplayHudState(bool hide_hud = false)
   {
      auto& s = Get();
      AutoplayHudState out;
      const uint64_t now_ms = GetTickCount64();
      const uint64_t balloon_ms = s.last_balloon_ms.load(std::memory_order_relaxed);
      const bool balloon_active = (balloon_ms != 0u && now_ms - balloon_ms < 500u);
      const uint64_t choice_ms = s.last_choice_ms.load(std::memory_order_relaxed);
      const bool in_choice = live_in_choice.load(std::memory_order_relaxed) || (choice_ms != 0u && now_ms >= choice_ms && (now_ms - choice_ms) < 250u);
      const bool in_battle = live_in_battle.load(std::memory_order_relaxed);
      const bool in_costume = CameraTools::in_costume_preview.load(std::memory_order_relaxed);
      // Only show the badge during actual cutscenes/story/hangout events (3D camera cutscene OR active B3BalloonManager line)
      // — never in battles, choice menus, Dressing Room / Model Viewer, or casual overworld/mission NPC talk balloons.
      const bool in_cutscene = (CameraTools::in_cutscene_last.load(std::memory_order_relaxed) || balloon_active) && !in_battle && !in_choice && !in_costume;

      out.enabled = cutscene_autoplay;
      out.in_dialogue = in_cutscene;
      out.line_active = in_cutscene && balloon_active;
      out.voice_playing = out.line_active && s.hud_voice_playing.load(std::memory_order_relaxed);
      out.waiting_to_advance = out.line_active && cutscene_autoplay && s.hud_waiting.load(std::memory_order_relaxed);
      out.advance_progress = out.waiting_to_advance ? s.hud_progress.load(std::memory_order_relaxed) : 0.f;

      constexpr uint64_t toggle_ms = 1100u;
      const uint64_t tog_ms = s.last_toggle_ms.load(std::memory_order_relaxed);
      if (tog_ms != 0u && now_ms >= tog_ms && (now_ms - tog_ms) < toggle_ms)
         out.toggle_flash = 1.f - float(now_ms - tog_ms) / float(toggle_ms);

      constexpr uint64_t auto_hide_ms = 3500u;
      const uint64_t input_ms = (std::max)(s.last_player_input_ms.load(std::memory_order_relaxed),
                                           CameraTools::last_pad_input_ms.load(std::memory_order_relaxed));
      out.input_active = (input_ms != 0u && now_ms >= input_ms && (now_ms - input_ms) < auto_hide_ms) || out.toggle_flash > 0.01f;

      out.anim_time_sec = std::chrono::duration<float>(std::chrono::steady_clock::now() - s.start_tp).count();
      const bool suppressed = hide_hud || suppress_hotkeys || CameraTools::free_cam || !autoplay_indicator || in_battle || in_choice || in_costume;
      // Show while enabled in a cutscene (auto-hides smoothly when idle), or briefly on RB/F7 toggle so player gets immediate feedback
      out.visible = !suppressed && ((out.enabled && in_cutscene) || out.toggle_flash > 0.01f);
      return out;
   }

   // Mitered quad stroke helpers (AddConvexPolyFilled only — never leaves flat-cap notches at corners)
   inline void DrawMiteredSegment2(ImDrawList* dl, ImVec2 a, ImVec2 b, ImVec2 c, float thickness, ImU32 col)
   {
      const float h = thickness * 0.5f;
      if (h <= 0.01f) return;
      const float dx0 = b.x - a.x, dy0 = b.y - a.y;
      const float dx1 = c.x - b.x, dy1 = c.y - b.y;
      const float len0 = std::sqrt(dx0 * dx0 + dy0 * dy0);
      const float len1 = std::sqrt(dx1 * dx1 + dy1 * dy1);
      if (len0 < 1e-4f || len1 < 1e-4f) return;
      // Left-hand normals in screen space (+X right, +Y down): (+uy, -ux)
      const float n0x = dy0 / len0, n0y = -dx0 / len0;
      const float n1x = dy1 / len1, n1y = -dx1 / len1;
      float mx = n0x + n1x, my = n0y + n1y;
      const float mlen = std::sqrt(mx * mx + my * my);
      float ox, oy;
      if (mlen < 1e-4f)
      {
         ox = n0x * h;
         oy = n0y * h;
      }
      else
      {
         mx /= mlen;
         my /= mlen;
         const float denom = (std::max)(mx * n0x + my * n0y, 0.35f);
         const float miter = h / denom;
         ox = mx * miter;
         oy = my * miter;
      }
      const ImVec2 b_l(b.x + ox, b.y + oy);
      const ImVec2 b_r(b.x - ox, b.y - oy);
      const ImVec2 q0[4] = { ImVec2(a.x + n0x * h, a.y + n0y * h), b_l, b_r, ImVec2(a.x - n0x * h, a.y - n0y * h) };
      const ImVec2 q1[4] = { b_l, ImVec2(c.x + n1x * h, c.y + n1y * h), ImVec2(c.x - n1x * h, c.y - n1y * h), b_r };
      dl->AddConvexPolyFilled(q0, 4, col);
      dl->AddConvexPolyFilled(q1, 4, col);
   }

   inline void DrawMiteredDiamondOutline(ImDrawList* dl, float cx, float cy, float half, float thickness, ImU32 col)
   {
      if (thickness <= 0.01f) return;
      constexpr float kInvSqrt2 = 0.7071067811865475f;
      const float pad = thickness * kInvSqrt2;
      const float ro = half + pad;
      const float ri = (std::max)(0.f, half - pad);
      const ImVec2 o[4] = { ImVec2(cx, cy - ro), ImVec2(cx + ro, cy), ImVec2(cx, cy + ro), ImVec2(cx - ro, cy) };
      const ImVec2 in[4] = { ImVec2(cx, cy - ri), ImVec2(cx + ri, cy), ImVec2(cx, cy + ri), ImVec2(cx - ri, cy) };
      for (int i = 0; i < 4; i++)
      {
         const int j = (i + 1) & 3;
         const ImVec2 q[4] = { o[i], o[j], in[j], in[i] };
         dl->AddConvexPolyFilled(q, 4, col);
      }
   }

   inline void DrawMiteredDiamondProgress(ImDrawList* dl, float cx, float cy, float half, float thickness, float progress, ImU32 col)
   {
      if (thickness <= 0.01f || progress <= 0.f) return;
      constexpr float kInvSqrt2 = 0.7071067811865475f;
      const float h = thickness * 0.5f;
      const float pad = thickness * kInvSqrt2;
      const float ro = half + pad;
      const float ri = (std::max)(0.f, half - pad);
      const ImVec2 p[4] = { ImVec2(cx, cy - half), ImVec2(cx + half, cy), ImVec2(cx, cy + half), ImVec2(cx - half, cy) };
      const ImVec2 o[4] = { ImVec2(cx, cy - ro), ImVec2(cx + ro, cy), ImVec2(cx, cy + ro), ImVec2(cx - ro, cy) };
      const ImVec2 in[4] = { ImVec2(cx, cy - ri), ImVec2(cx + ri, cy), ImVec2(cx, cy + ri), ImVec2(cx - ri, cy) };
      const float sides = std::clamp(progress, 0.f, 1.f) * 4.f;
      for (int i = 0; i < 4 && float(i) < sides; i++)
      {
         const int j = (i + 1) & 3;
         const float t = (std::min)(sides - float(i), 1.f);
         if (t >= 0.999f)
         {
            const ImVec2 q[4] = { o[i], o[j], in[j], in[i] };
            dl->AddConvexPolyFilled(q, 4, col);
            continue;
         }
         const float dx = p[j].x - p[i].x, dy = p[j].y - p[i].y;
         const float len = std::sqrt(dx * dx + dy * dy);
         if (len < 1e-4f) continue;
         const float ux = dx / len, uy = dy / len;
         const float nx = uy, ny = -ux; // Outward unit normal for clockwise diamond
         const ImVec2 end_c(p[i].x + dx * t, p[i].y + dy * t);
         const ImVec2 end_o(end_c.x + nx * h, end_c.y + ny * h);
         ImVec2 end_i(end_c.x - nx * h, end_c.y - ny * h);
         // Keep inner edge ahead of the miter start so tiny progress stays strictly convex
         if ((end_i.x - in[i].x) * ux + (end_i.y - in[i].y) * uy < 0.f) end_i = in[i];
         const ImVec2 q[4] = { o[i], end_o, end_i, in[i] };
         dl->AddConvexPolyFilled(q, 4, col);
      }
   }

   // The badge's own letters, as thin round strokes: the overlay font is whatever the user picked for ReShade, and never looks like the game's.
   // Returns the width. "y" is the top of the capitals, "size" their height. Nothing is drawn without a draw list.
   inline float DrawStrokeText(ImDrawList* dl, const char* text, float x, float y, float size, float tracking, float thickness, ImU32 color)
   {
      const float start = x;
      const auto line = [&](float x0, float y0, float x1, float y1)
      {
         if (!dl) return;
         const float ax = x + x0 * size, ay = y + y0 * size;
         const float bx = x + x1 * size, by = y + y1 * size;
         const float dx = bx - ax, dy = by - ay;
         const float len = std::sqrt(dx * dx + dy * dy);
         if (len < 1e-4f) return;
         // Slight endpoint extension closes sharp letter corners cleanly without AddPolyline
         const float ext = thickness * 0.35f / len;
         dl->AddLine(ImVec2(ax - dx * ext, ay - dy * ext), ImVec2(bx + dx * ext, by + dy * ext), color, thickness);
      };
      const auto arc = [&](float cx, float cy, float rx, float ry, float from, float to) // In quarter turns, clockwise from the right
      {
         constexpr int steps = 5;
         const float overlap = 0.35f * thickness / size; // Closes the gaps between the pieces
         const int count = int(std::lround((to - from) * steps));
         float px = 0.f, py = 0.f;
         for (int i = 0; i <= count; i++)
         {
            const float angle = (from + float(i) / steps) * 1.5707963f;
            const float qx = cx + std::cos(angle) * rx, qy = cy + std::sin(angle) * ry;
            if (i > 0)
            {
               const float dx = qx - px, dy = qy - py;
               const float extend = overlap / (std::max)(std::sqrt(dx * dx + dy * dy), 1e-4f);
               line(px - dx * extend, py - dy * extend, qx + dx * extend, qy + dy * extend);
            }
            px = qx;
            py = qy;
         }
      };
      for (const char* c = text; *c; c++)
      {
         float width = 0.f;
         switch (*c)
         {
         case 'A': line(0.f, 1.f, 0.42f, 0.f); line(0.42f, 0.f, 0.84f, 1.f); line(0.15f, 0.65f, 0.69f, 0.65f); width = 0.84f; break;
         case 'U': line(0.f, 0.f, 0.f, 0.64f); arc(0.37f, 0.64f, 0.37f, 0.36f, 0.f, 2.f); line(0.74f, 0.64f, 0.74f, 0.f); width = 0.74f; break;
         case 'T': line(0.f, 0.f, 0.74f, 0.f); line(0.37f, 0.f, 0.37f, 1.f); width = 0.74f; break;
         case 'O': arc(0.47f, 0.5f, 0.47f, 0.5f, 0.f, 4.f); width = 0.94f; break;
         case 'F': line(0.f, 0.f, 0.f, 1.f); line(0.f, 0.f, 0.58f, 0.f); line(0.f, 0.48f, 0.5f, 0.48f); width = 0.58f; break;
         case 'R': line(0.f, 0.f, 0.f, 1.f); line(0.f, 0.f, 0.38f, 0.f); arc(0.38f, 0.27f, 0.25f, 0.27f, -1.f, 1.f); line(0.38f, 0.54f, 0.f, 0.54f); line(0.36f, 0.54f, 0.66f, 1.f); width = 0.66f; break;
         case 'B': line(0.f, 0.f, 0.f, 1.f); line(0.f, 0.f, 0.36f, 0.f); arc(0.36f, 0.24f, 0.23f, 0.24f, -1.f, 1.f); line(0.f, 0.48f, 0.38f, 0.48f); arc(0.38f, 0.74f, 0.26f, 0.26f, -1.f, 1.f); line(0.38f, 1.f, 0.f, 1.f); width = 0.64f; break;
         case 'X': line(0.f, 0.f, 0.66f, 1.f); line(0.66f, 0.f, 0.f, 1.f); width = 0.66f; break;
         case 'x': line(0.f, 0.28f, 0.54f, 1.f); line(0.54f, 0.28f, 0.f, 1.f); width = 0.54f; break;
         case '0': arc(0.34f, 0.5f, 0.34f, 0.5f, 0.f, 4.f); width = 0.68f; break;
         case '1': line(0.f, 0.2f, 0.26f, 0.f); line(0.26f, 0.f, 0.26f, 1.f); width = 0.3f; break;
         case '2': arc(0.32f, 0.26f, 0.30f, 0.26f, -1.85f, 0.30f); line(0.58f, 0.38f, 0.02f, 1.f); line(0.02f, 1.f, 0.64f, 1.f); width = 0.64f; break;
         case '3': arc(0.30f, 0.25f, 0.30f, 0.25f, -1.75f, 1.f); arc(0.32f, 0.74f, 0.32f, 0.26f, -1.f, 1.75f); width = 0.64f; break;
         case '4': line(0.48f, 1.f, 0.48f, 0.f); line(0.48f, 0.f, 0.f, 0.68f); line(0.f, 0.68f, 0.66f, 0.68f); width = 0.66f; break;
         case '5': line(0.58f, 0.f, 0.08f, 0.f); line(0.08f, 0.f, 0.06f, 0.44f); line(0.06f, 0.44f, 0.32f, 0.44f); arc(0.32f, 0.72f, 0.30f, 0.28f, -1.f, 1.8f); width = 0.62f; break;
         case '6': arc(0.33f, 0.30f, 0.32f, 0.30f, 2.f, 3.75f); line(0.01f, 0.30f, 0.01f, 0.70f); arc(0.32f, 0.70f, 0.31f, 0.30f, 0.f, 4.f); width = 0.64f; break;
         case '7': line(0.f, 0.f, 0.64f, 0.f); line(0.64f, 0.f, 0.22f, 1.f); width = 0.64f; break;
         case '8': arc(0.32f, 0.24f, 0.27f, 0.24f, 0.f, 4.f); arc(0.32f, 0.74f, 0.32f, 0.26f, 0.f, 4.f); width = 0.64f; break;
         case '9': arc(0.32f, 0.30f, 0.31f, 0.30f, 0.f, 4.f); line(0.63f, 0.30f, 0.63f, 0.70f); arc(0.31f, 0.70f, 0.32f, 0.30f, 0.f, 1.75f); width = 0.64f; break;
         case '.': if (dl) dl->AddCircleFilled(ImVec2(x + 0.10f * size, y + 0.92f * size), (std::max)(thickness * 0.65f, 1.f), color, 8); width = 0.20f; break;
         default: width = 0.45f; break;
         }
         x += width * size + tracking;
      }
      return x - start - tracking;
   }

   // As "NativeSettingsUI::GetBrightness()": the overlay is drawn at ReShade's HDR overlay brightness, the game's own interface at our paper white
   inline float GetAutoplayHudBrightness(reshade::api::effect_runtime* runtime)
   {
      if (cb_luma_global_settings.DisplayMode == DisplayModeType::SDR) return 1.f;
      static float overlay_white = 203.f;
      static uint32_t calls = 0;
      if (calls++ % 240u == 0u && (!reshade::get_config_value(runtime, "OVERLAY", "HdrOverlayBrightness", overlay_white) || !(overlay_white > 0.f))) overlay_white = 203.f;
      float paper_white = cb_luma_global_settings.UIPaperWhite;
      if (!(paper_white > 0.f)) paper_white = 116.f;
      return std::clamp(std::pow(paper_white / overlay_white, 1.f / 2.2f), 0.35f, 1.f);
   }

   // The autoplay badge: a diamond with a play mark, on a dark plate with a pointed end, in the top right corner. Subtitles, choices and button prompts are all
   // in the lower half of the screen, and in letterboxed cutscenes the badge is inside of the upper bar. The rim of the diamond fills up until the next line,
   // and sends out soft rings while a voice is speaking.
   // External GUI themes can override this cleanly by assigning QoLTools::custom_autoplay_hud_renderer.
   inline void DrawAutoplayIndicator(bool hide_hud = false, reshade::api::effect_runtime* runtime = nullptr)
   {
      auto& s = Get();
      const AutoplayHudState hud = GetAutoplayHudState(hide_hud);
      const ImVec2 disp = ImGui::GetIO().DisplaySize;
      if (!hud.visible || disp.x < 320.f || disp.y < 240.f)
      {
         s.hud_opacity = 0.f;
         s.hud_shown_progress = 0.f;
         return;
      }
      if (custom_autoplay_hud_renderer)
      {
         custom_autoplay_hud_renderer(hud, disp.x, disp.y);
         return;
      }
      ImDrawList* const dl = ImGui::GetForegroundDrawList(static_cast<ImGuiViewport*>(nullptr));
      if (!dl) return;

      // Quiet while nobody speaks, auto-hiding smoothly when there is no player input, and fading out at the end of the toggle message
      const float dt = std::clamp(hud.anim_time_sec - s.hud_draw_time, 0.f, 0.1f);
      s.hud_draw_time = hud.anim_time_sec;
      const float toast = std::clamp(hud.toggle_flash * 2.5f, 0.f, 1.f);
      const float active_target = hud.enabled && hud.in_dialogue ? (hud.input_active ? (hud.line_active ? 1.f : 0.55f) : 0.f) : 0.f;
      const float target = (std::max)(active_target, toast);
      const float rate = target > s.hud_opacity ? 14.f : 6.f;
      s.hud_opacity += (target - s.hud_opacity) * (1.f - std::exp(-rate * dt));
      s.hud_shown_progress = hud.advance_progress < s.hud_shown_progress ? hud.advance_progress : s.hud_shown_progress + (hud.advance_progress - s.hud_shown_progress) * (1.f - std::exp(-30.f * dt));
      const float opacity = (std::min)(s.hud_opacity, hud.enabled && hud.in_dialogue ? 1.f : toast);
      if (opacity <= 0.01f) return;

      const ImDrawListFlags old_flags = dl->Flags;
      dl->Flags |= ImDrawListFlags_AntiAliasedFill | ImDrawListFlags_AntiAliasedLines;

      const float sc = disp.y / 1080.f;
      const float brightness = GetAutoplayHudBrightness(runtime);
      const auto color = [&](uint32_t rgb, float a) -> ImU32
      {
         const auto channel = [&](uint32_t shift) { return ImU32(std::lround(float((rgb >> shift) & 0xFFu) * brightness)); };
         return IM_COL32(channel(16), channel(8), channel(0), ImU32(std::lround(std::clamp(a * opacity, 0.f, 1.f) * 255.f)));
      };
      constexpr uint32_t accent = 0x4AA8E8, ice = 0xD6EEFF, cyan = 0x7FDCFF, slate = 0x14233A, grey = 0xA9B4C4;
      const float cx = disp.x - 188.f * sc, cy = 63.f * sc, right = disp.x - 36.f * sc;
      const auto diamond = [&](float half, ImVec2 (&p)[4])
      {
         p[0] = ImVec2(cx, cy - half * sc);
         p[1] = ImVec2(cx + half * sc, cy);
         p[2] = ImVec2(cx, cy + half * sc);
         p[3] = ImVec2(cx - half * sc, cy);
      };
      const auto outline = [&](float half, ImU32 col, float thickness)
      {
         DrawMiteredDiamondOutline(dl, cx, cy, half * sc, thickness * sc, col);
      };

      // Plate, with a light upper and an accented lower edge. It starts at the edge of the diamond, so nothing shows through while both fade out
      constexpr float half = 24.f;
      for (const float side : { -1.f, 1.f })
      {
         const float h = 16.f * sc;
         const float left = cx + half * sc;
         const ImVec2 plate[] = { ImVec2(left, cy), ImVec2(left - h, cy + side * h), ImVec2(right - h, cy + side * h), ImVec2(right, cy) };
         const ImVec2 clockwise[] = { plate[0], plate[side < 0.f ? 1 : 3], plate[2], plate[side < 0.f ? 3 : 1] };
         dl->AddConvexPolyFilled(clockwise, 4, color(slate, 0.76f));
         if (side < 0.f) dl->AddConvexPolyFilled(clockwise, 4, color(ice, 0.06f));
         const ImU32 edge = side < 0.f ? color(ice, 0.28f) : color(hud.enabled ? accent : grey, 0.8f);
         // Mitered horizontal + 45-deg bevel border, meeting cleanly at a sharp horizontal miter at the right tip (right, cy)
         const float eh = 0.6f * sc;
         constexpr float kTan225 = 0.41421356237309505f;
         constexpr float kSqrt2 = 1.4142135623730951f;
         const float y_edge = cy + side * h;
         const float x_bend = right - h;
         const ImVec2 bend_o(x_bend + eh * kTan225, y_edge + side * eh);
         const ImVec2 bend_i(x_bend - eh * kTan225, y_edge - side * eh);
         const ImVec2 start_o(left - h, y_edge + side * eh);
         const ImVec2 start_i(left - h, y_edge - side * eh);
         const ImVec2 tip_o(right + eh * kSqrt2, cy);
         const ImVec2 tip_i(right - eh * kSqrt2, cy);
         if (side < 0.f)
         {
            const ImVec2 q0[4] = { start_o, bend_o, bend_i, start_i };
            const ImVec2 q1[4] = { bend_o, tip_o, tip_i, bend_i };
            dl->AddConvexPolyFilled(q0, 4, edge);
            dl->AddConvexPolyFilled(q1, 4, edge);
         }
         else
         {
            const ImVec2 q0[4] = { start_i, bend_i, bend_o, start_o };
            const ImVec2 q1[4] = { bend_i, tip_i, tip_o, bend_o };
            dl->AddConvexPolyFilled(q0, 4, edge);
            dl->AddConvexPolyFilled(q1, 4, edge);
         }
      }

      // Diamond
      const float pulse = 0.5f + 0.5f * std::sin(hud.anim_time_sec * 3.f);
      const bool listening = hud.enabled && hud.voice_playing;
      if (listening)
      {
         for (int i = 0; i < 2; i++)
         {
            const float t = std::fmod(hud.anim_time_sec * 0.55f + 0.5f * float(i), 1.f);
            outline(half + 9.f * t, color(cyan, 0.5f * (1.f - t) * (std::min)(t * 6.f, 1.f)), 1.4f);
         }
      }
      else if (hud.enabled && hud.toggle_flash > 0.f)
      {
         const float t = 1.f - hud.toggle_flash;
         outline(half + 10.f * t, color(ice, 0.6f * hud.toggle_flash), 1.6f);
      }
      {
         ImVec2 p[4];
         diamond(half, p);
         dl->AddConvexPolyFilled(p, 4, color(slate, 0.92f));
         const ImVec2 upper[] = { p[3], p[0], p[1] };
         dl->AddConvexPolyFilled(upper, 3, color(ice, 0.08f));
         if (listening) dl->AddConvexPolyFilled(p, 4, color(cyan, 0.05f + 0.09f * pulse));
         outline(half, color(hud.enabled ? accent : grey, listening ? 0.55f + 0.4f * pulse : 0.5f), 1.6f);
      }
      if (hud.enabled && s.hud_shown_progress > 0.f) // Clockwise from the top
      {
         DrawMiteredDiamondProgress(dl, cx, cy, half * sc, 3.f * sc, s.hud_shown_progress, color(cyan, 1.f));
      }
      {
         const float shift = hud.enabled && !listening ? (pulse - 0.5f) * 2.f : 0.f;
         const auto arrow = [&](float x, ImU32 col)
         {
            const ImVec2 p[] = { ImVec2(cx + (x + shift) * sc, cy - 6.5f * sc), ImVec2(cx + (x + 8.5f + shift) * sc, cy), ImVec2(cx + (x + shift) * sc, cy + 6.5f * sc) };
            dl->AddConvexPolyFilled(p, 3, col);
         };
         arrow(-8.f, color(hud.enabled ? accent : grey, hud.enabled ? 0.65f + 0.35f * pulse : 0.6f));
         arrow(0.5f, color(hud.enabled ? ice : grey, hud.enabled ? 0.95f : 0.6f));
      }

      // Label and button
      const float text_x = cx + 33.f * sc;
      const float width = DrawStrokeText(dl, hud.enabled ? "AUTO" : "AUTO OFF", text_x, cy - 6.5f * sc, 13.f * sc, 4.2f * sc, 1.7f * sc, color(hud.enabled ? 0xFFFFFF : 0xD3DAE4, 0.95f));
      if (hud.enabled)
      {
         const char* const button = autoplay_button_family == 2 ? "R1" : autoplay_button_family == 3 ? "R" : "RB";
         const float button_width = DrawStrokeText(nullptr, button, 0.f, 0.f, 7.5f * sc, 1.8f * sc, 0.f, 0);
         const float x0 = text_x + width + 9.f * sc, x1 = x0 + button_width + 9.f * sc;
         dl->AddRect(ImVec2(x0, cy - 7.5f * sc), ImVec2(x1, cy + 7.5f * sc), color(ice, 0.45f), 3.5f * sc, 0, 1.f * sc);
         DrawStrokeText(dl, button, x0 + 4.5f * sc, cy - 3.75f * sc, 7.5f * sc, 1.8f * sc, 1.1f * sc, color(ice, 0.7f));
      }
      dl->Flags = old_flags;
   }

   inline void DrawAutoplayOverlay(bool hide_hud = false, reshade::api::effect_runtime* runtime = nullptr)
   {
      DrawAutoplayIndicator(hide_hud, runtime);
   }

   // Compact flat matte battle-GUI-matched speed badge placed cleanly to the right of the battle timeline bar
   // (1080p logical cy = 76.5, left tip x = 1802.0 -> 20.5 px clear gap past the timeline's outer chevron at 1781.5, 20.0 px right margin).
   // Stays lit while battle speed > 1x (via RB/F6 toggle or RT hold), briefly flashes muted "1X" on toggle-off, and hides cleanly outside active battle.
   inline void DrawBattleSpeedIndicator(bool hide_hud = false, reshade::api::effect_runtime* runtime = nullptr)
   {
      auto& s = Get();
      const ImVec2 disp = ImGui::GetIO().DisplaySize;
      const bool in_active_battle = live_in_battle.load(std::memory_order_relaxed) &&
                                    live_battle_on_top.load(std::memory_order_relaxed) &&
                                    !live_in_battle_result.load(std::memory_order_relaxed);
      const bool suppressed = hide_hud || suppress_hotkeys || CameraTools::free_cam || !battle_speed_indicator || !in_active_battle || disp.x < 320.f || disp.y < 240.f;
      if (suppressed)
      {
         s.battle_hud_opacity = 0.f;
         s.prev_battle_speed_active = false;
         live_battle_speed_hud_visible.store(false, std::memory_order_relaxed);
         return;
      }

      const int32_t pct = live_battle_speed_pct.load(std::memory_order_relaxed);
      const bool active = pct > kVanillaSpeedPct;
      const uint64_t now_ms = GetTickCount64();
      if (active != s.prev_battle_speed_active)
      {
         s.last_battle_toggle_ms.store(now_ms, std::memory_order_relaxed);
         s.prev_battle_speed_active = active;
      }

      constexpr uint64_t kToggleToastMs = 950u;
      const uint64_t tog_ms = s.last_battle_toggle_ms.load(std::memory_order_relaxed);
      float toggle_flash = 0.f;
      if (tog_ms != 0u && now_ms >= tog_ms && (now_ms - tog_ms) < kToggleToastMs)
         toggle_flash = 1.f - float(now_ms - tog_ms) / float(kToggleToastMs);

      const float anim_sec = std::chrono::duration<float>(std::chrono::steady_clock::now() - s.start_tp).count();
      const float dt = std::clamp(anim_sec - s.battle_hud_draw_time, 0.f, 0.1f);
      s.battle_hud_draw_time = anim_sec;

      const float toast = std::clamp(toggle_flash * 2.5f, 0.f, 1.f);
      const float target = active ? 1.f : toast * 0.85f;
      const float rate = target > s.battle_hud_opacity ? 16.f : 7.f;
      s.battle_hud_opacity += (target - s.battle_hud_opacity) * (1.f - std::exp(-rate * dt));
      const float opacity = active ? s.battle_hud_opacity : (std::min)(s.battle_hud_opacity, toast);
      if (opacity <= 0.01f)
      {
         live_battle_speed_hud_visible.store(false, std::memory_order_relaxed);
         return;
      }

      ImDrawList* const dl = ImGui::GetForegroundDrawList(static_cast<ImGuiViewport*>(nullptr));
      if (!dl)
      {
         live_battle_speed_hud_visible.store(false, std::memory_order_relaxed);
         return;
      }
      live_battle_speed_hud_visible.store(true, std::memory_order_relaxed);

      const ImDrawListFlags old_flags = dl->Flags;
      dl->Flags |= ImDrawListFlags_AntiAliasedFill | ImDrawListFlags_AntiAliasedLines;

      const float sc = disp.y / 1080.f;
      const float layout_w = disp.y * (16.f / 9.f);
      const float layout_x0 = (disp.x - layout_w) * 0.5f;
      const float brightness = GetAutoplayHudBrightness(runtime);
      const auto color = [&](uint32_t rgb, float a) -> ImU32
      {
         const auto channel = [&](uint32_t shift) { return ImU32(std::lround(float((rgb >> shift) & 0xFFu) * brightness)); };
         return IM_COL32(channel(16), channel(8), channel(0), ImU32(std::lround(std::clamp(a * opacity, 0.f, 1.f) * 255.f)));
      };

      // Flat matte Battle GUI palette sampled directly from the live TIMELINE banner (#15659E) and dark timeline segments (#524C58) — zero glass sheen, zero neon cyan
      constexpr uint32_t kPlateBlue = 0x15659Eu;   // Exact live TIMELINE banner Gust ocean-blue
      constexpr uint32_t kDiamBlue  = 0x1B72B0u;   // Slightly lifted matching Gust cobalt diamond
      constexpr uint32_t kPlateOff  = 0x524C58u;   // Neutral matte charcoal-slate matching dark timeline segments
      constexpr uint32_t kDiamOff   = 0x5E5766u;
      constexpr uint32_t kBorderOn  = 0xE6EEF8u;   // Crisp light silver-white battle GUI hairline
      constexpr uint32_t kBorderOff = 0xD4D9E2u;
      constexpr uint32_t kChevBack  = 0xC8D8ECu;
      constexpr uint32_t kChevFront = 0xF4F8FDu;
      constexpr uint32_t kTextOn    = 0xF4F8FDu;
      constexpr uint32_t kTextOff   = 0xDCE1EAu;

      // Aligned on the timeline midline (measured 4K y=142..164 -> 1080p cy=76.5) with a 20.5-px gap past the timeline chevron (x=1781.5) and 20-px right screen margin
      constexpr float half = 14.0f;
      constexpr float plate_half_h = 10.0f;
      constexpr float kTan225 = 0.41421356237309505f;
      constexpr float kSqrt2 = 1.4142135623730951f;
      const float cx = layout_x0 + (1802.0f + half) * sc;
      const float cy = 76.5f * sc;
      const float right = layout_x0 + 1900.0f * sc;
      const float hf = half * sc;
      const float h = plate_half_h * sc;
      const float eh = 0.55f * sc;          // Uniform 1.1-px hairline matching the timeline bar border
      const float dh = eh * kSqrt2;         // Half-diagonal projection matching DrawMiteredDiamondOutline(..., 2 * eh)
      const float left_outer = cx + hf + dh;

      const ImU32 plate_fill = color(active ? kPlateBlue : kPlateOff, active ? 0.90f : 0.84f);
      const ImU32 diam_fill  = color(active ? kDiamBlue  : kDiamOff,  active ? 0.94f : 0.88f);
      const ImU32 border_col = color(active ? kBorderOn  : kBorderOff, active ? 0.85f : 0.72f);

      // Single flat matte beveled plate starting flush at the diamond's outer border (star-shaped fan from reflex vertex p[0] = (left_outer, cy): zero internal seam, zero double-alpha behind diamond)
      {
         const ImVec2 plate6[6] = {
            ImVec2(left_outer, cy),
            ImVec2(left_outer - h, cy - h),
            ImVec2(right - h, cy - h),
            ImVec2(right, cy),
            ImVec2(right - h, cy + h),
            ImVec2(left_outer - h, cy + h)
         };
         dl->AddConvexPolyFilled(plate6, 6, plate_fill);
      }

      // Uniform mitered hairline border along top & bottom edges of the plate, flush against the diamond's outer edge with zero alpha-overlap dot
      for (const float side : { -1.f, 1.f })
      {
         const float y_edge = cy + side * h;
         const float x_bend = right - h;
         const ImVec2 bend_o(x_bend + eh * kTan225, y_edge + side * eh);
         const ImVec2 bend_i(x_bend - eh * kTan225, y_edge - side * eh);
         const ImVec2 start_o(left_outer - h - eh, y_edge + side * eh);
         const ImVec2 start_i(left_outer - h + eh, y_edge - side * eh);
         const ImVec2 tip_o(right + eh * kSqrt2, cy);
         const ImVec2 tip_i(right - eh * kSqrt2, cy);
         if (side < 0.f)
         {
            const ImVec2 q0[4] = { start_o, bend_o, bend_i, start_i };
            const ImVec2 q1[4] = { bend_o, tip_o, tip_i, bend_i };
            dl->AddConvexPolyFilled(q0, 4, border_col);
            dl->AddConvexPolyFilled(q1, 4, border_col);
         }
         else
         {
            const ImVec2 q0[4] = { start_i, bend_i, bend_o, start_o };
            const ImVec2 q1[4] = { bend_i, tip_i, tip_o, bend_o };
            dl->AddConvexPolyFilled(q0, 4, border_col);
            dl->AddConvexPolyFilled(q1, 4, border_col);
         }
      }

      // Flat matte diamond emblem with subtle pale silver-white pulse ring on toggle / RT hold (no glass sheen)
      const float speed_f = float(pct) / 100.f;
      const float pulse = 0.5f + 0.5f * std::sin(anim_sec * (active ? 3.5f * speed_f : 2.f));
      if (active && toggle_flash > 0.f)
      {
         const float t = 1.f - toggle_flash;
         DrawMiteredDiamondOutline(dl, cx, cy, (half + 7.f * t) * sc, 2.f * eh, color(kBorderOn, 0.50f * toggle_flash));
      }
      else if (active && s.battle_speed_rt_held)
      {
         DrawMiteredDiamondOutline(dl, cx, cy, (half + 2.5f + 1.5f * pulse) * sc, 1.0f * sc, color(kBorderOn, 0.30f + 0.20f * pulse));
      }
      {
         const ImVec2 p[4] = { ImVec2(cx, cy - hf), ImVec2(cx + hf, cy), ImVec2(cx, cy + hf), ImVec2(cx - hf, cy) };
         dl->AddConvexPolyFilled(p, 4, diam_fill);
         DrawMiteredDiamondOutline(dl, cx, cy, hf, 2.f * eh, border_col);
      }

      // Crisp flat double fast-forward chevrons >> inside diamond
      {
         const float shift = active ? (pulse - 0.5f) * 1.2f : 0.f;
         const auto arrow = [&](float x_off, ImU32 col)
         {
            const ImVec2 tri[3] = {
               ImVec2(cx + (x_off + shift) * sc, cy - 4.4f * sc),
               ImVec2(cx + (x_off + 5.4f + shift) * sc, cy),
               ImVec2(cx + (x_off + shift) * sc, cy + 4.4f * sc)
            };
            dl->AddConvexPolyFilled(tri, 3, col);
         };
         arrow(-5.0f, color(active ? kChevBack : kBorderOff, active ? 0.72f : 0.58f));
         arrow(0.5f,  color(active ? kChevFront : kTextOff,  active ? 0.96f : 0.78f));
      }

      // Multiplier label centered cleanly in the flat beveled plate ("1.5X", "2X", "2.5X", or "1X" on toggle-off)
      char label[16];
      const int tenths = int(std::lround(speed_f * 10.f));
      if (tenths % 10 == 0) snprintf(label, sizeof(label), "%dX", tenths / 10);
      else snprintf(label, sizeof(label), "%d.%dX", tenths / 10, tenths % 10);

      const float text_h = 10.2f * sc;
      const float tracking = 2.4f * sc;
      const float stroke = 1.45f * sc;
      const float tw = DrawStrokeText(nullptr, label, 0.f, 0.f, text_h, tracking, stroke, 0);
      const float plate_inner_l = cx + (half + 2.5f) * sc;
      const float plate_inner_r = right - (plate_half_h * 0.72f) * sc;
      const float tx = (std::max)(plate_inner_l, 0.5f * (plate_inner_l + plate_inner_r - tw));
      DrawStrokeText(dl, label, tx, cy - text_h * 0.5f, text_h, tracking, stroke, color(active ? kTextOn : kTextOff, active ? 0.96f : 0.82f));

      dl->Flags = old_flags;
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
      const HMODULE exe = GetModuleHandleW(nullptr);
      if (!exe || ++s.logo_install_tries > 600u)
      {
         s.logo_install_done = true;
         return;
      }
      s.exe_base = reinterpret_cast<uintptr_t>(exe);
      InstallLogoHook(s.exe_base);
   }

   // Reads element `pos` (0..size-1) of an MSVC 64-bit std::deque<uintptr_t> (_DEQUESIZ = 2, _Map at +0x08, _Mapsize at +0x10, _Myoff at +0x18, _Mysize at +0x20).
   inline bool ReadDequePtr(uintptr_t deque_addr, size_t pos, uintptr_t& out_ptr, size_t* out_size = nullptr)
   {
      if (!IsAddressReadable(deque_addr, 0x28u)) return false;
      const uintptr_t map_ptr = *reinterpret_cast<const uintptr_t*>(deque_addr + 0x08u);
      const size_t map_size = *reinterpret_cast<const size_t*>(deque_addr + 0x10u);
      const size_t my_off = *reinterpret_cast<const size_t*>(deque_addr + 0x18u);
      const size_t my_size = *reinterpret_cast<const size_t*>(deque_addr + 0x20u);
      if (out_size) *out_size = my_size;
      if (my_size == 0 || pos >= my_size || map_size == 0 || (map_size & (map_size - 1u)) != 0 || !map_ptr) return false;
      const size_t idx = my_off + pos;
      const size_t block = (idx >> 1) & (map_size - 1u);
      if (!IsAddressReadable(map_ptr + block * 8u, 8u)) return false;
      const uintptr_t blk_ptr = *reinterpret_cast<const uintptr_t*>(map_ptr + block * 8u);
      if (!IsAddressReadable(blk_ptr + (idx & 1u) * 8u, 8u)) return false;
      out_ptr = *reinterpret_cast<const uintptr_t*>(blk_ptr + (idx & 1u) * 8u);
      return true;
   }

   // Reads the active GameModeMgr* via GameMain (exe+0x0187F310 -> +0x270 -> +0x10 std::deque<GameModeMgr*> back),
   // verified at 0x00086FB0 -> 0x00086F40, with fallback via GameModeFieldMap (exe+0x0187F358 -> +0x20).
   // Walks all 3 active mode layers (mgr+0x08 + layer*0x18: std::vector<std::vector<GameMode*>>, active = back())
   // and GameModeBattle's BtlStateMgr (+0x28 -> +0x10 std::deque<BtlState*> back) to detect:
   //  - whether GameModeBattle is active (even during battle intro/dialogue/tutorials when app+0xD8 != 1.0)
   //  - whether GameModeBattle is unobstructed (no pause/settings/choice/system dialog overlay open)
   //  - whether the battle is in its victory animation, results screen, or boss death sequence (so battle speed drops to 100%)
   //  - whether any choice/selection mode is active (so the Autoplay indicator hides cleanly during choices)
   inline void ReadGameModes(uintptr_t exe_base, bool& out_battle_in_stack, bool& out_battle_on_top, bool& out_in_result, bool& out_choice_in_stack)
   {
      out_battle_in_stack = false;
      out_battle_on_top = false;
      out_in_result = false;
      out_choice_in_stack = false;
      if (!exe_base) return;

      constexpr uintptr_t kVtGameModeMgr = 0x013739C8u;
      constexpr uintptr_t kVtGameModeBattle = 0x013CFE28u;
      constexpr uintptr_t kVtBtlStateMgr = 0x013C3F08u;

      uintptr_t mgr = 0;
      if (IsAddressReadable(exe_base + 0x0187F310u, 8u))
      {
         const uintptr_t game_main = *reinterpret_cast<const uintptr_t*>(exe_base + 0x0187F310u);
         if (game_main >= 0x10000u && IsAddressReadable(game_main + 0x270u, 8u))
         {
            const uintptr_t holder = *reinterpret_cast<const uintptr_t*>(game_main + 0x270u);
            if (holder >= 0x10000u && IsAddressReadable(holder + 0x10u, 8u))
            {
               const uintptr_t deque_ptr = *reinterpret_cast<const uintptr_t*>(holder + 0x10u);
               size_t mgr_count = 0;
               uintptr_t first_mgr = 0;
               if (deque_ptr >= 0x10000u && ReadDequePtr(deque_ptr, 0, first_mgr, &mgr_count) && mgr_count > 0)
               {
                  mgr = first_mgr;
                  if (mgr_count > 1 && !ReadDequePtr(deque_ptr, mgr_count - 1u, mgr)) mgr = 0;
               }
            }
         }
      }
      if ((mgr < 0x10000u || !IsAddressReadable(mgr, 0x50u) || *reinterpret_cast<const uintptr_t*>(mgr) != exe_base + kVtGameModeMgr) &&
          IsAddressReadable(exe_base + 0x0187F358u, 8u))
      {
         const uintptr_t field_mode = *reinterpret_cast<const uintptr_t*>(exe_base + 0x0187F358u);
         if (field_mode >= 0x10000u && IsAddressReadable(field_mode + 0x20u, 8u))
            mgr = *reinterpret_cast<const uintptr_t*>(field_mode + 0x20u);
      }
      if (mgr < 0x10000u || !IsAddressReadable(mgr, 0x50u) || *reinterpret_cast<const uintptr_t*>(mgr) != exe_base + kVtGameModeMgr)
         return;

      uintptr_t battle_mode = 0;
      bool blocking_overlay = false;
      bool active_balloon_select = false;
      uintptr_t top_vt_rva = 0;
      const auto is_balloon_select_open = [](uintptr_t mode) -> bool
      {
         if (!IsAddressReadable(mode + 0x60u, 8u)) return false;
         const uintptr_t bs = *reinterpret_cast<const uintptr_t*>(mode + 0x60u);
         if (bs < 0x10000u || !IsAddressReadable(bs, 0x44u)) return false;
         // Mirrors BalloonSelect::Update (0x0026B530..0x0026B5AE): active (+0x40), visible (+0x41), running (+0x08), active choice ptr (+0x00)
         return *reinterpret_cast<const uint8_t*>(bs + 0x40u) != 0u &&
                *reinterpret_cast<const uint8_t*>(bs + 0x41u) != 0u &&
                *reinterpret_cast<const uint8_t*>(bs + 0x08u) != 0u &&
                *reinterpret_cast<const uintptr_t*>(bs) != 0u;
      };
      for (size_t layer = 0; layer < 3u; layer++)
      {
         const uintptr_t outer_vec = mgr + 0x08u + layer * 0x18u;
         const uintptr_t outer_begin = *reinterpret_cast<const uintptr_t*>(outer_vec);
         const uintptr_t outer_end = *reinterpret_cast<const uintptr_t*>(outer_vec + 8u);
         if (outer_begin < 0x10000u || outer_end <= outer_begin) continue;
         const size_t outer_bytes = outer_end - outer_begin;
         if ((outer_bytes % 0x18u) != 0 || outer_bytes > 0x18u * 64u) continue;

         const uintptr_t inner_vec = outer_end - 0x18u;
         if (!IsAddressReadable(inner_vec, 0x18u)) continue;
         const uintptr_t m_begin = *reinterpret_cast<const uintptr_t*>(inner_vec);
         const uintptr_t m_end = *reinterpret_cast<const uintptr_t*>(inner_vec + 8u);
         if (m_begin < 0x10000u || m_end <= m_begin) continue;
         const size_t m_bytes = m_end - m_begin;
         if ((m_bytes % 8u) != 0 || m_bytes > 8u * 64u || !IsAddressReadable(m_begin, m_bytes)) continue;

         const size_t mode_count = m_bytes / 8u;
         for (size_t i = 0; i < mode_count; i++)
         {
            const uintptr_t mode = *reinterpret_cast<const uintptr_t*>(m_begin + i * 8u);
            if (mode < 0x10000u || !IsAddressReadable(mode, 0x30u)) continue;
            const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(mode);
            if (vt <= exe_base) continue;
            const uintptr_t vt_rva = vt - exe_base;
            const int32_t mode_id = *reinterpret_cast<const int32_t*>(mode + 8u);
            if (vt_rva != 0x0116BB18u || is_balloon_select_open(mode))
               top_vt_rva = vt_rva;
            if (vt_rva == kVtGameModeBattle && !battle_mode)
            {
               battle_mode = mode;
               out_battle_in_stack = true;
            }
            else if (vt_rva == 0x0116BB18u) // BalloonSelectMode (stays mounted passively; only active while its choice UI is open)
            {
               if (is_balloon_select_open(mode))
               {
                  active_balloon_select = true;
                  blocking_overlay = true;
               }
            }
            else if (vt_rva == 0x0139EB98u || // LocalGameModeCommonBalloonSelect
                     vt_rva == 0x0139EC58u || // LocalGameModeCommonYesNoSelectMessage
                     vt_rva == 0x01288578u || // EventItemSelectGameMode
                     vt_rva == 0x01220380u || // UtilMode<FMStateSelectAlternative> (stays suspended underneath launched hangout events!)
                     vt_rva == 0x01220070u)   // UtilMode<FMStateSelectItem>
            {
               blocking_overlay = true;
            }
            if (mode_id == 0x1D || // Pause / Camp / Option menu
                (mode_id == 0x04 && (vt_rva != 0x0116BB18u || active_balloon_select)) || // BalloonSelectMode (only when open)
                mode_id == 0x0B || // Movie
                mode_id == 0x10 || // System / tutorial dialog
                mode_id == 0x14 || // Save / Load screen
                mode_id == 0x1B || // Yes / No modal
                mode_id == 0x1C)   // Sub-menu modal
            {
               blocking_overlay = true;
            }
         }
      }
      // Invitation / selection modes can stay suspended underneath a launched hangout GameModeEvent (e.g. Tropical Resort
      // fe01_250), so only count them when they are on top of the active mode stack (or when BalloonSelect's UI is genuinely open).
      const bool top_is_choice = (top_vt_rva == 0x0139EB98u || // LocalGameModeCommonBalloonSelect
                                  top_vt_rva == 0x0139EC58u || // LocalGameModeCommonYesNoSelectMessage
                                  top_vt_rva == 0x01288578u || // EventItemSelectGameMode
                                  top_vt_rva == 0x01220380u || // UtilMode<FMStateSelectAlternative>
                                  top_vt_rva == 0x01220070u);  // UtilMode<FMStateSelectItem>
      out_choice_in_stack = active_balloon_select || top_is_choice;
      live_choice_source_rva.store(active_balloon_select ? 0x0116BB18u : (top_is_choice ? static_cast<uint32_t>(top_vt_rva) : 0u),
                                   std::memory_order_relaxed);
      out_battle_on_top = out_battle_in_stack && !blocking_overlay;
      if (!battle_mode) return;

      const uintptr_t state_mgr = *reinterpret_cast<const uintptr_t*>(battle_mode + 0x28u);
      if (state_mgr < 0x10000u || !IsAddressReadable(state_mgr, 0x40u) ||
          *reinterpret_cast<const uintptr_t*>(state_mgr) != exe_base + kVtBtlStateMgr)
         return;

      size_t btl_stack_size = 0;
      uintptr_t first_state = 0;
      if (!ReadDequePtr(state_mgr + 0x10u, 0, first_state, &btl_stack_size) || btl_stack_size == 0) return;
      uintptr_t top_state = first_state;
      if (btl_stack_size > 1 && !ReadDequePtr(state_mgr + 0x10u, btl_stack_size - 1u, top_state)) return;
      if (top_state < 0x10000u || !IsAddressReadable(top_state, 8u)) return;

      const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(top_state);
      if (vt <= exe_base) return;
      const uintptr_t vt_rva = vt - exe_base;
      // Victory / results / boss death states: keep at normal 100% speed so victory animation, fanfare, and results feel natural
      out_in_result = (vt_rva == 0x013C3A88u || // BtlStateEndWait
                       vt_rva == 0x013C3AE8u || // BtlStateResultStart (victory animation & fanfare)
                       vt_rva == 0x013C3B48u || // BtlStateResultDropItem (results / drop items screen)
                       vt_rva == 0x013C3BA8u || // BtlStateAfterBattle (post-battle transition)
                       vt_rva == 0x013C39C8u);  // BtlStateDeadBoss (boss defeat cinematic)
   }

   // The engine multiplies its frame time by [ctrl+0x8]%, which it refreshes from [ctrl+0xC] every frame (0x006D6B60, 0x006D6C20).
   // Battles are recognised by [app+0xD8] == 1.0 (0x0085888E), GameModeBattle on Core's stack, or DepthPrecision::InBattle().
   inline void UpdateBattleSpeed(bool allow = true)
   {
      auto& s = Get();
      uintptr_t ctrl = 0;
      bool battle_dt_flag = false;
      if (s.exe_base && IsAddressReadable(s.exe_base + 0x01B9BCB8u, 8))
      {
         const uintptr_t app = *reinterpret_cast<const uintptr_t*>(s.exe_base + 0x01B9BCB8u);
         if (IsAddressReadable(app + 0xD8u, 4) && IsAddressReadable(app + 0x2A8u, 8))
         {
            battle_dt_flag = std::fabs(*reinterpret_cast<const float*>(app + 0xD8u) - 1.f) < 0.01f;
            ctrl = *reinterpret_cast<const uintptr_t*>(app + 0x2A8u);
            if (!IsAddressWritable(ctrl, 0x18)) ctrl = 0;
         }
      }
      bool battle_in_stack = false;
      bool battle_on_top = false;
      bool in_result = false;
      bool choice_in_stack = false;
      ReadGameModes(s.exe_base, battle_in_stack, battle_on_top, in_result, choice_in_stack);
      const bool in_battle = battle_dt_flag || battle_in_stack || DepthPrecision::InBattle();
      const bool battle_on_top_effective = battle_in_stack ? battle_on_top : in_battle;
      live_in_battle.store(in_battle, std::memory_order_relaxed);
      live_battle_on_top.store(battle_on_top_effective, std::memory_order_relaxed);
      live_in_battle_result.store(in_result, std::memory_order_relaxed);
      live_in_choice.store(choice_in_stack, std::memory_order_relaxed);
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
#if DEVELOPMENT
      if (external_speed_override.load(std::memory_order_acquire))
      {
         s.we_modified_battle_speed = false;
         live_battle_speed_pct.store(speed, std::memory_order_relaxed);
         return;
      }
#endif
      // Never touch a value that is neither the default nor our own.
      // Holding RT temporarily inverts the current Faster Battles toggle (speeds up when OFF, slows to 1x when ON)
      // so both RB (toggle) and RT (hold) always respond regardless of the Faster Battles setting.
      const bool ours = s.we_modified_battle_speed && speed == s.battle_speed_written;
      const bool speed_requested = battle_speed_enabled != s.battle_speed_rt_held;
      if (allow && speed_requested && in_battle && !in_result)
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

      const HMODULE exe = GetModuleHandleW(nullptr);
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

      // 1b. Walk/Run Foot-Slide Sync: UserModeRealWorld (0x00899A7B) + UserModeReflector (0x0089A2D8 & 0x0089A0F7)
      static constexpr uint8_t kAnimRateBytes[18] = {
         0xF3, 0x0F, 0x10, 0x4C, 0x24, 0x44, 0x48, 0x8B, 0x84,
         0x24, 0x68, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x48, 0x20
      };
      static constexpr uint8_t kRflThreshBytes[15] = {
         0xF3, 0x0F, 0x10, 0x4C, 0x24, 0x38, 0x0F, 0x2F, 0xC8,
         0x0F, 0x82, 0xAB, 0x00, 0x00, 0x00
      };
      bool ok_rw = false, ok_rfl = false, ok_thresh = false;
      if (CameraTools::VerifyReadableBytes(base + 0x00899A7Bu, kAnimRateBytes, sizeof(kAnimRateBytes)))
      {
         auto res = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x00899A7Bu), OnRealWorldAnimRateHook, safetyhook::MidHook::StartDisabled);
         if (res) { s.anim_rw_hook = std::move(*res); ok_rw = static_cast<bool>(s.anim_rw_hook.enable()); }
      }
      if (CameraTools::VerifyReadableBytes(base + 0x0089A2D8u, kAnimRateBytes, sizeof(kAnimRateBytes)))
      {
         auto res = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x0089A2D8u), OnReflectorAnimRateHook, safetyhook::MidHook::StartDisabled);
         if (res) { s.anim_rfl_hook = std::move(*res); ok_rfl = static_cast<bool>(s.anim_rfl_hook.enable()); }
      }
      if (CameraTools::VerifyReadableBytes(base + 0x0089A0F7u, kRflThreshBytes, sizeof(kRflThreshBytes)))
      {
         auto res = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x0089A0F7u), OnReflectorWalkRunThreshHook, safetyhook::MidHook::StartDisabled);
         if (res) { s.rfl_thresh_hook = std::move(*res); ok_thresh = static_cast<bool>(s.rfl_thresh_hook.enable()); }
      }
      const bool ok_foot_slide = ok_rw && ok_rfl && ok_thresh;

      // 2. B3Balloon auto-advance check (0x00311A05) — Voice-aware Cutscene Autoplay
      static constexpr uint8_t kBalloonBytes[17] = {
         0x48, 0x8B, 0x4C, 0x24, 0x50, 0xE8, 0x08, 0xEE,
         0xD3, 0xFF, 0x0F, 0xB6, 0xC0, 0x85, 0xC0, 0x74, 0x2C
      };
      bool ok_auto = false;
      if (CameraTools::VerifyReadableBytes(base + 0x00311A05u, kBalloonBytes, sizeof(kBalloonBytes)))
      {
         // uint8 IsVoicePlaying(int handle), uint8 IsVoiceSlotPlaying(int slot), int GetTextAutoAdvance() { return [0x0185685C]; }
         static constexpr uint8_t kVoiceBytes[24] = {
            0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x48, 0xC6, 0x44, 0x24, 0x20,
            0x00, 0x33, 0xC0, 0x66, 0x89, 0x44, 0x24, 0x24, 0xEB, 0x0D, 0x0F, 0xB7
         };
         static constexpr uint8_t kVoiceSlotBytes[24] = {
            0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x38, 0xE8, 0x1A, 0xA8, 0xAD,
            0xFF, 0x8B, 0x54, 0x24, 0x40, 0x48, 0x8B, 0xC8, 0xE8, 0x07, 0x26, 0x73
         };
         static constexpr uint8_t kAutoSettingBytes[7] = { 0x8B, 0x05, 0x76, 0x72, 0x53, 0x01, 0xC3 };
         if (CameraTools::VerifyReadableBytes(base + 0x00548720u, kVoiceBytes, sizeof(kVoiceBytes)))
            s.fn_is_voice_playing = reinterpret_cast<FnIsVoicePlaying>(const_cast<uint8_t*>(base + 0x00548720u));
         if (CameraTools::VerifyReadableBytes(base + 0x005487D0u, kVoiceSlotBytes, sizeof(kVoiceSlotBytes)))
            s.fn_is_voice_slot_playing = reinterpret_cast<FnIsVoicePlaying>(const_cast<uint8_t*>(base + 0x005487D0u));
         if (CameraTools::VerifyReadableBytes(base + 0x0031F5E0u, kAutoSettingBytes, sizeof(kAutoSettingBytes)) && IsAddressReadable(s.exe_base + 0x0185685Cu, 4))
            s.auto_setting = reinterpret_cast<const int32_t*>(base + 0x0185685Cu);
         auto res = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x00311A05u), OnBalloonAutoplayHook, safetyhook::MidHook::StartDisabled);
         if (res) { s.autoplay_hook = std::move(*res); ok_auto = static_cast<bool>(s.autoplay_hook.enable()); }
      }

      // 2b. BalloonSelect::Update active body (0x0026B5AE) — Hides Autoplay indicator only while a choice menu is genuinely open
      static constexpr uint8_t kChoiceBytes[19] = {
         0x48, 0x8B, 0x44, 0x24, 0x40, 0x48, 0x8B, 0x50, 0x70, 0x48,
         0x8B, 0x4C, 0x24, 0x40, 0xE8, 0x25, 0xF8, 0xDC, 0xFF
      };
      if (CameraTools::VerifyReadableBytes(base + 0x0026B5AEu, kChoiceBytes, sizeof(kChoiceBytes)))
      {
         auto res = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x0026B5AEu), OnBalloonSelectHook, safetyhook::MidHook::StartDisabled);
         if (res) { s.choice_hook = std::move(*res); (void)s.choice_hook.enable(); }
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
      foot_slide_hook_ok.store(ok_foot_slide, std::memory_order_release);
      autoplay_hook_ok.store(ok_auto, std::memory_order_release);
      movie_hook_ok.store(ok_movie, std::memory_order_release);

      char buf[160];
      snprintf(buf, sizeof(buf), "Active (Move/Sprint=%d FootSlide=%d Autoplay=%d SkipFMV=%d SkipLogos=%d)", int(ok_move), int(ok_foot_slide), int(ok_auto), int(ok_movie), int(logo_hook_ok.load()));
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
         s.battle_speed_rt_held = false;
         s.want_sprint.store(always_sprint, std::memory_order_relaxed);
         return;
      }

      const uint64_t now_ms = GetTickCount64();
      // Track keyboard/mouse input while focused so the autoplay badge auto-hides when hands-off
      LASTINPUTINFO lii = {};
      lii.cbSize = sizeof(lii);
      if (GetLastInputInfo(&lii))
      {
         if (s.has_win32_input_tick && lii.dwTime != s.last_win32_input_tick)
         {
            s.last_player_input_ms.store(now_ms, std::memory_order_relaxed);
            last_input_is_gamepad.store(false, std::memory_order_relaxed);
         }
         s.last_win32_input_tick = lii.dwTime;
         s.has_win32_input_tick = true;
      }

      // Sprint, battle speed & cutscene inputs from gamepad
      float rt = 0.f;
      bool rb = false, l3 = false, r3 = false, btn_start = false, btn_b = false;
      CameraTools::GetQoLPadState(rt, rb, l3, r3, btn_start, btn_b);
      if (rt > 0.2f || rb || l3 || r3 || btn_start || btn_b)
         last_input_is_gamepad.store(true, std::memory_order_relaxed);

      const bool in_battle = live_in_battle.load(std::memory_order_relaxed);
      const bool battle_controls_active = in_battle && live_battle_on_top.load(std::memory_order_relaxed) &&
                                          !live_in_battle_result.load(std::memory_order_relaxed) &&
                                          !suppress_hotkeys && !CameraTools::free_cam;

      // In battles, RB and RT are unused by the game: RT holds battle speed-up, RB toggles Faster Battles
      s.battle_speed_rt_held = battle_controls_active && rt > 0.35f;
      if (battle_controls_active && rb && !s.prev_rb)
      {
         battle_speed_enabled = !battle_speed_enabled;
         s.last_battle_toggle_ms.store(now_ms, std::memory_order_relaxed);
      }

      // F7 hotkey (anytime) or RB (during cutscenes/story hangouts only — never in battles, choice menus, or field NPC talk) toggles Cutscene Autoplay
      const bool f7 = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
      const uint64_t choice_ms = s.last_choice_ms.load(std::memory_order_relaxed);
      const bool in_choice = live_in_choice.load(std::memory_order_relaxed) || (choice_ms != 0u && now_ms >= choice_ms && (now_ms - choice_ms) < 250u);
      const uint64_t balloon_ms = s.last_balloon_ms.load(std::memory_order_relaxed);
      const bool story_balloon_active = (balloon_ms != 0u && now_ms >= balloon_ms && (now_ms - balloon_ms) < 500u);
      const bool in_costume = CameraTools::in_costume_preview.load(std::memory_order_relaxed);
      const bool in_cutscene = (CameraTools::in_cutscene_last.load(std::memory_order_relaxed) || story_balloon_active) && !in_battle && !in_choice && !in_costume;
      const bool rb_autoplay_edge = rb && !s.prev_rb && in_cutscene && !CameraTools::free_cam;
      if (!suppress_hotkeys && ((f7 && !s.prev_f7) || rb_autoplay_edge))
      {
         cutscene_autoplay = !cutscene_autoplay;
         s.last_toggle_ms.store(now_ms, std::memory_order_relaxed);
         s.last_player_input_ms.store(now_ms, std::memory_order_relaxed);
      }
      s.prev_f7 = f7;
      s.prev_rb = rb;

      const bool f6 = (GetAsyncKeyState(VK_F6) & 0x8000) != 0;
      if (!suppress_hotkeys && f6 && !s.prev_f6)
      {
         battle_speed_enabled = !battle_speed_enabled;
         if (in_battle) s.last_battle_toggle_ms.store(now_ms, std::memory_order_relaxed);
      }
      s.prev_f6 = f6;

      // Apply immediately if RB/RT/F6 changed battle speed on this frame
      if (in_battle) UpdateBattleSpeed();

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
      if (s.anim_rw_hook) (void)s.anim_rw_hook.disable();
      if (s.anim_rfl_hook) (void)s.anim_rfl_hook.disable();
      if (s.rfl_thresh_hook) (void)s.rfl_thresh_hook.disable();
      if (s.autoplay_hook) (void)s.autoplay_hook.disable();
      if (s.choice_hook) (void)s.choice_hook.disable();
      if (s.movie_btn_hook) (void)s.movie_btn_hook.disable();
      if (s.movie_skip_hook) (void)s.movie_skip_hook.disable();
      const uint64_t deadline = GetTickCount64() + 50u;
      while (active_calls.load(std::memory_order_acquire) != 0u && GetTickCount64() < deadline)
         Sleep(0);
      s.move_hook = {};
      s.anim_rw_hook = {};
      s.anim_rfl_hook = {};
      s.rfl_thresh_hook = {};
      s.autoplay_hook = {};
      s.choice_hook = {};
      s.movie_btn_hook = {};
      s.movie_skip_hook = {};
      s.logo_hook = {};
      logo_hook_ok.store(false, std::memory_order_release);
      move_hook_ok.store(false, std::memory_order_release);
      foot_slide_hook_ok.store(false, std::memory_order_release);
      autoplay_hook_ok.store(false, std::memory_order_release);
      movie_hook_ok.store(false, std::memory_order_release);
   }
}