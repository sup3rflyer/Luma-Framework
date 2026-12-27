#pragma once

#if DEVELOPMENT

#include <safetyhook.hpp>
#include "qol_tools.h"
#include "cutscene_focus.h"
#include "virtual_pad.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>

// Starts any event (cutscene) of the game from the field, and walks to a camera shot or a line of dialogue in it. Only for tests: "tools/qa_events.py" drives it by DevIPC.
//
// A session that played an event this way must never reach a save file or Steam. Four guards see to that. They go in with the first "play_event" (or "arm_event_launcher"),
// all of them or none, and stay until the game closes, so everything after that can't be saved either. Restart the game to play normally:
//  - 0x8AFCE0, marks an event as seen: does nothing while we launch one. The event itself gets a flag that keeps it from marking when it ends
//  - 0xCBB780, SetAchievement + StoreStats of Steam
//  - 0x7CA000, writes SYSTEM.DAT
//  - 0x1C53BB, behind the check for a save: "can't save now", so the menu goes back without writing
//
// Two more hooks do nothing until they are needed:
//  - 0x6EDD20, once per frame on the thread of the game. Everything that touches the game happens here. DevIPC only leaves a request, and collects the answer
//  - 0x5C9D90, bool Fetch(sequence, std::vector<uint32_t>& command, bool consume): the next command of a script. "false" with an empty vector means "nothing now", and the script waits.
//    Its caller (0x6DAAD0) ignores the result and only looks at the vector, which it uses again for every command. One that isn't cleared runs the last command forever
//
// The shot, sequence and speaker come from "CutsceneFocus", the line from the dialogue box that "QoLTools" saw last.
namespace EventLauncher
{
   struct Signature
   {
      uint32_t rva;
      const char* name;
      const char* bytes;
   };
   enum Address : int { PushEvent, GetCore, TopKind, GetEventManager, CurrentEvent, IsActive, EndCurrent, PopState, ApplySky, IpuSet, FrameUpdate, FetchCommand, MarkExecuted, Achievement, WriteSystem, SaveCheck, AddressCount };
   // Each is found exactly once in the code of the game
   constexpr Signature kSignatures[AddressCount] = {
      { 0x99CD10, "PushEvent", "44 89 4C 24 20 44 88 44 24 18 89 54 24 10 48 89 4C 24 08 48 83 EC 78 48" },
      { 0x115D60, "GetCore", "48 8B 05 29 97 76 01 C3 CC CC CC CC CC CC CC CC" },
      { 0x99E690, "TopKind", "48 89 4C 24 08 48 83 EC 28 48 8B 4C 24 30 E8 D3 17 6B FF 48" },
      { 0x6D6E60, "GetEventManager", "48 89 4C 24 08 48 83 EC 28 48 8B 44 24 30 48 8B 48 20 E8 1D 74 95 FF 48" },
      { 0x5DB810, "CurrentEvent", "48 89 4C 24 08 48 83 EC 38 48 C7 44 24 20 00 00 00 00 48 8B 44 24 40 48 8B 48 08 E8" },
      { 0x5DB860, "IsActive", "48 89 4C 24 08 48 83 EC 38 48 8B 44 24 40 48 8B 48 08 E8 EF" },
      { 0x5DB670, "EndCurrent", "48 89 4C 24 08 48 83 EC 48 C7 44 24 20 FF FF FF FF 48 8B 44 24 50 48 8B" },
      { 0x99BD60, "PopState", "48 89 4C 24 08 48 83 EC 38 48 8B 4C 24 40 E8 03 41 6B FF 48 89 44 24 20 48 8D 4C 24 20 E8 90 7A 68 FF" },
      { 0x4A3FA0, "ApplySky", "89 54 24 10 48 89 4C 24 08 48 83 EC 28 41 B0 01 8B 54 24 38 48 8B 4C 24 30 E8 52 86" },
      { 0x6F4E80, "IpuSet", "44 88 44 24 18 89 54 24 10 48 89 4C 24 08 48 83 EC 78 48 C7 44 24 58 FE" },
      { 0x6EDD20, "FrameUpdate", "F3 0F 11 4C 24 10 48 89 4C 24 08 48 83 EC 28 E8 3C BD 56 00" },
      { 0x5C9D90, "FetchCommand", "44 88 44 24 18 48 89 54 24 10 48 89 4C 24 08 48 83 EC 48 C6" },
      { 0x8AFCE0, "MarkExecuted", "44 89 44 24 18 88 54 24 10 89 4C 24 08 48 83 EC 58 48 C7 44" },
      { 0xCBB780, "Achievement", "48 89 54 24 10 48 89 4C 24 08 48 83 EC 28 48 8B 44 24 30 48 83 78 70 00 75 04 32 C0 EB 3E 48 8B" },
      { 0x7CA000, "WriteSystem", "48 89 4C 24 08 48 83 EC 58 E8 89 BE 84 FF E8 37" },
      { 0x1C53B6, "SaveCheck", "E8 0B 25 E7 FF 85 C0 0F 85 29 01 00 00" },
   };

   constexpr uintptr_t kApp = 0x0187F358u, kFieldMap = 0x0187F2A0u, kFrameApp = 0x01B9BCB8u;
   constexpr uintptr_t kDebugPlay = 0x01B70315u; // No event follows by itself. Stays on
   constexpr uintptr_t kDebugPush = 0x01B70B70u; // Only during the push
   constexpr uint32_t kCommandEnd = 0x7F000000u, kCommandTitle = 0x7500001Bu, kCommandTitleWait = 0x7500005Au, kCommandFormation = 0x7500005Bu;
   constexpr int kStateField = 0, kStateEvent = 8;
   constexpr int kSkyCount = 20;                 // Time of the day * 5 + weather
   constexpr int kFullSpeed = 100, kSeekSpeed = 500, kMaxSpeed = 500;

   enum class Phase : int { Idle, Playing, Seeking, Settling, Frozen, Stopping };
   enum class Kind : int { None, Play, GotoShot, GotoShotEnd, GotoLine, Stop };
   inline const char* KindName(Kind kind)
   {
      static constexpr const char* names[] = { "none", "play_event", "event_goto", "event_goto_end", "event_goto_line", "stop_event" };
      return names[int(kind)];
   }

   struct Request
   {
      Kind kind = Kind::None;
      int id = -1, sky = -1;
      bool debug_flag = false;
      bool hold = false;       // Play: not even the first command runs until a goto
      bool force = false;      // Stop: also while the event may still load its map
      int target = 0, settle = 30, freeze_pct = 1;
      float timeout_sec = 45.f;
   };

   struct Status
   {
      Phase phase = Phase::Idle;
      int top_state_kind = -1, map_id = -1, sky_index = -1, active_event_id = -1, launched_event_id = -1;
      int sequence = -1, shot = -1, line = -1, line_state = 0, line_count = 0, speaker = -1;
      int speed_pct = kFullSpeed;
      bool script_hold = false, event_active = false, title_card = false;
   };

   struct World // Of the game, read anew every frame
   {
      uintptr_t core = 0, field_map = 0, sky = 0, manager = 0, event = 0;
      int top_kind = -1, map_id = -1, sky_index = -1, event_id = -1;
      bool active = false;
   };

   struct Progress
   {
      int event_id = -1, sequence = -1, shot = -1, speaker = -1;
      int line = -1, line_state = 0, line_count = 0;
   };

   // Only the thread of the game
   struct Runner
   {
      Phase phase = Phase::Idle;
      uint32_t token = 0;              // Of the request that we work on, 0: none
      Request request;
      int launched_id = -1;
      bool was_active = false;
      bool hold = false;
      bool script_ran = false;         // It got at least one command
      int speed = kFullSpeed;
      int last_line = -1;              // The furthest one that was shown
      uint64_t play_ms = 0, deadline_ms = 0, progress_ms = 0, tap_ms = 0;
      uint32_t settle_from = 0, settle_begin = 0;
      bool settle_counts = false;
      bool end_peeking_next = false;   // GotoShotEnd: Fetch peeked the next kCommandShot or kCommandEnd
      bool title_card = false;
      bool choice_tap_phase = false;   // Alternates down -> confirm so FEELING choices (which start unselected) always pick an option
      int seen_sequence = -1, seen_shot = -1, seen_line = -1;
      bool took_autoplay = false, saved_autoplay = false;
      bool took_fmv = false, saved_fmv = false;
   };

   enum class JobState : int { None, Posted, Running, Done };

   struct Functions
   {
      void(__fastcall* push_event)(void* core, int id, uint8_t, int, uint8_t) = nullptr;
      void*(__fastcall* get_core)() = nullptr;
      int(__fastcall* top_kind)(void* core) = nullptr;
      void*(__fastcall* get_event_manager)(void* app) = nullptr;
      void*(__fastcall* current_event)(void* manager) = nullptr;
      uint8_t(__fastcall* is_active)(void* manager) = nullptr;
      int(__fastcall* end_current)(void* manager) = nullptr;
      void(__fastcall* pop_state)(void* core) = nullptr;
      void(__fastcall* apply_sky)(void* sky, int index) = nullptr;
      void(__fastcall* ipu_set)(void* ipu_manager, int id, uint8_t force) = nullptr;
      uint8_t(__fastcall* fetch)(void* sequence, uint32_t** command, uint8_t consume) = nullptr; // The original, behind our hook
   };

   struct State
   {
      safetyhook::MidHook frame_hook, save_hook;
      safetyhook::InlineHook fetch_hook, mark_hook, achievement_hook, system_hook;
      uintptr_t base = 0;
      Functions fn;
      Runner run;
      uint32_t present_count = 0;              // Present thread, until the hooks are in
      std::atomic<uint32_t> presents = 0;
      std::atomic<uint32_t> frame_thread = 0;

      std::mutex mutex;                        // Of all below. Only held to copy, never during a call of the game
      JobState job = JobState::None;
      uint32_t token = 0;
      Request request;
      bool job_ok = false;
      std::string job_message;
      uint64_t posted_ms = 0, give_up_ms = 0;
      Status status;
      std::string last_error;
   };

   inline std::atomic<bool> installed = false;
   inline std::atomic<bool> hooks_ok = false;        // All signatures match, and the frame and script hooks are in
   inline std::atomic<bool> guards_armed = false;    // Somebody asked for them
   inline std::atomic<bool> guards_ok = false;       // All four are in
   inline std::atomic<bool> broken = false;          // The game crashed inside of a call. Nothing more is started
   inline std::atomic<bool> launching = false;
   inline std::atomic<bool> watch_script = false;    // The script hook has something to do
   inline std::atomic<int> wanted_speed = -1, wanted_freeze = -1; // From other threads. -1: nothing new. Freeze: speed in percent, or kUnfreeze
   constexpr int kUnfreeze = 1000;
   inline std::atomic<int> tap_action = 0; // 1 = down, 2 = confirm
   inline std::atomic<uint32_t> blocked_marks = 0, blocked_achievements = 0, blocked_system_writes = 0, blocked_saves = 0;
   inline std::atomic<uint32_t> active_calls = 0;

   inline State& Get()
   {
      static State& s = *new State();
      return s;
   }

   struct ActiveCallGuard
   {
      ActiveCallGuard() { active_calls.fetch_add(1, std::memory_order_acquire); }
      ~ActiveCallGuard() { active_calls.fetch_sub(1, std::memory_order_release); }
      ActiveCallGuard(const ActiveCallGuard&) = delete;
      ActiveCallGuard& operator=(const ActiveCallGuard&) = delete;
   };

   inline void SetError(std::string text)
   {
      reshade::log::message(reshade::log::level::warning, ("Blue Reflection EventLauncher: " + text).c_str());
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      s.last_error = std::move(text);
   }

   // ------------------------------------------------------------------ Calls and memory of the game. The functions with __try only have plain data

   __declspec(noinline) inline bool ReadWorld(const State& s, World& w)
   {
      __try
      {
         using CutsceneFocus::ReadAt;
         w.core = reinterpret_cast<uintptr_t>(s.fn.get_core());
         w.field_map = ReadAt<uintptr_t>(s.base + kFieldMap);
         if (w.core && w.field_map) w.top_kind = s.fn.top_kind(reinterpret_cast<void*>(w.core)); // Reads behind the stack if there is no state yet, like while the game starts
         if (w.field_map)
         {
            w.map_id = ReadAt<int>(w.field_map + 0xF8);
            w.sky = ReadAt<uintptr_t>(w.field_map + 0x68);
            if (w.sky) w.sky_index = ReadAt<int>(w.sky + 4);
         }
         const uintptr_t app = ReadAt<uintptr_t>(s.base + kApp);
         if (!app || !ReadAt<uintptr_t>(app + 0x20)) return true;
         w.manager = reinterpret_cast<uintptr_t>(s.fn.get_event_manager(reinterpret_cast<void*>(app)));
         if (!w.manager || !ReadAt<uintptr_t>(w.manager + 8)) { w.manager = 0; return true; }
         w.active = s.fn.is_active(reinterpret_cast<void*>(w.manager)) != 0;
         if (w.active) w.event = reinterpret_cast<uintptr_t>(s.fn.current_event(reinterpret_cast<void*>(w.manager)));
         if (w.event) w.event_id = ReadAt<int>(w.event + 0x30);
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   __declspec(noinline) inline bool CallPush(const State& s, uintptr_t core, int id)
   {
      auto& debug_push = *reinterpret_cast<volatile uint8_t*>(s.base + kDebugPush);
      bool ok = true;
      launching.store(true, std::memory_order_seq_cst);
      __try
      {
         debug_push = 1;
         s.fn.push_event(reinterpret_cast<void*>(core), id, 1, 0, 1);
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
      debug_push = 0;
      launching.store(false, std::memory_order_seq_cst);
      return ok;
   }

   // Clears any leftover full-screen 2D IPU overlay (e.g. IPU[2] bg_black.g1t left active by a previous event's 0x75300001(2))
   __declspec(noinline) inline void ClearIpuOverlay(const State& s, uintptr_t field_map)
   {
      __try
      {
         using CutsceneFocus::ReadAt;
         if (!field_map || !s.fn.ipu_set) return;
         const uintptr_t ipu_mgr = ReadAt<uintptr_t>(field_map + 0xA8);
         if (ipu_mgr < 0x10000u || ReadAt<uintptr_t>(ipu_mgr) != s.base + 0x013816D8u) return;
         s.fn.ipu_set(reinterpret_cast<void*>(ipu_mgr), 1, 0);
      }
      __except (EXCEPTION_EXECUTE_HANDLER) {}
   }

   __declspec(noinline) inline bool CallPrepare(const State& s, uintptr_t sky, int index)
   {
      __try
      {
         *reinterpret_cast<volatile uint8_t*>(s.base + kDebugPlay) = 1;
         if (index >= 0) s.fn.apply_sky(reinterpret_cast<void*>(sky), index);
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   __declspec(noinline) inline bool SetEventFlags(uintptr_t event, bool debug_flag)
   {
      __try
      {
         *reinterpret_cast<uint8_t*>(event + 0x42) = 1; // Isn't marked as seen when it ends
         if (debug_flag) *reinterpret_cast<uint8_t*>(event + 0x41) = 1;
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   __declspec(noinline) inline bool CallPop(const State& s, uintptr_t core)
   {
      __try
      {
         if (s.fn.top_kind(reinterpret_cast<void*>(core)) == kStateEvent) s.fn.pop_state(reinterpret_cast<void*>(core));
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   // False: crashed. "left": the stack wasn't empty after a lot of calls
   __declspec(noinline) inline bool CallEndAll(const State& s, uintptr_t manager, bool& left)
   {
      __try
      {
         void* const m = reinterpret_cast<void*>(manager);
         for (int i = 0; i < 64 && s.fn.is_active(m); i++) s.fn.end_current(m);
         left = s.fn.is_active(m) != 0;
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   // The number at [[app+0x2A8]+0xC], see QoLTools::UpdateBattleSpeed
   __declspec(noinline) inline bool WriteSpeed(uintptr_t base, int percent)
   {
      __try
      {
         using CutsceneFocus::ReadAt;
         const uintptr_t app = ReadAt<uintptr_t>(base + kFrameApp);
         const uintptr_t control = app ? ReadAt<uintptr_t>(app + 0x2A8) : 0;
         if (!control) return false;
         auto& speed = *reinterpret_cast<int32_t*>(control + 0xC);
         if (speed != percent) speed = percent;
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   // +0x710 state (4 and 5: all of the line is shown), +0x714 line of the whole event, +0x6F0 list of all lines
   __declspec(noinline) inline bool ReadBalloon(uintptr_t balloon, Progress& p)
   {
      __try
      {
         using CutsceneFocus::ReadAt;
         const int state = ReadAt<int>(balloon + 0x710), line = ReadAt<int>(balloon + 0x714);
         if (line < 0 || state < 1 || state > 5) return true;
         p.line = line;
         p.line_state = state;
         const uintptr_t list = ReadAt<uintptr_t>(balloon + 0x6F0);
         if (!list) return true;
         const uintptr_t begin = ReadAt<uintptr_t>(list), end = ReadAt<uintptr_t>(list + 8);
         if (begin && end > begin && end - begin < 0x50u * 100000u) p.line_count = int((end - begin) / 0x50u);
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   __declspec(noinline) inline uint32_t FirstWord(uint32_t* const* command)
   {
      __try { return command[0] && command[1] > command[0] ? *command[0] : 0u; }
      __except (EXCEPTION_EXECUTE_HANDLER) { return 0u; }
   }

   // Blocking interactive UI commands that require player menu navigation and can stall/strand automated event playback:
   //  - 0x7500001B(20, ...) / 0x7500005A(20): Chapter-Clear Save Menu (16 events, e.g. ce05_130, ce12_010)
   //  - 0x7500005B()        / 0x7500005A(36): Pre-Boss Formation / Supporters Menu (7-11 events, e.g. ce08_100)
   __declspec(noinline) inline bool IsBlockingUiCommand(uint32_t* const* command)
   {
      __try
      {
         if (!command[0] || command[1] <= command[0]) return false;
         const uint32_t op = command[0][0];
         if (op == kCommandFormation) return true;
         if (command[1] - command[0] < 2) return false;
         const uint32_t arg0 = command[0][1];
         return (op == kCommandTitle && arg0 == 20u) || (op == kCommandTitleWait && (arg0 == 20u || arg0 == 36u));
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   // Depth of the event's sequence call stack (std::deque<int> at [sequence+8], _Mysize at +0x20).
   // 1 = root sub0 (where 0x7F000000 ends the whole event); >1 = child sub-sequence (where 0x7F000000 only returns to sub0).
   __declspec(noinline) inline uint64_t SequenceDepth(const void* sequence)
   {
      __try
      {
         using CutsceneFocus::ReadAt;
         if (!sequence) return 1u;
         const uintptr_t stk = ReadAt<uintptr_t>(reinterpret_cast<uintptr_t>(sequence) + 8);
         if (stk < 0x10000u) return 1u;
         return ReadAt<uint64_t>(stk + 0x20);
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return 1u; }
   }

   __declspec(noinline) inline bool IsCurrentSequence(const State& s, const void* sequence)
   {
      __try
      {
         using CutsceneFocus::ReadAt;
         const uintptr_t app = ReadAt<uintptr_t>(s.base + kApp);
         if (!app || !ReadAt<uintptr_t>(app + 0x20)) return false;
         void* const manager = s.fn.get_event_manager(reinterpret_cast<void*>(app));
         if (!manager || !ReadAt<uintptr_t>(reinterpret_cast<uintptr_t>(manager) + 8) || !s.fn.is_active(manager)) return false;
         return reinterpret_cast<uintptr_t>(s.fn.current_event(manager)) + 0x48 == reinterpret_cast<uintptr_t>(sequence);
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   // ------------------------------------------------------------------ Names

   // "ce01_040", "CE01_040", "EVENT_CE01_040.ebd", or the number. -1: there is none
   inline int ResolveEvent(std::string_view text)
   {
      if (text.empty()) return -1;
      if (std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; }))
      {
         if (text.size() > 6) return -1;
         const int id = std::stoi(std::string(text));
         return id < CutsceneFocus::kEventCount ? id : -1;
      }
      const std::string name = CutsceneFocus::ShortEventName(text);
      const auto& names = CutsceneFocus::Get().names; // Never changes once the hooks are in
      for (int id = 0; id < CutsceneFocus::kEventCount; id++)
         if (!name.empty() && names[id] == name) return id;
      return -1;
   }

   inline std::string EventName(int id)
   {
      return id >= 0 && id < CutsceneFocus::kEventCount ? CutsceneFocus::Get().names[id] : std::string();
   }

   // ------------------------------------------------------------------ Thread of the game

   inline Progress ReadProgress()
   {
      Progress p;
      const auto copy = [&p](const CutsceneFocus::GameState& g) {
         p.event_id = g.event_id;
         p.sequence = g.sequence;
         p.shot = g.shot;
         p.speaker = g.speaker;
      };
      auto& focus = CutsceneFocus::Get();
      if (focus.game_thread.load(std::memory_order_relaxed) == GetCurrentThreadId()) copy(focus.live);
      else
      {
         const std::lock_guard lock(focus.mutex);
         copy(focus.published);
      }
      const auto& qol = QoLTools::Get();
      const uint64_t seen = qol.last_balloon_ms.load(std::memory_order_relaxed);
      if (qol.pacer.balloon && seen != 0 && GetTickCount64() - seen < 500u) ReadBalloon(qol.pacer.balloon, p);
      return p;
   }

   inline void SetGameSpeed(State& s, int percent)
   {
      s.run.speed = percent;
      if (percent == kFullSpeed && !QoLTools::external_speed_override.load(std::memory_order_relaxed)) return; // Not ours
      if (percent != kFullSpeed) QoLTools::external_speed_override.store(true, std::memory_order_release);
      const bool written = WriteSpeed(s.base, percent);
      // Only after the normal speed is back, or else the battle speed takes ours for one that isn't its own, and never touches it again
      if (percent == kFullSpeed && written) QoLTools::external_speed_override.store(false, std::memory_order_release);
   }

   // Autoplay counts real time, so it would leave a line that we froze
   inline void TakeAutoplay(Runner& r, bool take)
   {
      if (take && !r.took_autoplay) r.saved_autoplay = QoLTools::cutscene_autoplay;
      if (take) QoLTools::cutscene_autoplay = false; // Again every frame: the auto-advance of the game turns it on as well
      else if (r.took_autoplay) QoLTools::cutscene_autoplay = r.saved_autoplay;
      r.took_autoplay = take;
   }

   inline void TakeSeeking(Runner& r, bool take)
   {
      QoLTools::dev_instant_dialogue.store(take, std::memory_order_release);
      if (take && !r.took_fmv) r.saved_fmv = QoLTools::skip_fmv;
      if (take) QoLTools::skip_fmv = true;
      else if (r.took_fmv)
      {
         QoLTools::skip_fmv = r.saved_fmv;
         QoLTools::Get().fmv_skip_pressed.store(false, std::memory_order_release); // Not for the next movie
      }
      r.took_fmv = take;
      if (!take) tap_action.store(0, std::memory_order_relaxed);
   }

   inline void SetPhase(State& s, Phase phase)
   {
      Runner& r = s.run;
      r.phase = phase;
      TakeSeeking(r, phase == Phase::Seeking);
      TakeAutoplay(r, phase == Phase::Seeking || phase == Phase::Settling || phase == Phase::Frozen);
      watch_script.store(phase != Phase::Idle || r.hold, std::memory_order_release);
   }

   inline void Finish(State& s, bool ok, std::string message)
   {
      Runner& r = s.run;
      if (r.token == 0) return;
      if (!ok) SetError(message);
      const std::lock_guard lock(s.mutex);
      if (s.token == r.token && s.job == JobState::Running)
      {
         s.job = JobState::Done;
         s.job_ok = ok;
         s.job_message = std::move(message);
      }
      r.token = 0;
   }

   // The event is over, or we don't care about it anymore
   inline void EndSession(State& s)
   {
      Runner& r = s.run;
      r.hold = false;
      r.launched_id = -1;
      r.title_card = false;
      SetPhase(s, Phase::Idle);
      SetGameSpeed(s, kFullSpeed);
   }

   inline std::string WhyNoPlay(const World& w)
   {
      if (!hooks_ok.load() || !guards_ok.load()) return "the hooks or guards aren't in";
      if (broken.load()) return "an earlier call into the game crashed, restart it";
      if (!w.core) return "the game isn't up yet";
      if (!w.field_map) return "no map is loaded, load a save first";
      if (!w.manager) return "no event manager";
      if (w.active) return std::format("event {} is running, stop it first", EventName(w.event_id));
      if (w.top_kind != kStateField) return std::format("not on the field (state {}): close menus and dialogues first", w.top_kind);
      if (QoLTools::live_in_battle.load(std::memory_order_relaxed)) return "in a battle";
      return {};
   }

   inline void StartPlay(State& s, const World& before, uint64_t now)
   {
      Runner& r = s.run;
      const Request q = r.request;
      if (const std::string why = WhyNoPlay(before); !why.empty()) return Finish(s, false, "can't play now: " + why);
      if (q.sky >= 0 && !before.sky) return Finish(s, false, "can't play now: this map has no sky to set");
      // The shots are counted from the first command on. Left over numbers of the last event would be wrong if it's the same one again.
      // Reset via CutsceneFocus::RequestReset() so it is safe even when OnPoseHook (0xB3320) runs on a different worker thread than 0x6EDD20.
      CutsceneFocus::RequestReset();
      QoLTools::Get().last_balloon_ms.store(0, std::memory_order_relaxed);
      ClearIpuOverlay(s, before.field_map);

      if (!CallPrepare(s, before.sky, q.sky) || !CallPush(s, before.core, q.id))
      {
         broken.store(true);
         return Finish(s, false, "the game crashed while it started the event, restart it");
      }
      World after;
      const bool read = ReadWorld(s, after);
      if (!read || !after.active || after.event_id != q.id || !SetEventFlags(after.event, q.debug_flag))
      {
         if (!CallPop(s, before.core)) broken.store(true);
         return Finish(s, false, std::format("the event didn't start (wanted {}, the game has {})", q.id, after.event_id));
      }
      r.launched_id = q.id;
      r.was_active = true;
      r.play_ms = r.progress_ms = now;
      r.last_line = r.seen_sequence = r.seen_shot = r.seen_line = -1;
      r.script_ran = false;
      r.title_card = false;
      r.hold = q.hold;
      SetPhase(s, q.hold ? Phase::Frozen : Phase::Playing);
      SetGameSpeed(s, kFullSpeed);
      Finish(s, true, std::format("playing {} ({})", EventName(q.id), q.id));
   }

   inline void StartSettle(State& s)
   {
      Runner& r = s.run;
      r.settle_from = r.settle_begin = s.presents.load(std::memory_order_relaxed);
      r.settle_counts = r.request.kind != Kind::GotoLine;
      SetPhase(s, Phase::Settling);
      SetGameSpeed(s, kFullSpeed);
   }

   inline bool IsReached(const Runner& r, const Progress& p)
   {
      if (r.request.kind == Kind::GotoLine) return p.line >= r.request.target;
      if (r.request.kind == Kind::GotoShotEnd) return r.end_peeking_next || (p.event_id == r.launched_id && p.shot > r.request.target);
      return p.event_id == r.launched_id && p.shot >= r.request.target;
   }

   inline void StartGoto(State& s, const World& w, const Progress& p, uint64_t now)
   {
      Runner& r = s.run;
      const bool line = r.request.kind == Kind::GotoLine;
      if (r.launched_id < 0 || !w.active) return Finish(s, false, "no event of ours is running, use play_event first");
      const int at = line ? (std::max)(p.line, r.last_line) : p.event_id == r.launched_id ? p.shot : -1;
      if (at > r.request.target) return Finish(s, false, std::format("already past {} {} (at {}), play the event again", line ? "line" : "shot", r.request.target, at));
      r.deadline_ms = now + uint64_t(r.request.timeout_sec * 1000.f);
      r.progress_ms = now;
      r.hold = false;
      r.end_peeking_next = false;
      if (IsReached(r, p)) return StartSettle(s);
      SetPhase(s, Phase::Seeking);
      SetGameSpeed(s, r.request.kind == Kind::GotoShotEnd ? 300 : kSeekSpeed);
   }

   inline void Unfreeze(State& s)
   {
      s.run.hold = false;
      SetPhase(s, s.run.launched_id >= 0 ? Phase::Playing : Phase::Idle);
      SetGameSpeed(s, kFullSpeed);
   }

   inline void StepSeek(State& s, const Progress& p, uint64_t now)
   {
      Runner& r = s.run;
      const bool line = r.request.kind == Kind::GotoLine;
      if (IsReached(r, p)) return StartSettle(s);
      if (line && p.line >= 0 && p.line_count > 0 && r.request.target >= p.line_count)
      {
         Unfreeze(s);
         return Finish(s, false, std::format("no line {}: the event has {}", r.request.target, p.line_count));
      }
      if (now >= r.deadline_ms)
      {
         Unfreeze(s);
         return Finish(s, false, std::format("timeout at shot {}, line {}", p.shot, r.last_line));
      }
      // A title card waits for a button. So do choices (FEELING choices start unselected and need down -> confirm) and movies
      const bool in_choice = QoLTools::live_in_choice.load(std::memory_order_relaxed);
      const uint64_t stalled = now - r.progress_ms;
      if (in_choice && stalled > 400u && now - r.tap_ms > 350u)
      {
         r.tap_ms = now;
         r.choice_tap_phase = !r.choice_tap_phase;
         tap_action.store(r.choice_tap_phase ? 1 : 2, std::memory_order_release);
      }
      else if (stalled > (r.title_card ? 2000u : 5000u) && now - r.tap_ms > 1500u)
      {
         r.tap_ms = now;
         QoLTools::Get().fmv_skip_pressed.store(true, std::memory_order_release);
         r.choice_tap_phase = !r.choice_tap_phase;
         tap_action.store(r.choice_tap_phase ? 1 : 2, std::memory_order_release);
      }
   }

   inline void StepSettle(State& s, const Progress& p)
   {
      Runner& r = s.run;
      const uint32_t now = s.presents.load(std::memory_order_relaxed);
      if (!r.settle_counts)
      {
         // Not before the line is there. If that never happens it's still better to show what there is
         if (p.line_state < 4 && now - r.settle_begin < 600u) return;
         r.settle_counts = true;
         r.settle_from = now;
      }
      if (now - r.settle_from < uint32_t(r.request.settle)) return;
      r.hold = true;
      SetPhase(s, Phase::Frozen);
      SetGameSpeed(s, r.request.freeze_pct);
      Finish(s, true, std::format("at sequence {}, shot {}, line {}", p.sequence, p.shot, p.line));
   }

   inline void StepStop(State& s, const World& w, const Progress& p, uint64_t now)
   {
      Runner& r = s.run;
      // The first commands load the map and the characters. Nobody ends an event in the middle of that in the real game
      const bool may_load = r.script_ran && p.shot < 0 && r.last_line < 0 && now - r.play_ms < 15000u;
      if (may_load && !r.request.force) return;
      bool left = false;
      if (!CallEndAll(s, w.manager, left))
      {
         broken.store(true);
         EndSession(s);
         return Finish(s, false, "the game crashed while it ended the event, restart it");
      }
      EndSession(s);
      ClearIpuOverlay(s, w.field_map);
      r.was_active = left;
      Finish(s, !left, left ? "some event doesn't end" : "stopped");
   }

   // Once per frame of the game
   inline void Frame(State& s, uint64_t now)
   {
      Runner& r = s.run;
      World w;
      if (!ReadWorld(s, w)) w = {};
      Progress p = w.active ? ReadProgress() : Progress{};

      bool fresh = false;
      {
         const std::lock_guard lock(s.mutex);
         if (s.job == JobState::Posted)
         {
            s.job = JobState::Running;
            r.token = s.token;
            r.request = s.request;
            fresh = true;
         }
         else if (r.token != 0 && (s.token != r.token || s.job != JobState::Running)) r.token = 0; // Given up on
      }
      if (r.token == 0 && (r.phase == Phase::Seeking || r.phase == Phase::Settling || r.phase == Phase::Stopping)) Unfreeze(s);

      if (r.was_active && !w.active && r.phase != Phase::Idle)
      {
         const bool stopping = r.phase == Phase::Stopping;
         const std::string message = std::format("the event ended (shot {}, line {})", r.seen_shot, r.last_line);
         EndSession(s);
         if (!fresh) Finish(s, stopping, message);
      }
      else if (r.was_active && !w.active) EndSession(s); // One that we didn't start, but froze or sped up
      r.was_active = w.active;

      if (w.active)
      {
         r.last_line = (std::max)(r.last_line, p.line);
         if (p.shot != r.seen_shot || p.sequence != r.seen_sequence || (p.line >= 0 && p.line != r.seen_line))
         {
            r.seen_shot = p.shot;
            r.seen_sequence = p.sequence;
            if (p.line >= 0) r.seen_line = p.line;
            r.progress_ms = now;
            r.title_card = false;
         }
      }

      if (fresh) switch (r.request.kind)
      {
      case Kind::Play: StartPlay(s, w, now); break;
      case Kind::GotoShot:
      case Kind::GotoShotEnd:
      case Kind::GotoLine: StartGoto(s, w, p, now); break;
      case Kind::Stop:
         if (r.launched_id < 0) Finish(s, !w.active, w.active ? "this event wasn't started by us, it has to end by itself" : "nothing to stop");
         else
         {
            Unfreeze(s);
            SetPhase(s, Phase::Stopping);
         }
         break;
      default: Finish(s, false, "unknown request"); break;
      }

      const int freeze = wanted_freeze.exchange(-1, std::memory_order_acq_rel), speed = wanted_speed.exchange(-1, std::memory_order_acq_rel);
      const bool steering = r.phase == Phase::Seeking || r.phase == Phase::Settling || r.phase == Phase::Stopping;
      if (freeze >= 0 && !steering)
      {
         if (freeze == kUnfreeze) Unfreeze(s);
         else if (w.active || r.launched_id >= 0)
         {
            r.hold = true;
            SetPhase(s, Phase::Frozen);
            SetGameSpeed(s, freeze);
         }
      }
      if (speed >= 0 && !steering) SetGameSpeed(s, speed);

      switch (r.phase)
      {
      case Phase::Seeking: StepSeek(s, p, now); break;
      case Phase::Settling: StepSettle(s, p); break;
      case Phase::Stopping: StepStop(s, w, p, now); break;
      default: break;
      }
      if (r.took_autoplay) TakeAutoplay(r, true);
      if (r.speed != kFullSpeed || QoLTools::external_speed_override.load(std::memory_order_relaxed)) SetGameSpeed(s, r.speed);

      Status status;
      status.phase = r.phase;
      status.top_state_kind = w.top_kind;
      status.map_id = w.map_id;
      status.sky_index = w.sky_index;
      status.event_active = w.active;
      status.active_event_id = w.event_id;
      status.launched_event_id = r.launched_id;
      status.sequence = p.sequence;
      status.shot = p.shot;
      status.line = p.line;
      status.line_state = p.line_state;
      status.line_count = p.line_count;
      status.speaker = p.speaker;
      status.speed_pct = r.speed;
      status.script_hold = r.hold;
      status.title_card = r.title_card;
      const std::lock_guard lock(s.mutex);
      s.status = status;
   }

   // Next command of a script. "command" is a std::vector<uint32_t>: begin, end, capacity
   inline uint8_t Fetch(State& s, void* sequence, uint32_t** command, uint8_t consume)
   {
      Runner& r = s.run;
      // Scripts inside of scripts also come here. Holding one of those would end it
      if (s.frame_thread.load(std::memory_order_relaxed) != GetCurrentThreadId() || !IsCurrentSequence(s, sequence)) return s.fn.fetch(sequence, command, consume);
      // One frame runs as many commands as it can, so the shot after the one we want could come before the next "Frame"
      if (r.phase == Phase::Seeking && r.request.kind == Kind::GotoShot && IsReached(r, ReadProgress())) StartSettle(s);
      const auto fetch_skip_save = [&](uint8_t do_consume) -> uint8_t {
         uint8_t res = s.fn.fetch(sequence, command, do_consume);
         while (res && r.launched_id >= 0 && IsBlockingUiCommand(command))
         {
            if (!do_consume) (void)s.fn.fetch(sequence, command, 1); // advance past blocking UI command even when peeking
            res = s.fn.fetch(sequence, command, do_consume);
         }
         return res;
      };
      if (r.phase == Phase::Seeking && r.request.kind == Kind::GotoShotEnd)
      {
         const Progress p = ReadProgress();
         if (p.event_id == r.launched_id && p.shot >= r.request.target && fetch_skip_save(0))
         {
            const uint32_t next = FirstWord(command);
            const bool event_end = next == kCommandEnd && SequenceDepth(sequence) <= 1u;
            if (event_end || next == CutsceneFocus::kCommandShot)
            {
               r.end_peeking_next = true;
               r.hold = true;
               StartSettle(s);
            }
         }
      }
      if (r.phase == Phase::Settling && !r.hold && fetch_skip_save(0)) // Only looks
      {
         const uint32_t next = FirstWord(command);
         const bool event_end = next == kCommandEnd && SequenceDepth(sequence) <= 1u;
         if (event_end || (next == CutsceneFocus::kCommandShot && (r.request.kind == Kind::GotoShot || r.request.kind == Kind::GotoShotEnd))) r.hold = true;
      }
      if (r.hold)
      {
         command[1] = command[0];
         return 0;
      }
      const uint8_t result = fetch_skip_save(consume);
      if (result && consume)
      {
         r.script_ran = true;
         if (FirstWord(command) == kCommandTitle) r.title_card = true;
      }
      return result;
   }

   // ------------------------------------------------------------------ Hooks

   inline void OnFrameHook(safetyhook::Context&)
   {
      const ActiveCallGuard guard;
      if (!hooks_ok.load(std::memory_order_acquire)) return;
      auto& s = Get();
      s.frame_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
      Frame(s, GetTickCount64());
   }

   inline uint8_t __fastcall OnFetchHook(void* sequence, uint32_t** command, uint8_t consume)
   {
      const ActiveCallGuard guard;
      auto& s = Get();
      return watch_script.load(std::memory_order_acquire) ? Fetch(s, sequence, command, consume) : s.fn.fetch(sequence, command, consume);
   }

   inline uint64_t __fastcall OnMarkHook(int event, uint8_t flag, int extra)
   {
      const ActiveCallGuard guard;
      if (launching.load(std::memory_order_seq_cst))
      {
         blocked_marks.fetch_add(1, std::memory_order_relaxed);
         return 0;
      }
      return Get().mark_hook.unsafe_fastcall<uint64_t>(event, flag, extra);
   }

   inline uint8_t __fastcall OnAchievementHook(void*, const char*)
   {
      blocked_achievements.fetch_add(1, std::memory_order_relaxed);
      return 0; // The only caller (0x7DFBC0) ignores it
   }

   inline int __fastcall OnSystemHook(void*)
   {
      blocked_system_writes.fetch_add(1, std::memory_order_relaxed);
      return 0;
   }

   inline void OnSaveHook(safetyhook::Context& ctx)
   {
      ctx.rax = 1;
      blocked_saves.fetch_add(1, std::memory_order_relaxed);
   }

   inline bool Matches(uintptr_t base, const Signature& signature)
   {
      uint8_t expected[64];
      size_t size = 0;
      const auto digit = [](char c) { return uint8_t(c <= '9' ? c - '0' : c - 'A' + 10); };
      for (const char* c = signature.bytes; c[0] && size < sizeof(expected); c += c[2] ? 3 : 2) expected[size++] = uint8_t(digit(c[0]) << 4 | digit(c[1]));
      return CutsceneFocus::Matches(reinterpret_cast<const uint8_t*>(base + signature.rva), expected, size);
   }

   template<typename Hook, typename Function>
   inline bool Create(Hook& hook, uintptr_t address, Function function)
   {
      auto result = Hook::create(reinterpret_cast<void*>(address), function, Hook::StartDisabled);
      if (!result) return false;
      hook = std::move(*result);
      return true;
   }

   // Present thread. The code of the game must be unpacked
   inline bool InstallAt(uintptr_t base)
   {
      auto& s = Get();
      s.base = base;
      std::string wrong;
      for (const Signature& signature : kSignatures)
         if (!Matches(base, signature)) wrong += std::string(wrong.empty() ? "" : ", ") + signature.name;
      if (!wrong.empty())
      {
         SetError("off, this isn't the game version we know: " + wrong);
         return false;
      }
      const auto at = [base](Address address) { return base + kSignatures[address].rva; };
      s.fn.push_event = reinterpret_cast<decltype(s.fn.push_event)>(at(PushEvent));
      s.fn.get_core = reinterpret_cast<decltype(s.fn.get_core)>(at(GetCore));
      s.fn.top_kind = reinterpret_cast<decltype(s.fn.top_kind)>(at(TopKind));
      s.fn.get_event_manager = reinterpret_cast<decltype(s.fn.get_event_manager)>(at(GetEventManager));
      s.fn.current_event = reinterpret_cast<decltype(s.fn.current_event)>(at(CurrentEvent));
      s.fn.is_active = reinterpret_cast<decltype(s.fn.is_active)>(at(IsActive));
      s.fn.end_current = reinterpret_cast<decltype(s.fn.end_current)>(at(EndCurrent));
      s.fn.pop_state = reinterpret_cast<decltype(s.fn.pop_state)>(at(PopState));
      s.fn.apply_sky = reinterpret_cast<decltype(s.fn.apply_sky)>(at(ApplySky));
      s.fn.ipu_set = reinterpret_cast<decltype(s.fn.ipu_set)>(at(IpuSet));
      bool ok = Create(s.fetch_hook, at(FetchCommand), OnFetchHook) && Create(s.frame_hook, at(FrameUpdate), OnFrameHook);
      if (ok)
      {
         s.fn.fetch = s.fetch_hook.original<decltype(s.fn.fetch)>();
         ok = s.fetch_hook.enable().has_value() && s.frame_hook.enable().has_value();
      }
      if (!ok)
      {
         s.frame_hook = {};
         s.fetch_hook = {};
         SetError("off, its hooks don't go in");
      }
      hooks_ok.store(ok, std::memory_order_release);
      return ok;
   }

   // Present thread. All of the guards or none: with only some of them, normal play would lose its saves for nothing
   inline bool Arm()
   {
      if (guards_ok.load(std::memory_order_acquire)) return true;
      if (!hooks_ok.load(std::memory_order_acquire)) return false;
      guards_armed.store(true, std::memory_order_release);
      auto& s = Get();
      const auto at = [&s](Address address) { return s.base + kSignatures[address].rva; };
      bool ok = true;
      for (const Address address : { MarkExecuted, Achievement, WriteSystem, SaveCheck }) ok = ok && Matches(s.base, kSignatures[address]);
      ok = ok && Create(s.mark_hook, at(MarkExecuted), OnMarkHook) && Create(s.achievement_hook, at(Achievement), OnAchievementHook) &&
           Create(s.system_hook, at(WriteSystem), OnSystemHook) && Create(s.save_hook, at(SaveCheck) + 5u, OnSaveHook);
      ok = ok && s.mark_hook.enable().has_value() && s.achievement_hook.enable().has_value() && s.system_hook.enable().has_value() && s.save_hook.enable().has_value();
      if (!ok)
      {
         s.mark_hook = {};
         s.achievement_hook = {};
         s.system_hook = {};
         s.save_hook = {};
         SetError("the guards of the save files don't go in, so no event is started");
         return false;
      }
      guards_ok.store(true, std::memory_order_release);
      reshade::log::message(reshade::log::level::warning, "Blue Reflection EventLauncher: saving and achievements are blocked until the game is closed");
      return true;
   }

   // ------------------------------------------------------------------ Any thread

   inline bool Post(const Request& request, std::string& error)
   {
      auto& s = Get();
      if (!hooks_ok.load(std::memory_order_acquire)) { error = "the event launcher isn't installed"; return false; }
      const std::lock_guard lock(s.mutex);
      // A stop is always possible
      if ((s.job == JobState::Posted || s.job == JobState::Running) && request.kind != Kind::Stop) { error = std::string("still busy with ") + KindName(s.request.kind); return false; }
      if (++s.token == 0) ++s.token;
      s.request = request;
      s.job = JobState::Posted;
      s.job_message.clear();
      s.last_error.clear();
      s.posted_ms = GetTickCount64();
      s.give_up_ms = s.posted_ms + uint64_t(request.timeout_sec * 1000.f) + 20000u;
      return true;
   }

   // True once the request is done
   inline bool Poll(bool& ok, std::string& message, uint64_t now = GetTickCount64())
   {
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      if (s.job == JobState::Done)
      {
         ok = s.job_ok;
         message = s.job_message;
      }
      else if (s.job == JobState::None)
      {
         ok = false;
         message = "no request";
      }
      else if ((s.job == JobState::Posted && now > s.posted_ms + 10000u) || now > s.give_up_ms)
      {
         ok = false;
         message = s.last_error = std::string("the game doesn't answer to ") + KindName(s.request.kind) + (s.job == JobState::Posted ? " (a loading screen?)" : "");
      }
      else return false;
      s.job = JobState::None;
      return true;
   }

   // These leave a request, "Poll" has the result. Only from the present thread, as the first one arms the guards
   inline bool Play(std::string_view id_or_name, int sky, bool debug_flag, bool hold, std::string& error)
   {
      if (!hooks_ok.load(std::memory_order_acquire)) { error = "the event launcher isn't installed"; return false; }
      Request q;
      q.kind = Kind::Play;
      q.id = ResolveEvent(id_or_name);
      q.sky = sky;
      q.debug_flag = debug_flag;
      q.hold = hold;
      if (q.id < 0) { error = "no such event: " + std::string(id_or_name); return false; }
      if (sky < -1 || sky >= kSkyCount) { error = std::format("sky is 0 to {} (time * 5 + weather)", kSkyCount - 1); return false; }
      if (!Arm()) { error = "the guards of the save files failed, nothing is started"; return false; }
      return Post(q, error);
   }

   inline bool Goto(Kind kind, int target, int settle, float timeout_sec, int freeze_pct, std::string& error)
   {
      if (target < 0) { error = "the target must be 0 or more"; return false; }
      Request q;
      q.kind = kind;
      q.target = target;
      q.settle = std::clamp(settle, 0, 3600);
      q.timeout_sec = std::isfinite(timeout_sec) ? std::clamp(timeout_sec, 1.f, 600.f) : 45.f;
      q.freeze_pct = std::clamp(freeze_pct, 0, kFullSpeed);
      return Post(q, error);
   }
   inline bool GotoShot(int target, std::string& error, int settle = 30, float timeout_sec = 45.f, int freeze_pct = 1) { return Goto(Kind::GotoShot, target, settle, timeout_sec, freeze_pct, error); }
   inline bool GotoLine(int target, std::string& error, int settle = 15, float timeout_sec = 45.f, int freeze_pct = 1) { return Goto(Kind::GotoLine, target, settle, timeout_sec, freeze_pct, error); }

   inline bool Stop(std::string& error, bool force = false)
   {
      Request q;
      q.kind = Kind::Stop;
      q.force = force;
      return Post(q, error);
   }

   // Both count from the next frame on, but not during a goto
   inline void SetSpeed(int percent) { wanted_speed.store(std::clamp(percent, 0, kMaxSpeed), std::memory_order_release); }
   inline void SetFreeze(bool hold, int freeze_pct = 0) { wanted_freeze.store(hold ? std::clamp(freeze_pct, 0, kFullSpeed) : kUnfreeze, std::memory_order_release); }

   inline std::string GetStatusJson()
   {
      auto& s = Get();
      Status t;
      std::string error;
      {
         const std::lock_guard lock(s.mutex);
         t = s.status;
         error = s.last_error;
      }
      for (char& c : error) if (c == '"' || c == '\\' || uint8_t(c) < 0x20u) c = '\'';
      static constexpr const char* phases[] = { "idle", "playing", "seeking", "seeking", "frozen", "stopping" };
      const bool failed = broken.load() || (installed.load() && !hooks_ok.load()) || (guards_armed.load() && !guards_ok.load());
      const auto flag = [](bool value) { return value ? "true" : "false"; };
      return std::format("{{\"hooks_ok\": {}, \"guards_armed\": {}, \"guards_ok\": {}, \"state\": \"{}\", \"top_state_kind\": {}, \"map_id\": {}, \"sky_index\": {}, "
                         "\"event_active\": {}, \"active_event_id\": {}, \"active_event_name\": \"{}\", \"launched_event_id\": {}, "
                         "\"sequence\": {}, \"shot\": {}, \"line\": {}, \"line_ready\": {}, \"line_count\": {}, \"speaker_id\": {}, \"title_card\": {}, "
                         "\"speed_pct\": {}, \"script_hold\": {}, \"blocked_marks\": {}, \"blocked_achievements\": {}, \"blocked_system_writes\": {}, \"blocked_saves\": {}, \"last_error\": \"{}\"}}",
         flag(hooks_ok.load()), flag(guards_armed.load()), flag(guards_ok.load()), failed ? "error" : phases[int(t.phase)], t.top_state_kind, t.map_id, t.sky_index,
         flag(t.event_active), t.active_event_id, EventName(t.active_event_id), t.launched_event_id,
         t.sequence, t.shot, t.line, flag(t.line_state >= 4), t.line_count, t.speaker, flag(t.title_card),
         t.speed_pct, flag(t.script_hold), blocked_marks.load(), blocked_achievements.load(), blocked_system_writes.load(), blocked_saves.load(), error);
   }

   // For DevIPC. False: not one of ours. "deferred": there is no answer yet, ask "Poll" every frame
   inline bool HandleCommand(const std::string& cmd, std::istringstream& args, bool& ok, std::string& msg, bool& deferred)
   {
      deferred = false;
      if (cmd != "play_event" && cmd != "event_goto" && cmd != "event_goto_end" && cmd != "event_goto_line" && cmd != "stop_event" && cmd != "event_speed" && cmd != "freeze_event" && cmd != "arm_event_launcher") return false;
      std::string first, word;
      int sky = -1, settle = -1, freeze = 1;
      float timeout = 45.f;
      bool debug_flag = false, hold = false, force = false, understood = true;
      const auto number = [&understood](const std::string& text) {
         char* end = nullptr;
         const float value = std::strtof(text.c_str(), &end);
         if (text.empty() || *end != 0 || !std::isfinite(value) || std::fabs(value) > 1e6f) { understood = false; return 0.f; }
         return value;
      };
      while (args >> word)
      {
         const size_t equals = word.find('=');
         if (equals == word.npos)
         {
            if (!first.empty()) understood = false;
            first = word;
            continue;
         }
         const std::string key = word.substr(0, equals);
         const float value = number(word.substr(equals + 1));
         if (key == "sky") sky = int(value);
         else if (key == "dbg") debug_flag = value != 0.f;
         else if (key == "hold") hold = value != 0.f;
         else if (key == "force") force = value != 0.f;
         else if (key == "settle") settle = int(value);
         else if (key == "timeout") timeout = value;
         else if (key == "freeze") freeze = int(value);
         else understood = false;
      }
      const auto usage = [&](const char* text) { ok = false; msg = std::string("usage: ") + text; return true; };
      if (cmd == "play_event")
      {
         if (!understood || first.empty()) return usage("play_event <name|id> [sky=0-19] [dbg=1] [hold=1]");
         ok = deferred = Play(first, sky, debug_flag, hold, msg);
      }
      else if (cmd == "event_goto" || cmd == "event_goto_end" || cmd == "event_goto_line")
      {
         const bool line = cmd == "event_goto_line";
         const bool shot_end = cmd == "event_goto_end";
         const float target = number(first);
         if (!understood) return usage("event_goto <shot> | event_goto_end <shot> | event_goto_line <line> [settle=presents] [timeout=seconds] [freeze=percent]");
         const Kind kind = line ? Kind::GotoLine : shot_end ? Kind::GotoShotEnd : Kind::GotoShot;
         const int def_settle = line ? 15 : shot_end ? 12 : 30;
         ok = deferred = Goto(kind, int(target), settle >= 0 ? settle : def_settle, timeout, freeze, msg);
      }
      else if (cmd == "stop_event")
      {
         if (!understood || !first.empty()) return usage("stop_event [force=1]");
         ok = deferred = Stop(msg, force);
      }
      else if (cmd == "arm_event_launcher")
      {
         ok = Arm();
         msg = ok ? "saving and achievements are blocked until the game is closed" : "the guards failed";
      }
      else
      {
         const float value = number(first);
         if (!understood || value < 0.f) return usage("event_speed <0-5 (times) or percent> | freeze_event <0|1> [freeze=percent]");
         ok = hooks_ok.load();
         msg = ok ? "set" : "the event launcher isn't installed";
         if (ok && cmd == "event_speed") SetSpeed(int(std::lround(value <= 5.f ? value * 100.f : value)));
         else if (ok) SetFreeze(value != 0.f, freeze);
      }
      return true;
   }

   // Once per present, before DevIPC
   inline void OnPresent()
   {
      auto& s = Get();
      s.presents.fetch_add(1, std::memory_order_relaxed);
      if (!installed.load(std::memory_order_acquire))
      {
         if (++s.present_count < 32) return; // Until SteamStub has unpacked the code
         // The names come from there. It waits for as many presents as we do, and may be called later in the same one
         if (const HMODULE exe = GetModuleHandleW(L"BLUE_REFLECTION.exe"))
         {
            if (!CutsceneFocus::installed.load(std::memory_order_acquire)) return;
            InstallAt(reinterpret_cast<uintptr_t>(exe));
         }
         installed.store(true, std::memory_order_release);
         return;
      }
      if (const int act = tap_action.exchange(0, std::memory_order_acq_rel); act != 0) VirtualPad::SetKeys(act == 1 ? "down" : "confirm", 6);
   }

   // The module goes away, so the guards have to go as well. When the whole game closes they stay to the very end
   inline void Shutdown(bool process_terminating = false)
   {
      if (process_terminating) return;
      auto& s = Get();
      hooks_ok.store(false, std::memory_order_release);
      watch_script.store(false, std::memory_order_release);
      QoLTools::dev_instant_dialogue.store(false, std::memory_order_release);
      if (QoLTools::external_speed_override.exchange(false)) WriteSpeed(s.base, kFullSpeed);
      if (s.frame_hook) (void)s.frame_hook.disable();
      if (s.fetch_hook) (void)s.fetch_hook.disable();
      if (s.save_hook) (void)s.save_hook.disable();
      if (s.mark_hook) (void)s.mark_hook.disable();
      if (s.achievement_hook) (void)s.achievement_hook.disable();
      if (s.system_hook) (void)s.system_hook.disable();
      const uint64_t deadline = GetTickCount64() + 50u;
      while (active_calls.load(std::memory_order_acquire) != 0u && GetTickCount64() < deadline) Sleep(0);
      s.frame_hook = {};
      s.fetch_hook = {};
      s.save_hook = {};
      s.mark_hook = {};
      s.achievement_hook = {};
      s.system_hook = {};
      guards_ok.store(false, std::memory_order_release);
   }
}

#endif // DEVELOPMENT
