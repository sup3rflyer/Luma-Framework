#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <Windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <safetyhook.hpp>

// A "LUMA" tab in the game's own Settings menu, next to the original page ("GAME"), with a diamond shaped switch above both.
//
// Two threads take part, and they only share atomics and a small ring of events:
// - The game's thread, in two hooks of the menu. It asks the game for buttons (which also gives us the game's own key hints), plays sounds, and hides the
//   original rows while our tab is open. It never touches ImGui, D3D11 or the settings.
// - The thread that presents, in ReShade's "OSD" callback. It draws, and it changes and saves the settings, as "DrawImGuiSettings()" in "main.cpp" does.
// There is no mutex in here at all.
//
// The menu stays the original's if a signature doesn't match, if nothing draws the overlay, or if the original rows can't be found.
//
// All sizes are those of the game's 1920x1080 layout.
namespace NativeSettingsUI
{
   enum class Tab : int { Game = 0, Luma = 1 };

   // What only "main.cpp" can reach. Everything is optional: the rows that need a missing one are left out. Called on the thread that presents
   struct Callbacks
   {
      bool (*buffer_upgrades)() = nullptr; // Without it: on
      bool (*dxr_ready)(const DeviceData&) = nullptr; // The device and all pipelines
      const char* (*sr_problem)(const DeviceData&) = nullptr; // Why there is no DLAA and no upscaling at the moment, or null
      // Super Resolution. The numbers are "SR::UserType". "set_sr" also saves it
      int (*get_sr)(const DeviceData&) = nullptr;
      bool (*sr_available)(const DeviceData&, int) = nullptr;
      void (*set_sr)(DeviceData&, int) = nullptr;
      // Also saves it. The last one is whether to turn on HDR in Windows too
      void (*set_display_mode)(DeviceData&, DisplayModeType, bool) = nullptr;
   };
   inline Callbacks callbacks;

   // ---------------------------------------------------------------------------------------------------------------------------------------------------------
   // The game
   // ---------------------------------------------------------------------------------------------------------------------------------------------------------

   constexpr uint32_t rva_main_loop = 0x74CEB0;
   constexpr uint32_t rva_update = 0x74CA70;
   constexpr uint32_t rva_change_state = 0x750DC0;
   constexpr uint32_t rva_is_animating = 0x752C10;
   constexpr uint32_t rva_pad_query = 0x54ADF0;
   constexpr uint32_t rva_dir_query = 0x54AEA0;
   constexpr uint32_t rva_play_se = 0x546110;
   constexpr uint32_t rva_set_visible = 0xD6CAA0;
   constexpr uint32_t rva_find_pane = 0xBB2400;

   inline constexpr uint8_t bytes_main_loop[] = { 0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x81, 0xEC, 0x98, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x84, 0x24, 0xA0, 0x00, 0x00, 0x00, 0x48, 0x8B };
   inline constexpr uint8_t bytes_update[] = { 0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x28, 0xF3, 0x0F, 0x10, 0x4C, 0x24, 0x38, 0x48, 0x8B, 0x44, 0x24, 0x30, 0x48, 0x8B, 0x48, 0x08, 0xE8 };
   inline constexpr uint8_t bytes_change_state[] = { 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x38, 0x8B, 0x44, 0x24, 0x48, 0x89, 0x44, 0x24, 0x20, 0xC6, 0x44, 0x24, 0x24, 0x00, 0x48, 0x8B, 0x44, 0x24, 0x40, 0x48, 0x83, 0xC0, 0x40, 0x48, 0x8B, 0xC8, 0xE8 };
   inline constexpr uint8_t bytes_is_animating[] = { 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x48, 0x48, 0x8B, 0x44, 0x24, 0x50, 0x0F, 0xB6, 0x80, 0x80, 0x00, 0x00, 0x00, 0x85, 0xC0, 0x74 };
   inline constexpr uint8_t bytes_pad_query[] = { 0x44, 0x88, 0x4C, 0x24, 0x20, 0x44, 0x89, 0x44, 0x24, 0x18, 0x89, 0x54, 0x24, 0x10, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x28 };
   inline constexpr uint8_t bytes_dir_query[] = { 0x44, 0x89, 0x44, 0x24, 0x18, 0x89, 0x54, 0x24, 0x10, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x38, 0x8B, 0x4C, 0x24, 0x50 };
   inline constexpr uint8_t bytes_play_se[] = { 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x58, 0x83, 0x7C, 0x24, 0x60, 0xFF, 0x7F, 0x06, 0x8B, 0x44, 0x24, 0x60, 0xEB };
   inline constexpr uint8_t bytes_set_visible[] = { 0x84, 0xD2, 0x75, 0x08, 0x83, 0x89, 0xEC, 0x00, 0x00, 0x00, 0x40, 0xC3, 0x83, 0xA1, 0xEC, 0x00, 0x00, 0x00, 0xBF, 0xC3 };
   inline constexpr uint8_t bytes_find_pane[] = { 0x48, 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x54, 0x24, 0x38, 0x48, 0x8B, 0x44, 0x24, 0x30, 0x48, 0x8B, 0x08 };

   struct Signature
   {
      const char* name;
      uint32_t rva;
      const uint8_t* bytes;
      size_t size;
   };
   inline constexpr Signature signatures[] = {
      { "Option::MainLoop", rva_main_loop, bytes_main_loop, sizeof(bytes_main_loop) },
      { "Option::Update", rva_update, bytes_update, sizeof(bytes_update) },
      { "ChangeState", rva_change_state, bytes_change_state, sizeof(bytes_change_state) },
      { "OptionWindow::IsAnimating", rva_is_animating, bytes_is_animating, sizeof(bytes_is_animating) },
      { "PadQuery", rva_pad_query, bytes_pad_query, sizeof(bytes_pad_query) },
      { "DirQuery", rva_dir_query, bytes_dir_query, sizeof(bytes_dir_query) },
      { "PlaySE", rva_play_se, bytes_play_se, sizeof(bytes_play_se) },
      { "SetVisible", rva_set_visible, bytes_set_visible, sizeof(bytes_set_visible) },
      { "FindPane", rva_find_pane, bytes_find_pane, sizeof(bytes_find_pane) },
   };

   constexpr size_t option_state_machine = 0x08;
   constexpr size_t option_window = 0x6E0;
   constexpr size_t option_initialised = 0x72D;
   constexpr size_t state_machine_id = 0x88;
   constexpr size_t window_layout = 0x68;
   constexpr int state_main_loop = 0;
   constexpr int state_closing = 1;

   constexpr int se_confirm = 0x100;
   constexpr int se_cancel = 0x101;
   constexpr int se_invalid = 0x102;
   constexpr int se_cursor = 0x105;

   // Texts of the game, for its own row of key hints at the bottom
   constexpr int text_switch_tab = 0x40000A;
   constexpr int text_reset = 0x40007D;
   constexpr int text_confirm = 0x450004;
   constexpr int text_return = 0x450005;
   constexpr int text_select = 0x450007;
   constexpr int text_adjust = 0x450008;
   constexpr int text_none = -1;

   enum Button : int { button_confirm = 1, button_cancel = 2, button_reset = 3, button_lb = 4, button_lt = 5, button_rb = 7, button_rt = 8 };
   enum Direction : int { direction_up = 0, direction_down = 1, direction_right = 2, direction_left = 3 };
   enum QueryType : int { query_held = 0, query_pressed = 1 };

   inline uint64_t SteadyMilliseconds()
   {
      return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
   }
   inline bool IsLeftMouseButtonDown() { return (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0; }

   struct GameApi
   {
      void(__fastcall* change_state)(void*, int) = nullptr;
      bool(__fastcall* is_animating)(void*) = nullptr;
      bool(__fastcall* pad_query)(int, int, int, bool) = nullptr;
      bool(__fastcall* dir_query)(int, int, int) = nullptr;
      void(__fastcall* play_se)(int) = nullptr;
      void(__fastcall* set_visible)(void*, bool) = nullptr;
      void*(__fastcall* find_pane)(void*, const char*) = nullptr;
      // These two are only here so that tests can replace them
      uint64_t (*now_ms)() = &SteadyMilliseconds;
      bool (*is_mouse_down)() = &IsLeftMouseButtonDown;
   };

   enum class Event : uint8_t { Up, Down, Left, Right, LeftFast, RightFast, Confirm, Reset, PreviousCategory, NextCategory };

   // One thread writes, one reads. Events are dropped if nobody reads them
   class EventRing
   {
   public:
      bool Push(Event event)
      {
         const uint32_t head = write.load(std::memory_order_relaxed);
         if (head - read.load(std::memory_order_acquire) >= size) return false;
         events[head % size] = event;
         write.store(head + 1, std::memory_order_release);
         return true;
      }
      bool Pop(Event& event)
      {
         const uint32_t tail = read.load(std::memory_order_relaxed);
         if (tail == write.load(std::memory_order_acquire)) return false;
         event = events[tail % size];
         read.store(tail + 1, std::memory_order_release);
         return true;
      }

   private:
      static constexpr uint32_t size = 32;
      std::array<Event, size> events = {};
      std::atomic<uint32_t> write = 0;
      std::atomic<uint32_t> read = 0;
   };

   constexpr uint64_t repeat_delay_ms = 350;
   constexpr uint64_t repeat_interval_ms = 80;
   constexpr uint64_t repeat_fast_after_ms = 1400; // Then sliders take larger steps
   constexpr uint64_t heartbeat_ms = 100;
   constexpr uint64_t toggle_debounce_ms = 150; // One key press can arrive through the game and through the overlay
   constexpr uint64_t overlay_fresh_ms = 500;
   constexpr uint64_t overlay_lost_ms = 1500;
   constexpr uint64_t session_gap_ms = 1000;

   struct State
   {
      GameApi api;
      SafetyHookInline main_loop_hook;
      SafetyHookInline update_hook;
      std::atomic<bool> installed = false;
      std::atomic<bool> stopping = false;
      std::atomic<int> active_calls = 0;
      bool install_attempted = false; // Only the thread that presents
      uint32_t presents = 0;

      // Shared by both threads
      std::atomic<int> tab = int(Tab::Game);
      std::atomic<uint32_t> session = 0; // Goes up each time the menu opens
      std::atomic<uint64_t> main_loop_ms = 0;
      std::atomic<uint64_t> update_ms = 0;
      std::atomic<uint64_t> overlay_ms = 0;
      std::atomic<int> state_id = -1;
      std::atomic<bool> animating = true;
      std::atomic<bool> toggle_request = false; // Mouse or Tab key
      std::atomic<int> pending_se = -1;
      std::atomic<void*> hidden_pane = nullptr; // The original rows, while they are hidden. Only valid as long as "update_ms" is recent
      EventRing events;

      // Only the game's thread
      void* option = nullptr;
      void* window = nullptr;
      bool seen_initialised = false;
      bool pane_found = false;
      uint64_t last_toggle_ms = 0;
      std::array<uint64_t, 4> held_since = {}; // By direction, 0 = not held
      std::array<uint64_t, 4> next_repeat = {};
      bool trigger_held[2] = { true, true };
   };
   // Never destroyed: the hooks can still be called while the process ends
   inline State& Get()
   {
      static State& state = *new State();
      return state;
   }

   struct ActiveCallGuard
   {
      ActiveCallGuard() { Get().active_calls.fetch_add(1, std::memory_order_acq_rel); }
      ~ActiveCallGuard() { Get().active_calls.fetch_sub(1, std::memory_order_acq_rel); }
      ActiveCallGuard(const ActiveCallGuard&) = delete;
      ActiveCallGuard& operator=(const ActiveCallGuard&) = delete;
   };

   inline Tab GetActiveTab() { return Tab(Get().tab.load(std::memory_order_acquire)); }

   // The page itself, not the short moments of opening and closing, and not what the original page opens on top. For the hotkeys that would do something else at the same time
   inline bool IsSettingsOpen()
   {
      const State& state = Get();
      if (!state.installed.load(std::memory_order_acquire)) return false;
      const uint64_t last = state.main_loop_ms.load(std::memory_order_acquire);
      const uint64_t now = state.api.now_ms();
      return last != 0 && now - (std::min)(now, last) < heartbeat_ms && state.state_id.load(std::memory_order_acquire) == state_main_loop;
   }

   template <typename T>
   inline T& Field(void* object, size_t offset) { return *reinterpret_cast<T*>(static_cast<uint8_t*>(object) + offset); }

   inline void ResetHeldButtons(State& state)
   {
      state.held_since = {};
      state.next_repeat = {};
      state.trigger_held[0] = state.trigger_held[1] = true; // They have to be let go first
   }

   inline void BeginSession(State& state, void* option, void* window)
   {
      state.option = option;
      state.window = window;
      state.seen_initialised = false;
      state.pane_found = false;
      state.last_toggle_ms = 0;
      ResetHeldButtons(state);
      state.toggle_request.store(false, std::memory_order_relaxed);
      state.pending_se.store(-1, std::memory_order_relaxed);
      state.hidden_pane.store(nullptr, std::memory_order_release); // Belonged to the last window
      state.tab.store(int(Tab::Game), std::memory_order_release);
      state.session.fetch_add(1, std::memory_order_acq_rel);
   }

   // The heap likes to hand out the same address again, so that alone doesn't tell one menu from the next
   inline void TrackSession(State& state, void* option, void* window, uint64_t now)
   {
      const bool initialised = option && Field<uint8_t>(option, option_initialised) != 0;
      const uint64_t last = (std::max)(state.update_ms.load(std::memory_order_relaxed), state.main_loop_ms.load(std::memory_order_relaxed));
      const bool gap = last == 0 || (now > last && now - last > session_gap_ms);
      if (option != state.option || window != state.window || gap || (state.seen_initialised && !initialised)) BeginSession(state, option, window);
      if (initialised) state.seen_initialised = true;
   }

   // Pressed, or held long enough. "Fast" after a while
   inline bool PollDirection(State& state, Direction direction, int text, uint64_t now, bool& fast)
   {
      fast = false;
      uint64_t& since = state.held_since[size_t(direction)];
      uint64_t& next = state.next_repeat[size_t(direction)];
      if (state.api.dir_query(direction, query_pressed, text))
      {
         since = now;
         next = now + repeat_delay_ms;
         return true;
      }
      if (since == 0) return false; // Held since before the tab was opened
      if (!state.api.dir_query(direction, query_held, text_none))
      {
         since = 0;
         return false;
      }
      if (now < next) return false;
      next = now + repeat_interval_ms;
      fast = now - since >= repeat_fast_after_ms;
      return true;
   }

   inline bool PollTrigger(State& state, size_t index, Button button)
   {
      const bool held = state.api.pad_query(button, query_held, text_none, true);
      const bool pressed = held && !state.trigger_held[index];
      state.trigger_held[index] = held;
      return pressed;
   }

   // In place of the original's input. False = the original has to run
   inline bool RunMenu(State& state, void* option, uint64_t now)
   {
      void* const state_machine = Field<void*>(option, option_state_machine);
      void* const window = Field<void*>(option, option_window);
      const bool animating = !window || state.api.is_animating(window) || Field<uint8_t>(option, option_initialised) == 0;
      state.state_id.store(state_machine ? Field<int>(state_machine, state_machine_id) : -1, std::memory_order_release);
      state.animating.store(animating, std::memory_order_release);
      state.main_loop_ms.store(now, std::memory_order_release);
      if (animating || !state_machine)
      {
         ResetHeldButtons(state);
         return false;
      }

      if (const int se = state.pending_se.exchange(-1, std::memory_order_acq_rel); se >= 0) state.api.play_se(se);

      // Nobody should end up on a page that isn't drawn
      const uint64_t drawn = state.overlay_ms.load(std::memory_order_acquire);
      const uint64_t since_drawn = drawn == 0 ? UINT64_MAX : now - (std::min)(now, drawn);
      if (GetActiveTab() == Tab::Luma && (since_drawn > overlay_lost_ms || !state.pane_found)) state.tab.store(int(Tab::Game), std::memory_order_release);
      if (GetActiveTab() == Tab::Game && (since_drawn > overlay_fresh_ms || !state.pane_found)) return false;

      // Both on every frame, as the game shows key hints for what was asked for
      const bool lb = state.api.pad_query(button_lb, query_pressed, text_switch_tab, true);
      const bool rb = state.api.pad_query(button_rb, query_pressed, text_switch_tab, true);
      const bool requested = state.toggle_request.exchange(false, std::memory_order_acq_rel);
      if ((lb || rb || requested) && (state.last_toggle_ms == 0 || now - state.last_toggle_ms >= toggle_debounce_ms))
      {
         state.last_toggle_ms = now;
         ResetHeldButtons(state);
         state.tab.store(int(GetActiveTab() == Tab::Game ? Tab::Luma : Tab::Game), std::memory_order_release);
         state.api.play_se(se_cursor);
         return true;
      }
      if (GetActiveTab() == Tab::Game) return false;

      if (state.api.pad_query(button_cancel, query_pressed, text_return, true))
      {
         state.api.play_se(se_cancel);
         state.api.change_state(state_machine, state_closing); // What the original does
         return true;
      }

      bool fast = false;
      if (PollDirection(state, direction_up, text_select, now, fast)) state.events.Push(Event::Up);
      if (PollDirection(state, direction_down, text_select, now, fast)) state.events.Push(Event::Down);
      if (PollDirection(state, direction_right, text_adjust, now, fast)) state.events.Push(fast ? Event::RightFast : Event::Right);
      if (PollDirection(state, direction_left, text_adjust, now, fast)) state.events.Push(fast ? Event::LeftFast : Event::Left);
      // The mouse goes through the overlay. It would count twice if the game took its left button for this as well
      if (state.api.pad_query(button_confirm, query_pressed, text_confirm, true) && !state.api.is_mouse_down()) state.events.Push(Event::Confirm);
      if (state.api.pad_query(button_reset, query_pressed, text_reset, true)) state.events.Push(Event::Reset);
      if (PollTrigger(state, 0, button_lt)) state.events.Push(Event::PreviousCategory);
      if (PollTrigger(state, 1, button_rt)) state.events.Push(Event::NextCategory);
      return true;
   }

   inline int __fastcall HookedMainLoop(void* option, float dt)
   {
      const ActiveCallGuard guard;
      State& state = Get();
      if (option && !state.stopping.load(std::memory_order_acquire))
      {
         const uint64_t now = state.api.now_ms();
         TrackSession(state, option, Field<void*>(option, option_window), now);
         if (RunMenu(state, option, now)) return 0;
      }
      return state.main_loop_hook.unsafe_fastcall<int>(option, dt); // The other one holds a lock of SafetyHook's during the call
   }

   // Hides or shows the original rows. Only shows what we have hidden, in case the game hides them for its own reasons
   inline void UpdateRows(State& state, void* window)
   {
      void* const layout = window ? Field<void*>(window, window_layout) : nullptr;
      void* const pane = layout && *static_cast<void**>(layout) ? state.api.find_pane(layout, "Root_config_all") : nullptr;
      state.pane_found = pane != nullptr;
      if (!pane)
      {
         state.hidden_pane.store(nullptr, std::memory_order_release);
         return;
      }
      if (GetActiveTab() == Tab::Luma)
      {
         state.api.set_visible(pane, false);
         state.hidden_pane.store(pane, std::memory_order_release);
      }
      else if (state.hidden_pane.exchange(nullptr, std::memory_order_acq_rel) == pane)
      {
         state.api.set_visible(pane, true);
      }
   }

   inline bool __fastcall HookedUpdate(void* option, float dt)
   {
      const ActiveCallGuard guard;
      State& state = Get();
      const bool result = state.update_hook.unsafe_fastcall<bool>(option, dt);
      if (option && !state.stopping.load(std::memory_order_acquire))
      {
         const uint64_t now = state.api.now_ms();
         void* const window = Field<void*>(option, option_window);
         TrackSession(state, option, window, now);
         void* const state_machine = Field<void*>(option, option_state_machine);
         state.state_id.store(state_machine ? Field<int>(state_machine, state_machine_id) : -1, std::memory_order_release);
         state.update_ms.store(now, std::memory_order_release);
         UpdateRows(state, window);
      }
      return result;
   }

   // The name of the first function that isn't what we expect, or null
   inline const char* FindMismatch(const uint8_t* base)
   {
      for (const Signature& signature : signatures)
      {
         if (!CameraTools::VerifyReadableBytes(base + signature.rva, signature.bytes, signature.size)) return signature.name;
      }
      return nullptr;
   }

   inline bool InstallAt(uint8_t* base)
   {
      State& state = Get();
      if (state.installed.load(std::memory_order_acquire)) return true;
      if (!base || FindMismatch(base)) return false;

      state.api.change_state = reinterpret_cast<decltype(state.api.change_state)>(base + rva_change_state);
      state.api.is_animating = reinterpret_cast<decltype(state.api.is_animating)>(base + rva_is_animating);
      state.api.pad_query = reinterpret_cast<decltype(state.api.pad_query)>(base + rva_pad_query);
      state.api.dir_query = reinterpret_cast<decltype(state.api.dir_query)>(base + rva_dir_query);
      state.api.play_se = reinterpret_cast<decltype(state.api.play_se)>(base + rva_play_se);
      state.api.set_visible = reinterpret_cast<decltype(state.api.set_visible)>(base + rva_set_visible);
      state.api.find_pane = reinterpret_cast<decltype(state.api.find_pane)>(base + rva_find_pane);

      state.stopping.store(false, std::memory_order_release);
      // Both trampolines have to be in place before the first call
      state.main_loop_hook = safetyhook::create_inline(base + rva_main_loop, reinterpret_cast<void*>(&HookedMainLoop), safetyhook::InlineHook::StartDisabled);
      state.update_hook = safetyhook::create_inline(base + rva_update, reinterpret_cast<void*>(&HookedUpdate), safetyhook::InlineHook::StartDisabled);
      if (!state.main_loop_hook || !state.update_hook || !state.update_hook.enable() || !state.main_loop_hook.enable())
      {
         if (state.main_loop_hook) (void)state.main_loop_hook.disable();
         if (state.update_hook) (void)state.update_hook.disable();
         state.main_loop_hook = {};
         state.update_hook = {};
         return false;
      }
      state.installed.store(true, std::memory_order_release);
      return true;
   }

   // Tries once. The game's code is unpacked when it starts, so not before the first frames
   inline void TryInstall()
   {
      State& state = Get();
      if (state.install_attempted || ++state.presents < 32) return;
      state.install_attempted = true;
      uint8_t* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(L"BLUE_REFLECTION.exe"));
      if (!base) return; // A test program
      if (InstallAt(base))
      {
         reshade::log::message(reshade::log::level::info, "Blue Reflection: the Settings menu has a LUMA tab");
         return;
      }
      const char* const mismatch = FindMismatch(base);
      char message[160];
      snprintf(message, sizeof(message), "Blue Reflection: no LUMA tab in the Settings menu (%s%s)", mismatch ? "unknown code: " : "hooking failed", mismatch ? mismatch : "");
      reshade::log::message(reshade::log::level::warning, message);
   }

   inline void OnPresent() { TryInstall(); }

   // ---------------------------------------------------------------------------------------------------------------------------------------------------------
   // The settings: the same ones as in "main.cpp" and the modules, under the same names
   // ---------------------------------------------------------------------------------------------------------------------------------------------------------

   enum class Kind : uint8_t { Toggle, Choice, Slider };

   struct Setting
   {
      Kind kind = Kind::Toggle;
      const char* key = nullptr; // Null = not saved
      const char* label = "";
      const char* text = "";

      // Toggle
      bool* flag = nullptr;
      bool default_flag = true;

      // Slider
      float* number = nullptr;
      float default_number = 0.f;
      float minimum = 0.f;
      float maximum = 1.f;
      float step = 0.05f;
      float fast_step = 0.f; // 0 = five steps
      const char* format = "%.2f";
      float (*get_default)(const DeviceData&) = nullptr; // In place of "default_number"
      float (*to_config)(const DeviceData&, float) = nullptr;
      float (*sanitize)(float) = nullptr;
      const char* zero_text = nullptr; // Shown for 0

      // Choice. "set_choice" applies it, and saves it if there is no "key"
      std::array<const char*, 6> options = {};
      int option_count = 0;
      bool selector = false; // "< value >" instead of a box for each option
      int (*get_choice)(const DeviceData&) = nullptr;
      void (*set_choice)(DeviceData&, int, bool reset) = nullptr;
      int (*default_choice)(const DeviceData&) = nullptr;
      bool (*option_available)(const DeviceData&, int) = nullptr;
      const char* (*option_text)(const DeviceData&, int) = nullptr;
      const char* (*describe)(const DeviceData&) = nullptr; // In place of "text"
      std::string (*describe_option)(const DeviceData&, int) = nullptr; // The same for a Choice, about the option that is shown
      bool confirm = false; // A Choice that is slow or changes the whole picture: left and right only show the options, and "Confirm" applies one

      // All
      bool (*present)() = nullptr; // Whether there is such a row
      const char* (*unavailable)(const DeviceData&) = nullptr; // Why it can't be changed, or null
      const char* (*note)(const DeviceData&) = nullptr; // Shown before the text
      void (*changed)(DeviceData&) = nullptr;
      bool without_upgrades = false; // Also works without "buffer_upgrades"
      bool only_reset_if_available = false;
      bool only_save_changes = false; // A reset doesn't save it if it is at the default already
   };

   struct Category
   {
      const char* name;
      std::vector<Setting> settings;
   };

   inline bool IsHDR() { return cb_luma_global_settings.DisplayMode == DisplayModeType::HDR; }
   inline bool IsDXRReady(const DeviceData& device_data) { return callbacks.dxr_ready && callbacks.dxr_ready(device_data); }
   inline bool IsDXRGIOn(const DeviceData& device_data) { return DXRPasses::rt_gi && IsDXRReady(device_data); }

   inline const char* NeedsHDR(const DeviceData&) { return IsHDR() ? nullptr : "Only in HDR."; }
   inline const char* NeedsCameraHook(const DeviceData&) { return CameraTools::cam_hook_ok.load(std::memory_order_relaxed) ? nullptr : "The camera hook is inactive."; }
   inline const char* DXRNote(const DeviceData& device_data)
   {
      if (DXRPasses::init_failed.load(std::memory_order_relaxed)) return "Unavailable on this system, so this has no effect.";
      return DXRPasses::AnyEnabled() && !IsDXRReady(device_data) ? "Starts with the next 3D scene." : nullptr;
   }
   inline const char* FrameGenerationProblem(const DeviceData& device_data)
   {
      if (!FrameGeneration::IsBackendAvailable(FrameGeneration::UserBackend::Auto)) return "Doesn't work on this system.";
      return callbacks.sr_problem ? callbacks.sr_problem(device_data) : nullptr;
   }
   inline const char* FrameGenerationNote(const DeviceData&)
   {
      if (!FrameGeneration::IsActive()) return nullptr;
      const int refresh_rate = FrameGeneration::refresh_rate;
      const bool slow_display = refresh_rate > 1 && refresh_rate < FrameGeneration::recommended_refresh_rate; // 0 and 1 mean unknown
      const bool late = FrameGeneration::late_share >= 0.1f;
      if (!slow_display && !late) return nullptr;
      static thread_local std::string text;
      if (slow_display && !late)
      {
         text = std::format("On this {} Hz display, the game itself now runs at {} fps.", refresh_rate, FrameGeneration::GetNeededFps());
         return text.c_str();
      }
      text = std::format("The game doesn't reach {} fps, so motion is uneven. A faster Upscale Mode helps.", FrameGeneration::GetNeededFps());
      return text.c_str();
   }
   inline const char* PresentModeNote(const DeviceData&) { return FrameGeneration::IsActive() ? "Not used while Frame Generation is on." : nullptr; }
   inline void GlobalSettingsChanged(DeviceData& device_data) { device_data.cb_luma_global_settings_dirty = true; }
   inline void PacingChanged(DeviceData&) { FramePacing::Get().next_frame_qpc = 0; }
   inline float SanitizeFpsLimit(float value) // As in "FramePacing::DrawImGuiSettings()"
   {
      if (value < 15.f) return 0.f;
      return value < 30.f ? 30.f : std::round(value);
   }

   inline Setting MakeToggle(const char* key, const char* label, const char* text, bool* flag, bool default_flag, const char* (*unavailable)(const DeviceData&) = nullptr)
   {
      Setting setting;
      setting.kind = Kind::Toggle;
      setting.key = key;
      setting.label = label;
      setting.text = text;
      setting.flag = flag;
      setting.default_flag = default_flag;
      setting.unavailable = unavailable;
      return setting;
   }

   inline Setting MakeSlider(const char* key, const char* label, const char* text, float* number, float default_number, float minimum, float maximum, float step, const char* format = "%.2f", const char* (*unavailable)(const DeviceData&) = nullptr)
   {
      Setting setting;
      setting.kind = Kind::Slider;
      setting.key = key;
      setting.label = label;
      setting.text = text;
      setting.number = number;
      setting.default_number = default_number;
      setting.minimum = minimum;
      setting.maximum = maximum;
      setting.step = step;
      setting.format = format;
      setting.unavailable = unavailable;
      return setting;
   }

   constexpr size_t category_count = 3;
   using Categories = std::array<Category, category_count>;

   inline Categories MakeCategories()
   {
      Categories categories;

      {
         Category& c = categories[0];
         c.name = "Graphics";
         {
            Setting s;
            s.kind = Kind::Choice;
            s.label = "Super Resolution";
            s.describe_option = [](const DeviceData& d, int i) -> std::string { // Short enough for a note above
               if (i == 0) return "No Super Resolution, only the game's own FXAA.";
               const std::string common = "For DLAA and upscaling. ";
               if (!callbacks.sr_available(d, i)) return common + "This one doesn't work on this system.";
               switch (i)
               {
               case 1: return common + "Takes the best one for this graphics card.";
               case 2: return common + "Only on NVIDIA RTX graphics cards.";
               case 3: return common + "Works on nearly every graphics card.";
               // The driver compiles its shaders when it first runs (30 seconds on an RTX 5090) and keeps them for the next start
               case 4: return common + "Cleaner than FSR 3. The first use can pause the game for about 30 seconds.";
               default: return common + "Intel XeSS (Intel Arc XMX or any Shader Model 6.4+ graphics card).";
               }
            };
            s.options = { "None", "Auto", "DLSS", "FSR 3", "FSR 4", "XeSS" };
            s.option_count = 6;
            s.selector = true;
            s.present = [] { return callbacks.get_sr && callbacks.sr_available && callbacks.set_sr; };
            s.get_choice = [](const DeviceData& d) { return callbacks.get_sr(d); };
            s.set_choice = [](DeviceData& d, int i, bool) { callbacks.set_sr(d, i); };
            s.default_choice = [](const DeviceData&) { return 1; };
            s.option_available = [](const DeviceData& d, int i) { return callbacks.sr_available(d, i); };
            s.confirm = true;
            s.without_upgrades = true;
            s.only_save_changes = true;
            c.settings.push_back(s);
         }
         {
            Setting s;
            s.kind = Kind::Choice;
            s.key = "UpscaleMode";
            s.label = "Upscale Mode";
            static_assert(RenderScale::ModeCount <= std::tuple_size_v<decltype(s.options)>);
            for (const char* const name : RenderScale::names) s.options[size_t(s.option_count++)] = name;
            s.selector = true;
            s.present = [] { return callbacks.get_sr != nullptr; };
            s.get_choice = [](const DeviceData&) { return RenderScale::chosen; };
            s.set_choice = [](DeviceData&, int i, bool) { RenderScale::chosen = i; };
            s.default_choice = [](const DeviceData&) { return int(RenderScale::Native); };
            s.describe_option = [](const DeviceData& d, int i) -> std::string {
               if (i <= RenderScale::Native) return "Full resolution with native anti-aliasing. The best picture, and the highest GPU cost.";
               const auto [width, height] = RenderScale::GetSize(uint32_t(d.output_resolution.x), uint32_t(d.output_resolution.y), i);
               return std::format("Draws the 3D scene at {} x {} and upscales to the output resolution.", width, height);
            };
            s.unavailable = [](const DeviceData& d) -> const char* {
               return callbacks.sr_problem ? callbacks.sr_problem(d) : nullptr;
            };
            s.note = [](const DeviceData&) -> const char* {
               if (RenderScale::chosen != RenderScale::Native && RenderScale::failed) return "Unavailable with this version of the game, it stays at native resolution.";
               return RenderScale::chosen != RenderScale::active.load(std::memory_order_relaxed) ? "Takes effect after restarting the game." : nullptr;
            };
            s.confirm = true;
            c.settings.push_back(s);
         }
         {
            Setting s;
            s.kind = Kind::Choice;
            s.key = "FrameGeneration";
            s.label = "Frame Generation";
            static_assert(int(FrameGeneration::UserBackend::Count) <= std::tuple_size_v<decltype(s.options)>);
            for (const char* const name : FrameGeneration::user_backend_names) s.options[size_t(s.option_count++)] = name;
            s.selector = true;
            s.get_choice = [](const DeviceData&) { return std::clamp(FrameGeneration::chosen, 0, int(FrameGeneration::UserBackend::Count) - 1); };
            s.set_choice = [](DeviceData&, int i, bool) { FrameGeneration::chosen = std::clamp(i, 0, int(FrameGeneration::UserBackend::Count) - 1); };
            s.default_choice = [](const DeviceData&) { return int(FrameGeneration::UserBackend::Off); };
            s.option_available = [](const DeviceData&, int i) { return FrameGeneration::IsBackendAvailable(FrameGeneration::UserBackend(i)); };
            s.unavailable = &FrameGenerationProblem;
            s.note = &FrameGenerationNote;
            s.describe_option = [](const DeviceData&, int i) -> std::string {
               const auto ub = FrameGeneration::UserBackend(i);
               if (ub == FrameGeneration::UserBackend::Off) return "Shows a calculated picture between every two frames for smoother motion. Best with 100 Hz or more. Input reacts slightly later.";
               if (!FrameGeneration::IsBackendAvailable(ub))
               {
                  if (ub == FrameGeneration::UserBackend::DLSS) return FrameGeneration::dlssg_unavailable_reason;
                  if (ub == FrameGeneration::UserBackend::XeSS) return FrameGeneration::xess_unavailable_reason;
                  return "This backend isn't available on this system.";
               }
               switch (ub)
               {
               case FrameGeneration::UserBackend::Auto:
                  return std::format("Picks the best backend for this graphics card ({}).", FrameGeneration::GetBackendShortName(FrameGeneration::ResolveBackend(int(FrameGeneration::UserBackend::Auto))));
               case FrameGeneration::UserBackend::DLSS:
                  return "NVIDIA DLSS Frame Generation (RTX 40/50 series with Hardware-accelerated GPU Scheduling).";
               case FrameGeneration::UserBackend::FSR:
                  return "AMD FidelityFX Frame Generation (FSR 4 ML on RDNA 4, FSR 3.1 on other GPUs). Works on every graphics card.";
               case FrameGeneration::UserBackend::XeSS:
                  return "Intel XeSS Frame Generation (Intel Arc XMX or any Shader Model 6.4+ graphics card).";
               default: return "";
               }
            };
            s.confirm = true;
            c.settings.push_back(s);
         }
         c.settings.push_back(MakeToggle("DXRReflections", "Ray Traced Reflections", "Hardware ray-traced reflections on floors, glass, and water. High GPU cost.", &DXRPasses::rt_reflections, true));
         c.settings.back().note = &DXRNote;
         c.settings.push_back(MakeToggle("DXRGI", "Ray Traced GI & AO", "Hardware ray-traced global illumination and ambient occlusion for natural indirect lighting. High GPU cost.", &DXRPasses::rt_gi, true));
         c.settings.back().note = &DXRNote;
         c.settings.push_back(MakeToggle("VolumetricFog", "Volumetric Fog", "Smooth atmospheric haze and 3D volumetric sunbeams through windows, pillars, and trees.", &VolumetricFog::enabled, true));
         c.settings.push_back(MakeToggle("VfxLights", "VFX & World Lights", "Spells, battle effects, portals, and glowing surfaces dynamically illuminate nearby floors and characters.", &VfxLights::enabled, true));
         c.settings.push_back(MakeToggle("QoLDrawDistance", "Extended Draw Distance", "Increases NPC, prop, and effect visibility distance outdoors. Moderate GPU/CPU cost.", &QoLTools::extended_draw_distance, true));
      }

      {
         Category& c = categories[1];
         c.name = "Display & HDR";
         {
            Setting s;
            s.kind = Kind::Choice;
            s.label = "Display Mode";
            s.text = "HDR also turns on HDR in Windows. Reference White defaults to your Windows SDR brightness slider.";
            s.options = { "SDR", "HDR" };
            s.option_count = 2;
            s.present = [] { return callbacks.set_display_mode != nullptr; };
            s.get_choice = [](const DeviceData&) { return cb_luma_global_settings.DisplayMode == DisplayModeType::SDR ? 0 : IsHDR() ? 1 : -1; };
            s.set_choice = [](DeviceData& d, int i, bool reset) { callbacks.set_display_mode(d, i == 0 ? DisplayModeType::SDR : DisplayModeType::HDR, !reset); };
            s.changed = &GlobalSettingsChanged;
            s.default_choice = [](const DeviceData&) { return hdr_enabled_display ? 1 : 0; };
            s.unavailable = [](const DeviceData&) -> const char* { return hdr_supported_display ? nullptr : "The display doesn't support HDR."; };
            s.confirm = true;
            s.without_upgrades = true;
            s.only_reset_if_available = true;
            s.only_save_changes = true;
            c.settings.push_back(s);
         }
         {
            Setting s;
            s.kind = Kind::Choice;
            s.key = "WindowDisplayMode";
            s.label = "Window Mode";
            s.text = "Switches between Borderless Fullscreen and standard centered Windowed mode.";
            s.options = { "Borderless Fullscreen", "Windowed" };
            s.option_count = 2;
            s.selector = true;
            s.get_choice = [](const DeviceData&) { return int(WindowFix::mode); };
            s.set_choice = [](DeviceData&, int i, bool) {
               WindowFix::mode_from_config = true;
               WindowFix::ApplyDisplayMode(WindowFix::DisplayMode(i), true);
            };
            s.default_choice = [](const DeviceData&) { return int(WindowFix::ReadWantedFullscreen() ? WindowFix::DisplayMode::Borderless : WindowFix::DisplayMode::Windowed); };
            s.confirm = true;
            s.without_upgrades = true;
            s.only_save_changes = true;
            c.settings.push_back(s);
         }
         {
            Setting s;
            s.kind = Kind::Choice;
            s.key = "FramePacingPresentMode";
            s.label = "Present Mode";
            s.options = { "VSync", "VRR / Unlocked", "Original" };
            s.option_count = 3;
            s.selector = true;
            s.get_choice = [](const DeviceData&) { return int(FramePacing::present_mode); };
            s.set_choice = [](DeviceData&, int i, bool) { FramePacing::present_mode = FramePacing::PresentMode(i); };
            s.changed = &PacingChanged;
            s.note = &PresentModeNote;
            s.default_choice = [](const DeviceData&) { return int(FramePacing::PresentMode::LowLatencyVSync); };
            s.describe = [](const DeviceData&) -> const char* {
               switch (FramePacing::present_mode)
               {
               case FramePacing::PresentMode::LowLatencyVSync: return "Synchronizes frames to your display with low input latency. Recommended for fixed-refresh displays.";
               case FramePacing::PresentMode::VrrTearingPaced: return "Disables VSync with tearing support and an optional FPS limit. Best for G-Sync / FreeSync displays.";
               default: return "Uses the game's original presentation mode untouched.";
               }
            };
            s.without_upgrades = true;
            c.settings.push_back(s);
         }
         c.settings.push_back(MakeSlider("FramePacingFpsLimit", "FPS Limit", "Frame rate cap used in VRR / Unlocked mode (0 = No Limit, 30..240 FPS).", &FramePacing::fps_limit, 60.f, 0.f, 240.f, 1.f, "%.0f FPS", [](const DeviceData&) -> const char* { return FramePacing::present_mode == FramePacing::PresentMode::VrrTearingPaced ? nullptr : "Needs Present Mode set to \"VRR / Unlocked\"."; }));
         c.settings.back().note = &PresentModeNote;
         c.settings.back().sanitize = &SanitizeFpsLimit;
         c.settings.back().changed = &PacingChanged;
         c.settings.back().zero_text = "No Limit";
         c.settings.back().without_upgrades = true;
         c.settings.push_back(MakeSlider("ScenePeakWhite", "HDR Peak Brightness", "The brightest nits value your display can emit (default 1000 nits).", &cb_luma_global_settings.ScenePeakWhite, 1000.f, 400.f, 10000.f, 10.f, "%.0f", &NeedsHDR));
         c.settings.back().fast_step = 100.f;
         c.settings.back().get_default = [](const DeviceData&) { return float(default_peak_white); };
         c.settings.back().to_config = [](const DeviceData&, float value) { return value == default_peak_white ? 0.f : value; };
         c.settings.back().changed = &GlobalSettingsChanged;
         c.settings.back().without_upgrades = true;
         c.settings.back().only_reset_if_available = true;
         c.settings.push_back(MakeSlider("ScenePaperWhite", "HDR Reference White", "Overall scene and UI brightness in nits. Defaults to your Windows SDR brightness slider without modifying Windows. (UI can be adjusted separately in the ReShade/Luma overlay.)", &cb_luma_global_settings.ScenePaperWhite, 203.f, srgb_white_level, 500.f, 1.f, "%.0f", &NeedsHDR));
         c.settings.back().get_default = [](const DeviceData&) { return float(default_paper_white); };
         c.settings.back().to_config = [](const DeviceData&, float value) { return value == default_paper_white ? 0.f : value; };
         c.settings.back().note = [](const DeviceData&) -> const char* { return IsHDR() && cb_luma_global_settings.ScenePaperWhite > cb_luma_global_settings.ScenePeakWhite ? "This is above the peak brightness, the image will look bad." : nullptr; };
         c.settings.back().changed = [](DeviceData& device_data) {
            float saved_ui = 0.f;
            if (!reshade::get_config_value(nullptr, NAME, "UIPaperWhite", saved_ui) || saved_ui <= 0.f)
               cb_luma_global_settings.UIPaperWhite = cb_luma_global_settings.ScenePaperWhite;
            device_data.cb_luma_global_settings_dirty = true;
         };
         c.settings.back().without_upgrades = true;
         c.settings.back().only_reset_if_available = true;
      }

      {
         Category& c = categories[2];
         c.name = "Gameplay & Controls";
         constexpr auto needs_sprint = [](const DeviceData&) -> const char* { return QoLTools::sprint_enabled ? nullptr : "Needs Sprint."; };
         {
            Setting s;
            s.kind = Kind::Choice;
            s.key = "ControllerPromptLayout";
            s.label = "Controller Prompts";
            s.text = "Button icons shown throughout the UI. Changes immediately.";
            s.options = { "Auto", ControllerPrompts::family_names[0], ControllerPrompts::family_names[1], ControllerPrompts::family_names[2] };
            s.option_count = 4;
            s.selector = true;
            s.get_choice = [](const DeviceData&) { return int(ControllerPrompts::mode); };
            s.set_choice = [](DeviceData&, int i, bool) { ControllerPrompts::mode = ControllerPrompts::LayoutMode(i); };
            s.default_choice = [](const DeviceData&) { return int(ControllerPrompts::LayoutMode::Auto); };
            s.option_text = [](const DeviceData&, int i) -> const char* {
               static constexpr const char* automatic[] = { "Auto (Xbox)", "Auto (PlayStation)", "Auto (Switch)" };
               return i == 0 ? automatic[size_t(std::clamp(ControllerPrompts::detected_family.load(std::memory_order_relaxed), 1, 3)) - 1] : nullptr;
            };
            s.without_upgrades = true;
            c.settings.push_back(s);
         }
         c.settings.push_back(MakeToggle("QoLSprint", "Sprint", "Hold Shift to sprint across School and The Common.", &QoLTools::sprint_enabled, true));
         c.settings.back().describe = [](const DeviceData&) -> const char* {
            if (!QoLTools::last_input_is_gamepad.load(std::memory_order_relaxed)) return "Hold Shift to sprint across School and The Common.";
            switch (ControllerPrompts::GetActiveFamily())
            {
            case 2: return "Hold R2 (or tap L3) to sprint across School and The Common.";
            case 3: return "Hold ZR (or tap L3) to sprint across School and The Common.";
            default: return "Hold RT (or tap L3) to sprint across School and The Common.";
            }
         };
         c.settings.push_back(MakeSlider("QoLSprintSpeed", "Sprint Speed", "How much faster than running a sprint is.", &QoLTools::sprint_multiplier, 1.45f, 1.f, 4.f, 0.05f, "%.2fx", needs_sprint));
         c.settings.push_back(MakeToggle("QoLCutsceneAutoplay", "Cutscene Autoplay", "Automatically advances dialogue after text and voice finish (F7). Pauses on choices.", &QoLTools::cutscene_autoplay, false));
         c.settings.back().describe = [](const DeviceData&) -> const char* {
            if (!QoLTools::last_input_is_gamepad.load(std::memory_order_relaxed)) return "Automatically advances dialogue after text and voice finish (F7). Pauses on choices.";
            switch (ControllerPrompts::GetActiveFamily())
            {
            case 2: return "Automatically advances dialogue after text and voice finish (R1). Pauses on choices.";
            case 3: return "Automatically advances dialogue after text and voice finish (R). Pauses on choices.";
            default: return "Automatically advances dialogue after text and voice finish (RB). Pauses on choices.";
            }
         };
         c.settings.push_back(MakeToggle("QoLBattleSpeed", "Faster Battles", "Speeds up combat only (F6 to toggle).", &QoLTools::battle_speed_enabled, false));
         c.settings.back().describe = [](const DeviceData&) -> const char* {
            if (!QoLTools::last_input_is_gamepad.load(std::memory_order_relaxed)) return "Speeds up combat only (F6 to toggle).";
            switch (ControllerPrompts::GetActiveFamily())
            {
            case 2: return "Speeds up combat only (R1 to toggle, or hold R2).";
            case 3: return "Speeds up combat only (R to toggle, or hold ZR).";
            default: return "Speeds up combat only (RB to toggle, or hold RT).";
            }
         };
         c.settings.push_back(MakeToggle("CameraSmoothFollow", "Smoother Camera", "Smooths gameplay camera movement with gentle acceleration and deceleration.", &CameraTools::smooth_follow, true));
      }
      return categories;
   }

   inline const Categories& GetCategories()
   {
      static const Categories& categories = *new Categories(MakeCategories());
      return categories;
   }

   inline bool HasUpgrades() { return !callbacks.buffer_upgrades || callbacks.buffer_upgrades(); }

   inline const char* GetUnavailableReason(const Setting& setting, const DeviceData& device_data)
   {
      if (!setting.without_upgrades && !HasUpgrades()) return "Luma's upgrades are turned off.";
      return setting.unavailable ? setting.unavailable(device_data) : nullptr;
   }

   inline float GetDefault(const Setting& setting, const DeviceData& device_data) { return setting.get_default ? setting.get_default(device_data) : setting.default_number; }

   // To the same (global) config as "main.cpp"
   inline void Save(const Setting& setting, const DeviceData& device_data)
   {
      if (!setting.key) return;
      constexpr reshade::api::effect_runtime* runtime = nullptr;
      switch (setting.kind)
      {
      case Kind::Toggle: reshade::set_config_value(runtime, NAME, setting.key, *setting.flag); break;
      case Kind::Slider: reshade::set_config_value(runtime, NAME, setting.key, setting.to_config ? setting.to_config(device_data, *setting.number) : *setting.number); break;
      case Kind::Choice: reshade::set_config_value(runtime, NAME, setting.key, setting.get_choice(device_data)); break;
      }
   }

   // These change the value, apply and save it. False = nothing changed
   inline bool SetFlag(const Setting& setting, DeviceData& device_data, bool value)
   {
      if (*setting.flag == value) return false;
      *setting.flag = value;
      if (setting.changed) setting.changed(device_data);
      Save(setting, device_data);
      return true;
   }
   inline bool SetNumber(const Setting& setting, DeviceData& device_data, float value)
   {
      if (!std::isfinite(value)) return false;
      value = std::clamp(value, setting.minimum, setting.maximum);
      if (setting.sanitize) value = setting.sanitize(value);
      if (*setting.number == value) return false;
      *setting.number = value;
      if (setting.changed) setting.changed(device_data);
      Save(setting, device_data);
      return true;
   }
   inline bool SetChoice(const Setting& setting, DeviceData& device_data, int value, bool reset = false)
   {
      if (value < 0 || value >= setting.option_count || setting.get_choice(device_data) == value) return false;
      if (setting.option_available && !setting.option_available(device_data, value)) return false;
      setting.set_choice(device_data, value, reset);
      if (setting.changed) setting.changed(device_data);
      Save(setting, device_data);
      return true;
   }

   // The closest multiple of the step. Values in between (from the config, or a default) move to the next one
   inline float SnapNumber(const Setting& setting, float value)
   {
      const float steps = std::round((value - setting.minimum) / setting.step);
      return std::clamp(setting.minimum + steps * setting.step, setting.minimum, setting.maximum);
   }
   inline float StepNumber(const Setting& setting, float value, int direction, bool fast)
   {
      if (setting.sanitize == &SanitizeFpsLimit) // Nothing between 0 and 30
      {
         if (direction > 0 && value < 30.f) return 30.f;
         if (direction < 0 && value <= 30.f) return 0.f;
      }
      const float step = !fast ? setting.step : setting.fast_step > 0.f ? setting.fast_step : setting.step * 5.f;
      const float position = (value - setting.minimum) / step;
      constexpr float tolerance = 1e-3f;
      const float next = direction > 0 ? std::floor(position + tolerance) + 1.f : std::ceil(position - tolerance) - 1.f;
      const float result = std::clamp(setting.minimum + next * step, setting.minimum, setting.maximum);
      if (setting.sanitize == &SanitizeFpsLimit && direction < 0 && result < 30.f) return 30.f;
      return SnapNumber(setting, result);
   }

   // The next option that is available, or the same one
   inline int StepChoice(const Setting& setting, const DeviceData& device_data, int current, int direction)
   {
      int choice = current >= 0 ? current : direction > 0 ? setting.option_count - 1 : 0;
      for (int i = 0; i < setting.option_count; i++)
      {
         choice = (choice + direction + setting.option_count) % setting.option_count;
         if (!setting.option_available || setting.option_available(device_data, choice)) return choice;
      }
      return current;
   }

   // Left and right
   inline bool Adjust(const Setting& setting, DeviceData& device_data, int direction, bool fast)
   {
      switch (setting.kind)
      {
      case Kind::Toggle: return SetFlag(setting, device_data, !*setting.flag);
      case Kind::Slider: return SetNumber(setting, device_data, StepNumber(setting, *setting.number, direction, fast));
      case Kind::Choice: return SetChoice(setting, device_data, StepChoice(setting, device_data, setting.get_choice(device_data), direction));
      }
      return false;
   }

   // Also saves it if it already is the default: some hotkeys change settings without saving them
   inline void ResetSetting(const Setting& setting, DeviceData& device_data)
   {
      if (setting.present && !setting.present()) return;
      if (!setting.without_upgrades && !HasUpgrades()) return;
      if (setting.only_reset_if_available && GetUnavailableReason(setting, device_data)) return;
      bool changed = false;
      switch (setting.kind)
      {
      case Kind::Toggle: changed = SetFlag(setting, device_data, setting.default_flag); break;
      case Kind::Slider: changed = SetNumber(setting, device_data, GetDefault(setting, device_data)); break;
      case Kind::Choice: changed = SetChoice(setting, device_data, setting.default_choice(device_data), true); break;
      }
      if (!changed && !setting.only_save_changes) Save(setting, device_data);
   }

   inline void ResetCategory(const Category& category, DeviceData& device_data)
   {
      for (const Setting& setting : category.settings) ResetSetting(setting, device_data);
   }

   // ---------------------------------------------------------------------------------------------------------------------------------------------------------
   // Fonts and icons
   // ---------------------------------------------------------------------------------------------------------------------------------------------------------

   enum class Face : size_t { Label, Value, Number, Text, Tab, Count };

   struct Glyph
   {
      float x = 0.f, y = 0.f; // From the pen, which is on the baseline, to the top left corner
      float width = 0.f, height = 0.f;
      float u0 = 0.f, v0 = 0.f, u1 = 0.f, v1 = 0.f;
      float advance = 0.f;
   };

   constexpr char first_glyph = ' ';
   constexpr char last_glyph = '~';
   constexpr size_t glyph_count = size_t(last_glyph - first_glyph) + 1;

   struct FaceInfo
   {
      std::array<const wchar_t*, 4> names; // The first one that is installed
      int weight;
      float cap_height; // In the 1080p layout
   };
   // The game's own is a light gothic, with a bolder one for values
   inline constexpr std::array<FaceInfo, size_t(Face::Count)> face_infos = { {
      { { L"Segoe UI Semilight", L"Segoe UI Light", L"Bahnschrift Light", L"Arial" }, FW_NORMAL, 21.f },
      { { L"Segoe UI Semibold", L"Segoe UI", L"Bahnschrift SemiBold", L"Arial" }, FW_SEMIBOLD, 21.f },
      { { L"Segoe UI Semibold", L"Segoe UI", L"Bahnschrift SemiBold", L"Arial" }, FW_SEMIBOLD, 24.f },
      { { L"Segoe UI", L"Bahnschrift", L"Arial", L"Tahoma" }, FW_NORMAL, 15.f },
      { { L"Segoe UI Semibold", L"Segoe UI", L"Bahnschrift SemiBold", L"Arial" }, FW_SEMIBOLD, 19.f },
   } };

   // One texture with all letters at exactly the size they are drawn at. Made in steps, one face per frame, as all of it at once would be a visible hitch at 4K
   struct FontAtlas
   {
      Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
      float scale = 0.f; // Pixels per unit of the layout
      std::array<std::array<Glyph, glyph_count>, size_t(Face::Count)> glyphs = {}; // In pixels

      struct Bitmap
      {
         uint32_t width = 0, height = 0;
         std::vector<uint8_t> alpha;
      };

      static constexpr uint32_t width = 2048;
      static constexpr uint32_t padding = 2;
      size_t faces_done = 0;
      bool finished = false; // Or failed, which leaves "view" empty
      std::vector<Bitmap> bitmaps = std::vector<Bitmap>(size_t(Face::Count) * glyph_count);
      uint32_t x = padding, y = padding, row_height = 0;

      static HFONT CreateFace(HDC dc, const FaceInfo& info, int em)
      {
         for (const wchar_t* const name : info.names)
         {
            const HFONT font = CreateFontW(-em, 0, 0, 0, info.weight, FALSE, FALSE, FALSE, ANSI_CHARSET, OUT_TT_ONLY_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, name);
            if (!font) continue;
            const HGDIOBJ previous = SelectObject(dc, font);
            wchar_t selected[LF_FACESIZE] = {};
            GetTextFaceW(dc, LF_FACESIZE, selected);
            SelectObject(dc, previous);
            if (_wcsicmp(selected, name) == 0) return font;
            DeleteObject(font);
         }
         return nullptr;
      }

      bool RasterizeFace(HDC dc, size_t face)
      {
         constexpr MAT2 identity = { { 0, 1 }, { 0, 0 }, { 0, 0 }, { 0, 1 } };
         constexpr int reference_em = 2048; // Large enough for exact proportions
         const HFONT reference = CreateFace(dc, face_infos[face], reference_em);
         if (!reference) return false;
         const HGDIOBJ previous = SelectObject(dc, reference);
         GLYPHMETRICS metrics = {};
         std::array<float, glyph_count> advances = {};
         float cap_height = 0.f;
         if (GetGlyphOutlineW(dc, L'H', GGO_METRICS, &metrics, 0, nullptr, &identity) != GDI_ERROR) cap_height = float(metrics.gmBlackBoxY);
         std::array<INT, glyph_count> widths = {};
         bool success = GetCharWidth32W(dc, UINT(first_glyph), UINT(last_glyph), widths.data()) != FALSE;
         for (size_t i = 0; i < glyph_count; i++) advances[i] = float(widths[i]) / float(reference_em);
         SelectObject(dc, previous);
         DeleteObject(reference);
         if (!success || cap_height <= 0.f) return false;

         const int em = (std::max)(int(std::lround(face_infos[face].cap_height * scale * float(reference_em) / cap_height)), 6);
         const HFONT font = CreateFace(dc, face_infos[face], em);
         if (!font) return false;
         std::vector<uint8_t> buffer;
         SelectObject(dc, font);
         for (size_t i = 0; i < glyph_count && success; i++)
         {
            Glyph& glyph = glyphs[face][i];
            glyph = {};
            glyph.advance = advances[i] * float(em);
            const UINT character = UINT(first_glyph) + UINT(i);
            constexpr UINT format = GGO_GRAY8_BITMAP | GGO_UNHINTED;
            metrics = {};
            if (character == L' ') continue;
            buffer.resize(size_t(em) * 2 * (size_t(em) * 2 + 4)); // More than enough for one letter, as asking for the size takes as long as drawing it
            const DWORD size = GetGlyphOutlineW(dc, character, format, &metrics, DWORD(buffer.size()), buffer.data(), &identity);
            if (size == GDI_ERROR || size == 0 || size > buffer.size()) { success = false; break; }

            Bitmap& bitmap = bitmaps[face * glyph_count + i];
            const uint32_t pitch = (metrics.gmBlackBoxX + 3u) & ~3u;
            bitmap.width = metrics.gmBlackBoxX;
            bitmap.height = (std::min)(uint32_t(metrics.gmBlackBoxY), uint32_t(size) / pitch);
            if (bitmap.width + padding * 2 > width) { success = false; break; }
            bitmap.alpha.resize(size_t(bitmap.width) * bitmap.height);
            for (uint32_t row = 0; row < bitmap.height; row++)
               for (uint32_t column = 0; column < bitmap.width; column++)
                  bitmap.alpha[size_t(row) * bitmap.width + column] = uint8_t((std::min)(uint32_t(buffer[size_t(row) * pitch + column]) * 255u / 64u, 255u)); // 65 levels

            if (x + bitmap.width + padding > width)
            {
               x = padding;
               y += row_height + padding;
               row_height = 0;
            }
            glyph.x = float(metrics.gmptGlyphOrigin.x);
            glyph.y = -float(metrics.gmptGlyphOrigin.y);
            glyph.width = float(bitmap.width);
            glyph.height = float(bitmap.height);
            glyph.u0 = float(x); // Pixels until the height is known
            glyph.v0 = float(y);
            x += bitmap.width + padding;
            row_height = (std::max)(row_height, bitmap.height);
         }
         SelectObject(dc, previous);
         DeleteObject(font);
         return success;
      }

      bool Upload(ID3D11Device* device)
      {
         const uint32_t height = y + row_height + padding;
         if (height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) return false;
         std::vector<uint32_t> pixels(size_t(width) * height, 0x00FFFFFFu);
         for (size_t face = 0; face < size_t(Face::Count); face++)
         {
            for (size_t i = 0; i < glyph_count; i++)
            {
               Glyph& glyph = glyphs[face][i];
               const Bitmap& bitmap = bitmaps[face * glyph_count + i];
               const size_t left = size_t(glyph.u0), top = size_t(glyph.v0);
               for (uint32_t row = 0; row < bitmap.height; row++)
                  for (uint32_t column = 0; column < bitmap.width; column++)
                     pixels[(top + row) * width + left + column] |= uint32_t(bitmap.alpha[size_t(row) * bitmap.width + column]) << 24;
               glyph.u1 = (glyph.u0 + glyph.width) / float(width);
               glyph.v1 = (glyph.v0 + glyph.height) / float(height);
               glyph.u0 /= float(width);
               glyph.v0 /= float(height);
            }
         }
         const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 1, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_IMMUTABLE);
         const D3D11_SUBRESOURCE_DATA data = { pixels.data(), width * 4, 0 };
         Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
         return SUCCEEDED(device->CreateTexture2D(&desc, &data, &texture)) && SUCCEEDED(device->CreateShaderResourceView(texture.Get(), nullptr, &view));
      }

      void Step(ID3D11Device* device)
      {
         if (finished) return;
         const HDC dc = CreateCompatibleDC(nullptr);
         const bool success = dc && RasterizeFace(dc, faces_done);
         if (dc) DeleteDC(dc);
         if (success && ++faces_done < size_t(Face::Count)) return;
         if (success) (void)Upload(device);
         bitmaps = {};
         finished = true;
      }
   };

   enum class Badge : size_t { LB, RB, LT, RT, Count };

   // Only the thread that presents
   struct Resources
   {
      ID3D11Device* device = nullptr; // Only to compare
      std::unique_ptr<FontAtlas> font;
      std::unique_ptr<FontAtlas> next_font; // In the making
      float wanted_scale = 0.f; // Has to stay the same for a moment before the letters are drawn again, as while a window is resized
      uint64_t wanted_since = 0;
      int icon_family = 0;
      std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, size_t(Badge::Count)> icons;
   };
   inline Resources& GetResources()
   {
      static Resources& resources = *new Resources();
      return resources;
   }

   inline void ReleaseResources()
   {
      Resources& resources = GetResources();
      resources.font.reset();
      resources.next_font.reset();
      for (auto& icon : resources.icons) icon.Reset();
      resources.device = nullptr;
      resources.icon_family = 0;
      resources.wanted_scale = 0.f;
   }

   // Null = any device
   inline void OnDestroyDevice(ID3D11Device* device)
   {
      if (!device || GetResources().device == device) ReleaseResources();
   }

   inline Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> MakeIcon(ID3D11Device* device, int family, std::string_view name)
   {
      Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
      const ControllerPrompts::Packs* const packs = ControllerPrompts::packs.load(std::memory_order_acquire);
      const size_t slot = size_t(std::find(ControllerPrompts::icon_names.begin(), ControllerPrompts::icon_names.end(), name) - ControllerPrompts::icon_names.begin());
      if (!packs || family < 1 || family > int(ControllerPrompts::family_count) || slot >= ControllerPrompts::icon_count) return view;
      const std::vector<uint8_t>& pixels = (*packs)[size_t(family) - 1][slot].pixels;
      D3D11_SUBRESOURCE_DATA data[ControllerPrompts::pack_mips] = {};
      size_t offset = 0;
      for (UINT mip = 0; mip < ControllerPrompts::pack_mips; mip++)
      {
         const UINT size = ControllerPrompts::pack_size >> mip;
         data[mip] = { pixels.data() + offset, size * 4, 0 };
         offset += size_t(size) * size * 4;
      }
      if (pixels.size() < offset) return view;
      const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_B8G8R8A8_UNORM, ControllerPrompts::pack_size, ControllerPrompts::pack_size, 1, ControllerPrompts::pack_mips, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_IMMUTABLE);
      Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
      if (SUCCEEDED(device->CreateTexture2D(&desc, data, &texture))) (void)device->CreateShaderResourceView(texture.Get(), nullptr, &view);
      return view;
   }

   inline void EnsureResources(ID3D11Device* device, float scale, uint64_t now)
   {
      Resources& resources = GetResources();
      if (resources.device != device) ReleaseResources();
      if (!device) return;
      resources.device = device;

      if (resources.wanted_scale != scale)
      {
         resources.wanted_scale = scale;
         resources.wanted_since = now;
      }
      const bool outdated = !resources.font || (std::abs(resources.font->scale - scale) > scale * 0.002f && now - resources.wanted_since >= 250);
      if (outdated && (!resources.next_font || resources.next_font->scale != scale))
      {
         resources.next_font = std::make_unique<FontAtlas>();
         resources.next_font->scale = scale;
      }
      if (resources.next_font)
      {
         resources.next_font->Step(device);
         if (resources.next_font->finished) resources.font = std::move(resources.next_font); // Not tried again if it failed: ImGui's font is used then
      }

      const int family = ControllerPrompts::packs.load(std::memory_order_acquire) ? std::clamp(ControllerPrompts::GetActiveFamily(), 1, int(ControllerPrompts::family_count)) : 0;
      if (resources.icon_family != family)
      {
         resources.icon_family = family;
         constexpr std::string_view names[] = { "pad_l1", "pad_r1", "pad_l2", "pad_r2" };
         for (size_t i = 0; i < size_t(Badge::Count); i++) resources.icons[i] = MakeIcon(device, family, names[i]);
      }
   }

   // ---------------------------------------------------------------------------------------------------------------------------------------------------------
   // Drawing
   // ---------------------------------------------------------------------------------------------------------------------------------------------------------

   // RRGGBBAA, as in the game's layout
   constexpr uint32_t color_selected_value = 0x1961CEFF;
   constexpr uint32_t color_selected_label = 0x6B656BFF;
   constexpr uint32_t color_slider_fill = 0x88C9FFFF;
   constexpr uint32_t color_slider_track = 0x535353FF;
   constexpr uint32_t color_white = 0xFFFFFFFF;
   constexpr uint32_t color_check = 0x424542FF;
   constexpr uint32_t color_text = 0x0C0C0CFF;
   constexpr uint32_t color_disabled = 0x0C0C0C68;
   constexpr uint32_t color_disabled_selected = 0xFFFFFF90;
   constexpr uint32_t color_plate = 0x525552FF;
   constexpr uint32_t color_border = 0x8C96ADFF;
   constexpr uint32_t color_tab_text = 0x4A4D4AFF;
   constexpr uint32_t color_track_line = 0x424542FF;

   // ReShade draws its overlay at its own brightness in HDR, which is usually higher than that of the game's menus
   inline float GetBrightness(DisplayModeType display_mode, float paper_white, float overlay_white)
   {
      if (display_mode == DisplayModeType::SDR) return 1.f;
      if (!(paper_white > 0.f)) paper_white = 116.f;
      if (!(overlay_white > 0.f)) overlay_white = 203.f;
      return std::clamp(std::pow(paper_white / overlay_white, 1.f / 2.2f), 0.35f, 1.f);
   }

   enum class Align { Left, Center, Right };

   struct Painter
   {
      ImDrawList* draw = nullptr;
      const FontAtlas* font = nullptr;
      float scale = 1.f;
      float origin_x = 0.f, origin_y = 0.f;
      float brightness = 1.f;
      float alpha = 1.f;

      ImVec2 Point(float x, float y) const { return ImVec2(origin_x + x * scale, origin_y + y * scale); }
      ImVec2 Pixel(float x, float y) const { return ImVec2(std::round(origin_x + x * scale), std::round(origin_y + y * scale)); }
      ImU32 Color(uint32_t color, float opacity = 1.f) const
      {
         const auto channel = [&](uint32_t shift) { return ImU32(std::lround(float((color >> shift) & 0xFF) * brightness)); };
         return IM_COL32(channel(24), channel(16), channel(8), ImU32(std::lround(float(color & 0xFF) * std::clamp(alpha * opacity, 0.f, 1.f))));
      }

      void Quad(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3, uint32_t color, float opacity = 1.f) const
      {
         const ImVec2 points[] = { Point(x0, y0), Point(x1, y1), Point(x2, y2), Point(x3, y3) };
         draw->AddConvexPolyFilled(points, 4, Color(color, opacity));
      }
      void Rect(float x0, float y0, float x1, float y1, uint32_t color, float opacity = 1.f) const { draw->AddRectFilled(Pixel(x0, y0), Pixel(x1, y1), Color(color, opacity)); }

      const Glyph* FindGlyph(Face face, char character) const
      {
         if (character < first_glyph || character > last_glyph) character = '?';
         return &font->glyphs[size_t(face)][size_t(character - first_glyph)];
      }
      bool HasFont() const { return font && font->view; }
      static float FallbackSize(Face face) { return face_infos[size_t(face)].cap_height / 0.7f; }

      // In units of the layout, without tracking
      float Measure(Face face, std::string_view text) const
      {
         if (text.empty()) return 0.f;
         if (!HasFont())
         {
            const float size = ImGui::GetFontSize();
            return size > 0.f ? ImGui::CalcTextSize(text.data(), text.data() + text.size()).x * FallbackSize(face) / size : 0.f;
         }
         float width = 0.f;
         for (const char character : text) width += FindGlyph(face, character)->advance;
         return width / font->scale;
      }

      // "y" is the middle of the capital letters. Too long texts first lose their tracking, and then get smaller. Returns the left end
      float Text(Face face, float x, float y, Align align, std::string_view text, uint32_t color, float tracking = 0.f, float max_width = 0.f, float size = 1.f, float opacity = 1.f) const
      {
         if (text.empty()) return x;
         const float gaps = float(text.size() - 1);
         const float natural = Measure(face, text);
         if (max_width > 0.f && natural * size + tracking * gaps > max_width)
         {
            tracking = gaps > 0.f ? std::clamp((max_width - natural * size) / gaps, 0.f, tracking) : 0.f;
            if (natural * size > max_width) size = (std::max)(max_width / natural, 0.5f);
         }
         const float width = natural * size + tracking * gaps;
         const float left = align == Align::Left ? x : align == Align::Right ? x - width : x - width * 0.5f;
         const float baseline = y + face_infos[size_t(face)].cap_height * size * 0.5f;
         const ImU32 col = Color(color, opacity);
         if (!HasFont())
         {
            const float height = FallbackSize(face) * size;
            draw->AddText(ImGui::GetFont(), height * scale, Pixel(left, baseline - height * 0.86f), col, text.data(), text.data() + text.size());
            return left;
         }

         const float glyph_scale = scale / font->scale * size;
         const bool exact = std::abs(glyph_scale - 1.f) < 0.002f; // Then all pixels are drawn as they are
         ImVec2 pen = Point(left, baseline);
         pen.y = std::round(pen.y);
         const ImTextureRef texture(ImTextureID(reinterpret_cast<uintptr_t>(font->view.Get())));
         draw->PushTexture(texture);
         for (const char character : text)
         {
            const Glyph& glyph = *FindGlyph(face, character);
            if (glyph.width > 0.f)
            {
               ImVec2 corner(pen.x + glyph.x * glyph_scale, pen.y + glyph.y * glyph_scale);
               if (exact) corner.x = std::round(corner.x);
               draw->AddImage(texture, corner, ImVec2(corner.x + glyph.width * glyph_scale, corner.y + glyph.height * glyph_scale), ImVec2(glyph.u0, glyph.v0), ImVec2(glyph.u1, glyph.v1), col);
            }
            pen.x += glyph.advance * glyph_scale + tracking * scale;
         }
         draw->PopTexture();
         return left;
      }

      // Around the middle of the box. False = it doesn't fit, and nothing was drawn (unless forced, then the end is cut off)
      bool Paragraph(Face face, float x, float y, float max_width, std::string_view text, uint32_t color, float size, float line_height, size_t max_lines, bool force) const
      {
         std::vector<std::string_view> lines;
         bool cut = false;
         size_t start = 0;
         constexpr float tracking = 0.35f;
         const auto measure = [&](std::string_view word) { return Measure(face, word) * size + tracking * float(word.size()); };
         const float space = measure(" ");
         while (start <= text.size())
         {
            const size_t end = (std::min)(text.find('\n', start), text.size());
            size_t line_start = start, line_end = start;
            float width = 0.f;
            for (size_t word = start; word < end;)
            {
               const size_t word_end = (std::min)(text.find(' ', word), end);
               const float word_width = measure(text.substr(word, word_end - word));
               if (line_end > line_start && width + space + word_width > max_width)
               {
                  lines.push_back(text.substr(line_start, line_end - line_start));
                  line_start = word;
                  width = word_width;
               }
               else width += (line_end > line_start ? space : 0.f) + word_width;
               line_end = word_end;
               word = word_end + 1;
            }
            if (line_end > line_start) lines.push_back(text.substr(line_start, line_end - line_start));
            start = end + 1;
         }
         if (lines.size() > max_lines)
         {
            if (!force) return false;
            lines.resize(max_lines);
            cut = true;
         }
         float line_y = y - line_height * float(lines.size() - (lines.empty() ? 0 : 1)) * 0.5f;
         for (size_t i = 0; i < lines.size(); i++)
         {
            std::string shortened;
            if (cut && i + 1 == lines.size())
            {
               shortened = std::string(lines[i]) + " ...";
               lines[i] = shortened;
            }
            Text(face, x, line_y, Align::Left, lines[i], color, tracking, max_width, size);
            line_y += line_height;
         }
         return true;
      }

      // The game's check mark, which is 40x40
      void Check(float x, float y, uint32_t color) const
      {
         static constexpr float shape[][2] = { { 6.5f, 18.f }, { 15.5f, 27.2f }, { 17.f, 27.f }, { 22.f, 20.f }, { 28.f, 12.5f }, { 34.5f, 6.f }, { 36.f, 6.f }, { 36.f, 7.5f }, { 28.f, 17.f }, { 20.5f, 28.5f }, { 16.8f, 34.5f }, { 15.5f, 34.f }, { 5.f, 26.5f }, { 5.5f, 18.3f } };
         ImVec2 points[std::size(shape)];
         for (size_t i = 0; i < std::size(shape); i++) points[i] = Point(x - 20.f + shape[i][0], y - 20.f + shape[i][1]);
         draw->AddConcavePolyFilled(points, int(std::size(shape)), Color(color));
      }

      // The box behind the selected value, with the slope at its right end
      void Bar(float left, float right_top, float right_bottom, float y, uint32_t color, float opacity = 1.f) const
      {
         Quad(left, y - 33.f, right_top, y - 33.f, right_bottom, y + 32.f, left, y + 32.f, color, opacity);
      }

      void Arrow(float x, float y, float direction, uint32_t color, float opacity = 1.f) const
      {
         const ImVec2 a = Point(x - 5.f * direction, y - 10.f);
         const ImVec2 b = Point(x + 5.f * direction, y);
         const ImVec2 c = Point(x - 5.f * direction, y + 10.f);
         QoLTools::DrawMiteredSegment2(draw, a, b, c, 3.f * scale, Color(color, opacity));
      }

      void DrawBadge(Badge badge, float x, float y, float size) const
      {
         const Resources& resources = GetResources();
         if (ID3D11ShaderResourceView* const icon = resources.icons[size_t(badge)].Get())
         {
            const float half = size * 0.5f;
            draw->AddImage(ImTextureRef(ImTextureID(reinterpret_cast<uintptr_t>(icon))), Pixel(x - half, y - half), Pixel(x + half, y + half), ImVec2(0.f, 0.f), ImVec2(1.f, 1.f), Color(color_white));
            return;
         }
         static constexpr const char* names[][size_t(Badge::Count)] = { { "LB", "RB", "LT", "RT" }, { "L1", "R1", "L2", "R2" }, { "L", "R", "ZL", "ZR" } };
         const char* const name = names[std::clamp(ControllerPrompts::GetActiveFamily(), 1, 3) - 1][size_t(badge)];
         const float half_width = size * 0.42f, half_height = size * 0.26f;
         draw->AddRectFilled(Point(x - half_width, y - half_height), Point(x + half_width, y + half_height), Color(color_plate), 7.f * scale);
         draw->AddRect(Point(x - half_width, y - half_height), Point(x + half_width, y + half_height), Color(color_white, 0.8f), 7.f * scale, ImDrawFlags_None, 1.5f * scale);
         Text(Face::Tab, x, y, Align::Center, name, color_white, 1.f, half_width * 1.7f, 0.75f);
      }
   };

   // ---------------------------------------------------------------------------------------------------------------------------------------------------------
   // The page
   // ---------------------------------------------------------------------------------------------------------------------------------------------------------

   constexpr float first_row_y = 286.f;
   constexpr float row_height = 75.f;
   constexpr size_t visible_rows = 6; // Shows 6 full rows; longer lists clip the 7th row half-covered at list_bottom as a scroll cue
   constexpr float list_top = 250.f;
   constexpr float list_bottom = 740.f;
   constexpr float reset_row_y = 915.f;
   constexpr float tab_x = 755.f;
   constexpr float tab_y = 131.f;
   constexpr float header_y = 214.f;
   constexpr float slider_left = 915.f;
   constexpr float slider_width = 383.f;

   // Only the thread that presents
   struct Page
   {
      uint32_t session = 0;
      size_t category = 0;
      size_t selected = 0; // The number of rows = the button below them
      float scroll = 0.f; // In rows
      size_t first_row = 0;
      float alpha = 0.f;
      float tab_blend = 0.f; // 0 = Game, 1 = Luma
      float selection_blend = 1.f;
      const Setting* dragged = nullptr;
      const Setting* pending = nullptr; // Shows an option that isn't applied yet, see "Setting::confirm". Only the selected row can
      int pending_choice = -1;
      float mouse_x = -1.f, mouse_y = -1.f;
      bool mouse_known = false; // Where it was before. If not, it didn't move
      float overlay_white = 203.f;
      std::vector<const Setting*> rows; // Of the category
   };
   inline Page& GetPage()
   {
      static Page& page = *new Page();
      return page;
   }

   inline void PlaySound(int se) { Get().pending_se.store(se, std::memory_order_release); }

   inline void CollectRows(Page& page)
   {
      page.rows.clear();
      for (const Setting& setting : GetCategories()[page.category].settings)
         if (!setting.present || setting.present()) page.rows.push_back(&setting);
      page.selected = (std::min)(page.selected, page.rows.size());
   }

   inline size_t GetLastFirstRow(const Page& page) { return page.rows.size() > visible_rows ? page.rows.size() - visible_rows : 0; }

   inline void SelectRow(Page& page, size_t row, bool scroll = true)
   {
      if (page.selected != row)
      {
         page.selection_blend = 0.f;
         page.pending = nullptr;
      }
      page.selected = row;
      if (scroll && row < page.rows.size())
      {
         if (row < page.first_row) page.first_row = row;
         else if (row >= page.first_row + visible_rows) page.first_row = row - visible_rows + 1;
      }
      page.first_row = (std::min)(page.first_row, GetLastFirstRow(page));
   }

   inline void SelectCategory(Page& page, size_t category)
   {
      page.category = category;
      page.selected = page.first_row = 0;
      page.scroll = 0.f;
      page.selection_blend = 0.f;
      page.dragged = page.pending = nullptr;
      CollectRows(page);
   }

   inline int GetShownChoice(const Page& page, const Setting& setting, const DeviceData& device_data) { return page.pending == &setting ? page.pending_choice : setting.get_choice(device_data); }

   // For "Setting::confirm". False = nothing changed
   inline bool ShowNextChoice(Page& page, const DeviceData& device_data, const Setting& setting, int direction)
   {
      const int shown = GetShownChoice(page, setting, device_data);
      const int next = StepChoice(setting, device_data, shown, direction);
      if (next == shown) return false;
      page.pending = next != setting.get_choice(device_data) ? &setting : nullptr;
      page.pending_choice = next;
      return true;
   }
   inline bool ApplyShownChoice(Page& page, DeviceData& device_data, const Setting& setting)
   {
      const bool pending = page.pending == &setting;
      page.pending = nullptr;
      return pending && SetChoice(setting, device_data, page.pending_choice);
   }

   inline bool CanResetCategory(const Page& page)
   {
      return HasUpgrades() || std::any_of(page.rows.begin(), page.rows.end(), [](const Setting* setting) { return setting->without_upgrades; });
   }

   inline void HandleEvent(Page& page, DeviceData& device_data, Event event)
   {
      const size_t count = page.rows.size() + 1;
      const Setting* const setting = page.selected < page.rows.size() ? page.rows[page.selected] : nullptr;
      switch (event)
      {
      case Event::Up:
      case Event::Down:
         SelectRow(page, (page.selected + (event == Event::Up ? count - 1 : 1)) % count);
         PlaySound(se_cursor);
         break;
      case Event::PreviousCategory:
      case Event::NextCategory:
         SelectCategory(page, (page.category + (event == Event::PreviousCategory ? category_count - 1 : 1)) % category_count);
         PlaySound(se_cursor);
         break;
      case Event::Left:
      case Event::Right:
      case Event::LeftFast:
      case Event::RightFast:
      {
         if (!setting) break;
         if (GetUnavailableReason(*setting, device_data))
         {
            PlaySound(se_invalid);
            break;
         }
         const bool fast = event == Event::LeftFast || event == Event::RightFast;
         if (fast && setting->kind != Kind::Slider) break; // Nobody holds the button that long to flip a switch back and forth
         const int direction = event == Event::Right || event == Event::RightFast ? 1 : -1;
         if (setting->confirm ? ShowNextChoice(page, device_data, *setting, direction) : Adjust(*setting, device_data, direction, fast)) PlaySound(se_cursor);
         break;
      }
      case Event::Confirm:
         if (!setting)
         {
            if (CanResetCategory(page)) ResetCategory(GetCategories()[page.category], device_data);
            PlaySound(CanResetCategory(page) ? se_confirm : se_invalid);
         }
         else if (GetUnavailableReason(*setting, device_data)) PlaySound(se_invalid);
         else if (setting->confirm) PlaySound(ApplyShownChoice(page, device_data, *setting) ? se_confirm : se_invalid);
         else if (setting->kind != Kind::Slider && Adjust(*setting, device_data, 1, false)) PlaySound(se_confirm);
         break;
      case Event::Reset:
         if (!setting) break;
         if (GetUnavailableReason(*setting, device_data)) PlaySound(se_invalid);
         else
         {
            page.pending = nullptr;
            ResetSetting(*setting, device_data);
            PlaySound(se_confirm);
         }
         break;
      }
   }

   struct Box { float left, right_top, right_bottom, text, check; };
   inline constexpr Box two_boxes[] = { { 800.5f, 1035.5f, 1099.5f, 955.f, 865.f }, { 1149.f, 1384.f, 1448.f, 1280.f, 1210.f } };
   inline constexpr Box three_boxes[] = { { 780.5f, 965.5f, 1029.5f, 915.f, 805.f }, { 1040.f, 1225.f, 1289.f, 1170.f, 1060.f }, { 1299.f, 1484.f, 1548.f, 1420.f, 1320.f } };

   inline bool IsOnTabs(float x, float y)
   {
      const float dx = x - tab_x, dy = y - tab_y;
      if (std::abs(dx) + std::abs(dy) <= 66.f) return true;
      return dy >= -59.f && dy <= -21.f && dx >= 15.f + (dy + 59.f) * 36.f / 38.f && dx <= 96.f + (dy + 59.f) * 36.f / 38.f;
   }

   inline float NumberAt(const Setting& setting, float x)
   {
      return SnapNumber(setting, setting.minimum + std::clamp((x - slider_left) / slider_width, 0.f, 1.f) * (setting.maximum - setting.minimum));
   }

   // The left button went down on a value
   inline void ClickValue(Page& page, DeviceData& device_data, const Setting& setting, float x)
   {
      if (GetUnavailableReason(setting, device_data))
      {
         PlaySound(se_invalid);
         return;
      }
      if (setting.kind == Kind::Slider)
      {
         if (x < 895.f || x > 1318.f) return;
         page.dragged = &setting;
         return;
      }
      if (setting.kind == Kind::Choice && setting.selector)
      {
         if (x > 1449.f) return;
         if (!setting.confirm)
         {
            if (Adjust(setting, device_data, x < 1125.f ? -1 : 1, false)) PlaySound(se_cursor);
         }
         else if (x < 900.f || x > 1312.f) // The arrows
         {
            if (ShowNextChoice(page, device_data, setting, x < 900.f ? -1 : 1)) PlaySound(se_cursor);
         }
         else if (ApplyShownChoice(page, device_data, setting)) PlaySound(se_confirm);
         return;
      }
      page.pending = nullptr; // A click on an option names it, there is nothing left to confirm
      const int option_count = setting.kind == Kind::Toggle ? 2 : setting.option_count;
      const Box* const boxes = option_count == 3 ? three_boxes : two_boxes;
      for (int i = 0; i < option_count; i++)
      {
         if (x < boxes[i].left || x > boxes[i].right_bottom) continue;
         if (setting.kind == Kind::Toggle ? SetFlag(setting, device_data, i == 0) : SetChoice(setting, device_data, i)) PlaySound(se_cursor);
      }
   }

   inline void HandleMouse(Page& page, DeviceData& device_data, float x, float y, float wheel, bool clicked, bool down)
   {
      const bool moved = page.mouse_known && std::abs(x - page.mouse_x) + std::abs(y - page.mouse_y) > 0.5f;
      page.mouse_known = true;
      page.mouse_x = x;
      page.mouse_y = y;
      if (page.dragged)
      {
         if (down && std::find(page.rows.begin(), page.rows.end(), page.dragged) != page.rows.end())
         {
            SetNumber(*page.dragged, device_data, NumberAt(*page.dragged, x));
            return;
         }
         page.dragged = nullptr;
         return;
      }
      if (wheel != 0.f)
      {
         const int first = std::clamp(int(page.first_row) + (wheel > 0.f ? -1 : 1), 0, int(GetLastFirstRow(page)));
         page.first_row = size_t(first);
         if (page.selected < page.rows.size()) SelectRow(page, std::clamp(page.selected, page.first_row, page.first_row + visible_rows - 1), false); // Stays on the screen
      }
      if (!moved && !clicked) return;

      if (clicked && std::abs(y - header_y) <= 22.f && x >= 800.f && x <= 1456.f)
      {
         if (x <= 850.f) HandleEvent(page, device_data, Event::PreviousCategory);
         else if (x >= 1408.f) HandleEvent(page, device_data, Event::NextCategory);
         else if (x >= 1261.f && x < 1261.f + 18.f * float(category_count))
         {
            const size_t category = size_t((x - 1261.f) / 18.f);
            if (category < category_count && category != page.category)
            {
               SelectCategory(page, category);
               PlaySound(se_cursor);
            }
         }
         return;
      }
      if (x >= 557.f && x <= 1210.f && std::abs(y - reset_row_y) <= 34.f)
      {
         SelectRow(page, page.rows.size());
         if (clicked) HandleEvent(page, device_data, Event::Confirm);
         return;
      }
      if (x < 275.f || x > 1549.f || y < list_top || y >= list_bottom) return;
      const float position = (y - (first_row_y - row_height * 0.5f)) / row_height + page.scroll;
      if (position < 0.f || size_t(position) >= page.rows.size()) return;
      const size_t row = size_t(position);
      if (clicked && x >= 1467.f && x <= 1483.f) return; // The scroll bar
      SelectRow(page, row);
      if (clicked && x >= 780.f) ClickValue(page, device_data, *page.rows[row], x);
      if (page.dragged) SetNumber(*page.dragged, device_data, NumberAt(*page.dragged, x));
   }

   inline void DrawTabs(const Painter& painter, const Page& page)
   {
      const float blend = page.tab_blend;
      const bool luma = blend >= 0.5f;
      const float label = std::abs(blend - 0.5f) * 2.f; // Both labels fade out and in again as they trade places
      const float offset = (1.f - label) * 6.f;

      // The page that isn't open
      const float x = tab_x - offset, y = tab_y + offset;
      painter.Quad(x + 15.f, y - 59.f, x + 96.f, y - 59.f, x + 132.f, y - 21.f, x + 51.f, y - 21.f, color_plate);
      painter.Text(Face::Tab, x + 73.f, y - 40.f, Align::Center, luma ? "GAME" : "LUMA", color_white, 1.f, 56.f, 0.72f, label);

      // The one that is
      const float half = 66.f - (1.f - label) * 6.f;
      const ImVec2 center = painter.Point(tab_x, tab_y);
      const ImVec2 points[] = { painter.Point(tab_x, tab_y - half), painter.Point(tab_x + half, tab_y), painter.Point(tab_x, tab_y + half), painter.Point(tab_x - half, tab_y) };
      painter.draw->AddConvexPolyFilled(points, 4, painter.Color(color_white));
      QoLTools::DrawMiteredDiamondOutline(painter.draw, center.x, center.y, half * painter.scale, 2.f * painter.scale, painter.Color(color_border));
      painter.Text(Face::Tab, tab_x, tab_y, Align::Center, luma ? "LUMA" : "GAME", color_tab_text, 2.f, 100.f, 1.f, label);

      painter.DrawBadge(Badge::LB, tab_x - 92.f, tab_y, 52.f);
      painter.DrawBadge(Badge::RB, tab_x + 92.f, tab_y, 52.f);
   }

   inline void DrawHeader(const Painter& painter, const Page& page)
   {
      painter.Quad(858.f, header_y - 19.f, 1366.f, header_y - 19.f, 1400.f, header_y + 19.f, 858.f, header_y + 19.f, color_selected_label);
      painter.DrawBadge(Badge::LT, 826.f, header_y, 46.f);
      painter.DrawBadge(Badge::RT, 1430.f, header_y, 46.f);
      painter.Text(Face::Tab, 878.f, header_y, Align::Left, GetCategories()[page.category].name, color_white, 1.5f, 318.f, 0.9f);
      for (size_t i = 0; i < category_count; i++)
      {
         const float x = 1270.f + 18.f * float(i);
         const float half = i == page.category ? 6.f : 4.f; // Small diamonds
         const ImVec2 points[] = { painter.Point(x, header_y - half), painter.Point(x + half, header_y), painter.Point(x, header_y + half), painter.Point(x - half, header_y) };
         painter.draw->AddConvexPolyFilled(points, 4, painter.Color(color_white, i == page.category ? 1.f : 0.45f));
      }
      char index[16];
      snprintf(index, sizeof(index), "%zu/%zu", page.category + 1, category_count);
      painter.Text(Face::Tab, 1328.f, header_y, Align::Left, index, color_white, 1.f, 44.f, 0.9f);
   }

   inline void DrawRow(const Painter& painter, const Page& page, const DeviceData& device_data, const Setting& setting, float y, bool selected)
   {
      const bool available = GetUnavailableReason(setting, device_data) == nullptr;
      const float blend = selected ? page.selection_blend : 0.f;
      const uint32_t text_color = available ? color_text : color_disabled;
      const uint32_t value_color = !selected ? text_color : available ? color_white : color_disabled_selected;
      const uint32_t bar_color = available ? color_selected_value : color_plate;

      if (selected) painter.Quad(275.f, y - 33.f, 709.f, y - 33.f, 773.f, y + 32.f, 275.f, y + 32.f, color_selected_label, blend);
      painter.Text(Face::Label, 695.f, y + 3.5f, Align::Right, setting.label, value_color, 3.6f, 400.f);

      if (setting.kind == Kind::Slider)
      {
         if (selected) painter.Bar(802.f, 1366.f, 1449.f, y, bar_color, blend);
         const float value = *setting.number;
         const float fraction = std::clamp((value - setting.minimum) / (setting.maximum - setting.minimum), 0.f, 1.f);
         const float opacity = available ? 1.f : 0.4f;
         painter.Rect(911.5f, y - 7.f, 1301.5f, y + 7.f, color_white, opacity);
         painter.Rect(913.f, y - 5.5f, 1300.f, y + 5.5f, color_slider_track, opacity);
         painter.Rect(slider_left, y - 3.5f, slider_left + slider_width * fraction, y + 3.5f, color_slider_fill, opacity);

         const bool is_mult = setting.format && std::strchr(setting.format, 'x') != nullptr;
         char min_text[32], max_text[32], val_text[48];
         snprintf(min_text, sizeof(min_text), is_mult ? "%gx" : "%g", setting.minimum);
         snprintf(max_text, sizeof(max_text), is_mult ? "%gx" : "%g", setting.maximum);
         if (setting.zero_text && value < 1.f) snprintf(val_text, sizeof(val_text), "%s", setting.zero_text);
         else snprintf(val_text, sizeof(val_text), setting.format, value);

         // Range bounds at the two ends, and current value centered inside a crisp badge on the bar: min [--value--] max
         const float bound_opacity = selected ? 0.80f : 0.72f;
         painter.Text(Face::Number, 898.5f, y + 1.f, Align::Right, min_text, value_color, 0.5f, 88.f, 0.78f, bound_opacity);
         painter.Text(Face::Number, 1312.f, y + 1.f, Align::Left, max_text, value_color, 0.5f, 88.f, 0.78f, bound_opacity);

         const float val_size = 0.84f;
         const float val_w = painter.Measure(Face::Number, val_text) * val_size + 0.5f * float(std::strlen(val_text) > 0 ? std::strlen(val_text) - 1 : 0);
         const float cx = slider_left + slider_width * 0.5f;
         const float half_w = std::clamp(val_w * 0.5f + 11.f, 32.f, 92.f);
         const float half_h = 14.f;
         const uint32_t pill_bg = selected ? (available ? 0x10479BFF : color_plate) : 0x2F3542FF;
         const uint32_t pill_border = selected ? color_white : (available ? color_border : color_plate);
         painter.Rect(cx - half_w - 1.5f, y - half_h - 1.5f, cx + half_w + 1.5f, y + half_h + 1.5f, pill_border, opacity);
         painter.Rect(cx - half_w, y - half_h, cx + half_w, y + half_h, pill_bg, selected ? 0.96f : (available ? 0.92f : 0.55f));
         painter.Text(Face::Number, cx, y + 1.f, Align::Center, val_text, available ? color_white : color_disabled_selected, 0.5f, half_w * 2.f - 10.f, val_size);
         return;
      }

      const bool toggle = setting.kind == Kind::Toggle;
      const int current = toggle ? (*setting.flag ? 0 : 1) : setting.get_choice(device_data);
      const int shown = toggle ? current : GetShownChoice(page, setting, device_data); // Something else until it is confirmed
      if (setting.selector)
      {
         if (selected) painter.Bar(802.f, 1366.f, 1449.f, y, bar_color, blend);
         const char* name = setting.option_text ? setting.option_text(device_data, shown) : nullptr;
         if (!name) name = shown >= 0 && shown < setting.option_count ? setting.options[size_t(shown)] : "-";
         painter.Arrow(836.f, y, -1.f, value_color);
         painter.Arrow(1376.f, y, 1.f, value_color);
         const float left = painter.Text(Face::Value, 1106.5f, y + 3.5f, Align::Center, name, value_color, 2.5f, setting.confirm ? 400.f : 500.f);
         if (setting.confirm && shown == current) painter.Check(left - 28.f, y, selected ? value_color : available ? color_check : color_disabled); // This one is on
         return;
      }

      static constexpr const char* toggle_names[] = { "ON", "OFF" };
      const int count = toggle ? 2 : setting.option_count;
      const Box* const boxes = count == 3 ? three_boxes : two_boxes;
      for (int i = 0; i < count; i++)
      {
         const Box& box = boxes[i];
         const bool chosen = i == current, highlighted = selected && i == shown;
         if (highlighted) painter.Bar(box.left, box.right_top, box.right_bottom, y, bar_color, blend);
         const char* const name = toggle ? toggle_names[i] : setting.options[size_t(i)];
         const bool option_available = available && (toggle || !setting.option_available || setting.option_available(device_data, i));
         const uint32_t color = highlighted ? value_color : option_available ? color_text : color_disabled;
         const float left = painter.Text(Face::Value, box.text, y + 3.5f, Align::Center, name, color, std::strlen(name) <= 3 ? 11.f : 4.f, count == 3 ? 170.f : 210.f);
         if (chosen) painter.Check((std::min)(box.check, left - 24.f), y, highlighted ? value_color : available ? color_check : color_disabled);
      }
   }

   inline void DrawRows(const Painter& painter, const Page& page, const DeviceData& device_data)
   {
      painter.draw->PushClipRect(painter.Pixel(0.f, list_top), painter.Pixel(1920.f, list_bottom), true);
      for (size_t i = 0; i < page.rows.size(); i++)
      {
         const float y = first_row_y + (float(i) - page.scroll) * row_height;
         if (y > list_top - 40.f && y < list_bottom + 40.f) DrawRow(painter, page, device_data, *page.rows[i], y, i == page.selected);
      }
      painter.draw->PopClipRect();

      if (page.rows.size() > visible_rows)
      {
         constexpr float top = 255.f, bottom = 735.f;
         const float count = float(page.rows.size());
         const float thumb_top = top + (bottom - top) * page.scroll / count;
         painter.Rect(1473.5f, top, 1476.5f, bottom, color_track_line, 0.35f);
         painter.Rect(1472.f, thumb_top, 1478.f, thumb_top + (bottom - top) * float(visible_rows) / count, color_selected_label);
      }
   }

   inline void DrawDescription(const Painter& painter, const Page& page, const DeviceData& device_data)
   {
      std::string text;
      if (page.selected < page.rows.size())
      {
         const Setting& setting = *page.rows[page.selected];
         const char* prefix = GetUnavailableReason(setting, device_data);
         if (!prefix && page.pending == &setting) prefix = "Not applied yet. Confirm to use it.";
         if (!prefix && setting.note) prefix = setting.note(device_data);
         if (prefix) text = std::string(prefix) + "\n";
         if (setting.describe_option) text += setting.describe_option(device_data, GetShownChoice(page, setting, device_data));
         else text += setting.describe ? setting.describe(device_data) : setting.text;
      }
      else text = CanResetCategory(page) ? "Resets everything on this page to Luma's defaults and saves.\nFor advanced sliders and fine-tuning, open the Luma overlay (Home)." : "Luma's upgrades are turned off.";

      constexpr float left = 420.f, right = 1500.f, top = 788.f, bottom = 862.f;
      painter.Rect(left, top, right, bottom, color_white, 0.28f);
      painter.Rect(left, top, left + 4.f, bottom, color_selected_value);
      const float x = left + 22.f, y = (top + bottom) * 0.5f, width = right - left - 40.f;
      if (painter.Paragraph(Face::Text, x, y, width, text, color_text, 1.f, 29.f, 2, false)) return;
      if (painter.Paragraph(Face::Text, x, y, width, text, color_text, 0.92f, 28.f, 2, false)) return;
      painter.Paragraph(Face::Text, x, y, width, text, color_text, 0.84f, 23.f, 3, true);
   }

   inline void DrawResetRow(const Painter& painter, const Page& page)
   {
      const bool selected = page.selected == page.rows.size();
      const bool available = CanResetCategory(page);
      if (selected) painter.Bar(557.f, 1121.f, 1204.f, reset_row_y, available ? color_selected_value : color_plate, page.selection_blend);
      painter.Text(Face::Value, 870.f, reset_row_y + 3.f, Align::Center, "Reset Category", selected ? color_white : available ? color_text : color_disabled, 4.f, 500.f);
   }

   // From ReShade's "OSD" callback, on every frame. It has to be called while the menu is closed as well, that's how the game's side knows that somebody draws it
   inline void DrawOverlay(reshade::api::effect_runtime* runtime, DeviceData& device_data)
   {
      State& state = Get();
      Page& page = GetPage();
      const uint64_t now = state.api.now_ms();
      state.overlay_ms.store(now, std::memory_order_release);

      const uint32_t session = state.session.load(std::memory_order_acquire);
      if (page.session != session)
      {
         page.session = session;
         page.alpha = page.tab_blend = 0.f;
         SelectCategory(page, 0);
         float overlay_white = 203.f;
         if (!reshade::get_config_value(runtime, "OVERLAY", "HdrOverlayBrightness", overlay_white) || !(overlay_white > 0.f)) overlay_white = 203.f;
         page.overlay_white = overlay_white;
      }

      const uint64_t updated = state.update_ms.load(std::memory_order_acquire);
      const bool alive = state.installed.load(std::memory_order_acquire) && updated != 0 && now - (std::min)(now, updated) < heartbeat_ms; // Also while it opens or closes
      const bool open = IsSettingsOpen() && !state.animating.load(std::memory_order_acquire);
      const bool luma = GetActiveTab() == Tab::Luma;
      const ImGuiIO& io = ImGui::GetIO();
      const float dt = std::clamp(io.DeltaTime, 0.f, 0.1f);
      page.tab_blend = std::clamp(page.tab_blend + (luma ? dt : -dt) / 0.12f, 0.f, 1.f);
      page.selection_blend = std::clamp(page.selection_blend + dt / 0.1f, 0.f, 1.f);

      Event event;
      if (!open || !luma)
      {
         while (state.events.Pop(event)) {}
         page.dragged = page.pending = nullptr;
         page.mouse_known = false; // Or the row under a pointer that nobody touches gets selected when the page opens
      }
      if ((!alive && page.alpha <= 0.f) || io.DisplaySize.x < 1.f || io.DisplaySize.y < 1.f) return;

      Painter painter;
      painter.scale = (std::min)(io.DisplaySize.x / 1920.f, io.DisplaySize.y / 1080.f);
      painter.origin_x = (io.DisplaySize.x - 1920.f * painter.scale) * 0.5f;
      painter.origin_y = (io.DisplaySize.y - 1080.f * painter.scale) * 0.5f;

      EnsureResources(device_data.native_device, painter.scale, now); // Starts while the menu opens, so that it is done by the time it is needed
      const bool ready = GetResources().font != nullptr || !device_data.native_device;
      page.alpha = std::clamp(page.alpha + (open && ready ? dt : -dt) / 0.15f, 0.f, 1.f);

      if (open)
      {
         const float x = (io.MousePos.x - painter.origin_x) / painter.scale, y = (io.MousePos.y - painter.origin_y) / painter.scale;
         const bool mouse = !io.MouseDrawCursor && std::abs(x) < 1e6f && std::abs(y) < 1e6f; // Not while ReShade's own overlay is open
         const bool clicked = mouse && ImGui::IsMouseClicked(ImGuiMouseButton_Left, false);
         if ((clicked && IsOnTabs(x, y)) || (!io.MouseDrawCursor && !io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_Tab, false))) state.toggle_request.store(true, std::memory_order_release);
         if (luma)
         {
            CollectRows(page);
            if (mouse) HandleMouse(page, device_data, x, y, io.MouseWheel, clicked, ImGui::IsMouseDown(ImGuiMouseButton_Left));
            else page.dragged = nullptr;
            while (state.events.Pop(event))
            {
               HandleEvent(page, device_data, event);
               CollectRows(page);
            }
            page.first_row = (std::min)(page.first_row, GetLastFirstRow(page));
         }
      }
      page.scroll += (float(page.first_row) - page.scroll) * (1.f - std::exp(-dt * 20.f));
      if (std::abs(float(page.first_row) - page.scroll) < 0.004f) page.scroll = float(page.first_row);

      if (page.alpha <= 0.f) return;

      painter.draw = ImGui::GetForegroundDrawList();
      painter.font = GetResources().font.get();
      painter.brightness = GetBrightness(cb_luma_global_settings.DisplayMode, cb_luma_global_settings.UIPaperWhite, page.overlay_white);
      const ImDrawListFlags flags = painter.draw->Flags;
      painter.draw->Flags |= ImDrawListFlags_AntiAliasedFill | ImDrawListFlags_AntiAliasedLines;
      if (luma) // The game shows its own rows again right away, so these can't fade out
      {
         painter.alpha = page.alpha * page.tab_blend;
         DrawHeader(painter, page);
         DrawRows(painter, page, device_data);
         DrawDescription(painter, page, device_data);
         DrawResetRow(painter, page);
      }
      painter.alpha = page.alpha;
      DrawTabs(painter, page);
      painter.draw->Flags = flags;
   }

   // After the "OSD" callback was removed
   inline void Shutdown(bool process_terminating)
   {
      if (process_terminating) return; // Windows frees it all, and the game's threads are gone
      State& state = Get();
      state.install_attempted = true; // Not again
      if (state.installed.load(std::memory_order_acquire))
      {
         state.stopping.store(true, std::memory_order_release); // From here on the menu is the original's
         (void)state.main_loop_hook.disable();
         (void)state.update_hook.disable();
         const uint64_t start = SteadyMilliseconds();
         while (state.active_calls.load(std::memory_order_acquire) != 0 && SteadyMilliseconds() - start < 50) Sleep(1);

         // Only while the menu is still open, it takes the rows along when it closes
         void* const pane = state.hidden_pane.exchange(nullptr, std::memory_order_acq_rel);
         const uint64_t now = state.api.now_ms();
         const uint64_t updated = state.update_ms.load(std::memory_order_acquire);
         if (pane && now - (std::min)(now, updated) < 250) state.api.set_visible(pane, true);

         if (state.active_calls.load(std::memory_order_acquire) == 0)
         {
            state.main_loop_hook = {};
            state.update_hook = {};
         }
         state.installed.store(false, std::memory_order_release);
      }
      state.tab.store(int(Tab::Game), std::memory_order_release);
      ReleaseResources();
   }
}
