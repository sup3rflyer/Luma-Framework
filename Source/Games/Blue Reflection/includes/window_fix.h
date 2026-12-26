#pragma once

#include <shlobj.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

// Fixes Blue Reflection's window size/borders when Luma disables exclusive fullscreen (prevent_fullscreen_state = true).
// Without this, ElixirFramework creates a bordered/DPI-oversized window expecting CreateSwapChain(Windowed=FALSE) to switch
// display modes, and only calls SetFullscreenState(TRUE) later on Alt-Tab — leaving the game in a wrong/cropped size at boot
// or reverting after focus changes.
// Supports live runtime switching between Borderless Fullscreen and Windowed mode without restarting.
// Also hides the mouse cursor while it rests over the focused game window.
namespace WindowFix
{
   enum class DisplayMode : int
   {
      Borderless = 0,
      Windowed = 1,
   };

   inline std::atomic<HWND> target_hwnd = nullptr;
   inline std::atomic<int> burst_checks = 0;
   inline std::atomic<uint32_t> periodic_counter = 0;
   inline std::atomic<bool> was_focused = false;

   inline DisplayMode mode = DisplayMode::Borderless;
   inline bool mode_from_config = false;
   inline bool initialized_from_ini = false;
   inline bool activated_on_boot = false;
   inline bool logged_snap = false;
   inline int saved_client_w = 1920;
   inline int saved_client_h = 1080;

   inline bool auto_hide_cursor = true;                   // Hides the cursor after "cursor_idle_ms" without mouse input
   constexpr uint64_t cursor_idle_ms = 2500;
   inline std::atomic<bool> cursor_hidden = false;        // Our own ShowCursor(FALSE) is in effect. Only changed on the window's thread

   inline std::wstring GetIniPath()
   {
      PWSTR docs = nullptr;
      if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) || !docs)
         return {};
      std::wstring path(docs);
      CoTaskMemFree(docs);
      path += L"\\KoeiTecmo\\BLUE REFLECTION\\BRsetting.ini";
      return path;
   }

   inline bool ReadWantedFullscreen()
   {
      const std::wstring path = GetIniPath();
      if (path.empty()) return true;
      return GetPrivateProfileIntW(L"Window", L"FullScreen", 1, path.c_str()) != 0;
   }

   inline void ReadConfiguredResolution(int& out_w, int& out_h)
   {
      const std::wstring path = GetIniPath();
      if (path.empty()) return;
      const int w = GetPrivateProfileIntW(L"Graphics", L"ScreenWidth", 0, path.c_str());
      const int h = GetPrivateProfileIntW(L"Graphics", L"ScreenHeight", 0, path.c_str());
      if (w >= 640 && w <= 7680 && h >= 360 && h <= 4320)
      {
         out_w = w;
         out_h = h;
      }
   }

   inline bool IsGameWindow(HWND hwnd)
   {
      if (!hwnd || !IsWindow(hwnd)) return false;
      char cls[64] = {};
      if (GetClassNameA(hwnd, cls, int(sizeof(cls))) <= 0) return false;
      return std::strcmp(cls, "ElixirFramework") == 0;
   }

   inline void EnsureBorderless(HWND hwnd)
   {
      if (!prevent_fullscreen_state || mode != DisplayMode::Borderless || !IsGameWindow(hwnd) || IsIconic(hwnd)) return;

      HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
      MONITORINFO mi = {};
      mi.cbSize = sizeof(mi);
      if (!GetMonitorInfoW(monitor, &mi)) return;

      const RECT& rc_mon = mi.rcMonitor;
      const int mon_w = rc_mon.right - rc_mon.left;
      const int mon_h = rc_mon.bottom - rc_mon.top;
      if (mon_w <= 0 || mon_h <= 0) return;

      // Fill the entire monitor whenever render aspect matches monitor aspect (within 2%, e.g. 16:9 on 16:9 / 1366x768).
      // Only aspect-fit centered if the monitor has a genuinely different aspect ratio (e.g. 21:9 or 16:10 running 16:9)
      // so DXGI stretch never distorts character proportions.
      int dst_x = rc_mon.left;
      int dst_y = rc_mon.top;
      int dst_w = mon_w;
      int dst_h = mon_h;
      if (saved_client_w >= 640 && saved_client_h >= 360)
      {
         const double mon_aspect = double(mon_w) / double(mon_h);
         const double render_aspect = double(saved_client_w) / double(saved_client_h);
         if (std::fabs(mon_aspect - render_aspect) / render_aspect > 0.02)
         {
            if (mon_aspect > render_aspect)
            {
               dst_w = std::clamp(static_cast<int>(std::lround(double(mon_h) * render_aspect)), 640, mon_w);
               dst_h = mon_h;
            }
            else
            {
               dst_w = mon_w;
               dst_h = std::clamp(static_cast<int>(std::lround(double(mon_w) / render_aspect)), 360, mon_h);
            }
            dst_x = rc_mon.left + (mon_w - dst_w) / 2;
            dst_y = rc_mon.top + (mon_h - dst_h) / 2;
         }
      }

      const LONG_PTR old_style = GetWindowLongPtrW(hwnd, GWL_STYLE);
      const LONG_PTR new_style = (old_style & ~(WS_OVERLAPPEDWINDOW | WS_BORDER | WS_THICKFRAME | WS_DLGFRAME)) | WS_POPUP | WS_VISIBLE;
      const LONG_PTR old_ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
      const LONG_PTR new_ex = old_ex & ~(WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE);

      RECT rc_win = {};
      RECT rc_client = {};
      GetWindowRect(hwnd, &rc_win);
      GetClientRect(hwnd, &rc_client);

      const int client_w = rc_client.right - rc_client.left;
      const int client_h = rc_client.bottom - rc_client.top;

      const bool style_changed = (new_style != old_style) || (new_ex != old_ex);
      const bool win_rect_changed = (rc_win.left != dst_x) || (rc_win.top != dst_y) || (rc_win.right != dst_x + dst_w) || (rc_win.bottom != dst_y + dst_h);
      const bool client_rect_changed = (client_w != dst_w) || (client_h != dst_h);
      if (!style_changed && !win_rect_changed && !client_rect_changed) return;

      if (new_style != old_style) SetWindowLongPtrW(hwnd, GWL_STYLE, new_style);
      if (new_ex != old_ex) SetWindowLongPtrW(hwnd, GWL_EXSTYLE, new_ex);

      const bool same_thread = (GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId());
      UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW;
      if (!same_thread) flags |= SWP_ASYNCWINDOWPOS;
      SetWindowPos(hwnd, nullptr, dst_x, dst_y, dst_w, dst_h, flags);

      if (!logged_snap)
      {
         logged_snap = true;
         char msg[224];
         snprintf(msg, sizeof(msg), "Blue Reflection: snapped window to borderless fullscreen (win %ld,%ld %ldx%ld, client %dx%d -> %d,%d %dx%d)",
            rc_win.left, rc_win.top, rc_win.right - rc_win.left, rc_win.bottom - rc_win.top,
            client_w, client_h,
            dst_x, dst_y, dst_w, dst_h);
         reshade::log::message(reshade::log::level::info, msg);
      }
   }

   inline void EnsureWindowed(HWND hwnd, bool recenter)
   {
      if (!IsGameWindow(hwnd) || IsIconic(hwnd)) return;

      HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
      MONITORINFO mi = {};
      mi.cbSize = sizeof(mi);
      if (!GetMonitorInfoW(monitor, &mi)) return;

      const RECT& rc_work = mi.rcWork;
      const int work_w = rc_work.right - rc_work.left;
      const int work_h = rc_work.bottom - rc_work.top;
      if (work_w <= 0 || work_h <= 0) return;

      const LONG_PTR old_style = GetWindowLongPtrW(hwnd, GWL_STYLE);
      const LONG_PTR new_style = (old_style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW | WS_VISIBLE;
      const LONG_PTR old_ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
      const LONG_PTR new_ex = old_ex & ~WS_EX_TOPMOST;

      const bool style_changed = (new_style != old_style) || (new_ex != old_ex);

      int client_w = saved_client_w;
      int client_h = saved_client_h;
      if (client_w <= 0 || client_h <= 0)
      {
         client_w = (work_w * 4) / 5;
         client_h = (work_h * 4) / 5;
      }

      RECT rc = { 0, 0, client_w, client_h };
      AdjustWindowRectEx(&rc, static_cast<DWORD>(new_style), FALSE, static_cast<DWORD>(new_ex));
      int win_w = rc.right - rc.left;
      int win_h = rc.bottom - rc.top;
      const int nc_w = (std::max)(0, win_w - client_w);
      const int nc_h = (std::max)(0, win_h - client_h);
      int target_w = client_w;
      int target_h = client_h;

      // Fit cleanly inside the monitor work area if the borderless/swapchain size exceeds it
      if (win_w > work_w || win_h > work_h)
      {
         const double scale = (std::min)(double(work_w) / double(win_w), double(work_h) / double(win_h)) * 0.92;
         win_w = (std::max)(640, static_cast<int>(win_w * scale));
         win_h = (std::max)(360, static_cast<int>(win_h * scale));
         target_w = (std::max)(640, win_w - nc_w);
         target_h = (std::max)(360, win_h - nc_h);
      }

      RECT cur_client_before = {};
      RECT cur_win_before = {};
      const bool have_rects = GetClientRect(hwnd, &cur_client_before) && GetWindowRect(hwnd, &cur_win_before);
      const int cur_client_w = have_rects ? (cur_client_before.right - cur_client_before.left) : 0;
      const int cur_client_h = have_rects ? (cur_client_before.bottom - cur_client_before.top) : 0;
      const int cur_win_w = have_rects ? (cur_win_before.right - cur_win_before.left) : 0;
      const int cur_win_h = have_rects ? (cur_win_before.bottom - cur_win_before.top) : 0;

      const bool size_mismatch = have_rects && ((cur_client_w != target_w) || (cur_client_h != target_h) || (cur_win_w > work_w) || (cur_win_h > work_h));
      const bool need_resize = recenter || style_changed || size_mismatch;
      const bool need_move = recenter || (have_rects && ((cur_win_w > work_w) || (cur_win_h > work_h) || (cur_win_before.left < rc_work.left) || (cur_win_before.top < rc_work.top)));
      if (!need_resize && !need_move) return;

      if (new_style != old_style) SetWindowLongPtrW(hwnd, GWL_STYLE, new_style);
      if (new_ex != old_ex) SetWindowLongPtrW(hwnd, GWL_EXSTYLE, new_ex);

      const int x = rc_work.left + (work_w - win_w) / 2;
      const int y = (std::max)(static_cast<int>(rc_work.top), static_cast<int>(rc_work.top) + (work_h - win_h) / 2);

      const bool same_thread = (GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId());
      UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW;
      if (!need_move) flags |= SWP_NOMOVE;
      if (!need_resize) flags |= SWP_NOSIZE;
      if (!same_thread) flags |= SWP_ASYNCWINDOWPOS;
      SetWindowPos(hwnd, nullptr, x, y, win_w, win_h, flags);

      // Verify exact client rect after style/DPI non-client adjustment and apply one corrective delta so DXGI never stretches
      if (same_thread && need_resize)
      {
         RECT cur_client = {};
         RECT cur_win = {};
         if (GetClientRect(hwnd, &cur_client) && GetWindowRect(hwnd, &cur_win))
         {
            const int actual_w = cur_client.right - cur_client.left;
            const int actual_h = cur_client.bottom - cur_client.top;
            const int dw = target_w - actual_w;
            const int dh = target_h - actual_h;
            if (dw != 0 || dh != 0)
            {
               const int fixed_w = (std::max)(640, static_cast<int>(cur_win.right - cur_win.left) + dw);
               const int fixed_h = (std::max)(360, static_cast<int>(cur_win.bottom - cur_win.top) + dh);
               const int fixed_x = need_move ? (rc_work.left + (work_w - fixed_w) / 2) : static_cast<int>(cur_win.left);
               const int fixed_y = need_move ? (std::max)(static_cast<int>(rc_work.top), static_cast<int>(rc_work.top) + (work_h - fixed_h) / 2) : static_cast<int>(cur_win.top);
               const UINT fix_flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW | (need_move ? 0u : SWP_NOMOVE);
               SetWindowPos(hwnd, nullptr, fixed_x, fixed_y, fixed_w, fixed_h, fix_flags);
            }
         }
      }
   }

   inline void ApplyDisplayMode(DisplayMode new_mode, bool recenter_windowed = true)
   {
      mode = new_mode;
      force_borderless = (mode == DisplayMode::Borderless);
      HWND hwnd = target_hwnd.load(std::memory_order_acquire);
      if (!IsGameWindow(hwnd)) return;
      if (mode == DisplayMode::Borderless)
      {
         logged_snap = false;
         burst_checks.store(30, std::memory_order_release);
         EnsureBorderless(hwnd);
      }
      else
      {
         burst_checks.store(0, std::memory_order_release);
         EnsureWindowed(hwnd, recenter_windowed);
      }
   }

   inline void LoadConfigs(reshade::api::effect_runtime* runtime = nullptr)
   {
      int saved_mode = -1;
      if (reshade::get_config_value(runtime, NAME, "WindowDisplayMode", saved_mode) && (saved_mode == 0 || saved_mode == 1))
      {
         mode = static_cast<DisplayMode>(saved_mode);
         mode_from_config = true;
         force_borderless = (mode == DisplayMode::Borderless);
      }
      reshade::get_config_value(runtime, NAME, "AutoHideCursor", auto_hide_cursor);
   }

   // Steam -> BLUE_REFLECTION_Launcher.exe -> BLUE_REFLECTION.exe can leave the game window behind Steam/desktop
   // because both Core and EnsureBorderless pass SWP_NOACTIVATE. Raise and focus once on initial boot swapchain creation.
   inline void ActivateOnBoot(HWND hwnd)
   {
      if (activated_on_boot || !IsGameWindow(hwnd) || IsIconic(hwnd)) return;
      activated_on_boot = true;
#if DEVELOPMENT
      if (GetEnvironmentVariableW(L"LUMA_NO_BOOT_ACTIVATE", nullptr, 0) != 0) return;
#endif
      if (GetForegroundWindow() == hwnd) return;
      const bool same_thread = (GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId());
      UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW;
      if (!same_thread) flags |= SWP_ASYNCWINDOWPOS;
      SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, flags);
      BringWindowToTop(hwnd);
      if (!SetForegroundWindow(hwnd))
      {
         const HWND fg = GetForegroundWindow();
         const DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
         const DWORD our_tid = GetCurrentThreadId();
         const bool attached = (fg_tid != 0 && fg_tid != our_tid) && AttachThreadInput(fg_tid, our_tid, TRUE) != 0;
         BringWindowToTop(hwnd);
         SetForegroundWindow(hwnd);
         if (attached) AttachThreadInput(fg_tid, our_tid, FALSE);
      }
   }

   inline void OnInitSwapchain(reshade::api::swapchain* swapchain)
   {
      if (!swapchain) return;
      HWND hwnd = game_window;
      int desc_w = 0, desc_h = 0;
      if (auto* native = reinterpret_cast<IDXGISwapChain*>(swapchain->get_native()))
      {
         DXGI_SWAP_CHAIN_DESC desc = {};
         if (SUCCEEDED(native->GetDesc(&desc)))
         {
            if (desc.OutputWindow) hwnd = desc.OutputWindow;
            desc_w = static_cast<int>(desc.BufferDesc.Width);
            desc_h = static_cast<int>(desc.BufferDesc.Height);
         }
      }
      if (!IsGameWindow(hwnd)) return;

      if (desc_w >= 640 && desc_h >= 360)
      {
         saved_client_w = desc_w;
         saved_client_h = desc_h;
      }
      if (!initialized_from_ini)
      {
         initialized_from_ini = true;
         ReadConfiguredResolution(saved_client_w, saved_client_h);
         if (!mode_from_config)
         {
            mode = ReadWantedFullscreen() ? DisplayMode::Borderless : DisplayMode::Windowed;
         }
         force_borderless = (mode == DisplayMode::Borderless);
      }

      logged_snap = false;
      target_hwnd.store(hwnd, std::memory_order_release);
      was_focused.store(GetForegroundWindow() == hwnd, std::memory_order_relaxed);

      if (mode == DisplayMode::Borderless)
      {
         burst_checks.store(60, std::memory_order_release);
         EnsureBorderless(hwnd);
      }
      else
      {
         EnsureWindowed(hwnd, false);
      }
      ActivateOnBoot(hwnd);
      was_focused.store(GetForegroundWindow() == hwnd, std::memory_order_relaxed);
   }

   inline void OnSetFullscreenState(reshade::api::swapchain* swapchain, bool fullscreen)
   {
      (void)fullscreen;
      HWND hwnd = target_hwnd.load(std::memory_order_acquire);
      if (swapchain)
      {
         if (auto* native = reinterpret_cast<IDXGISwapChain*>(swapchain->get_native()))
         {
            DXGI_SWAP_CHAIN_DESC desc = {};
            if (SUCCEEDED(native->GetDesc(&desc)) && desc.OutputWindow)
               hwnd = desc.OutputWindow;
         }
      }
      if (!IsGameWindow(hwnd)) return;
      target_hwnd.store(hwnd, std::memory_order_release);
      if (mode == DisplayMode::Borderless)
      {
         burst_checks.store(30, std::memory_order_release);
         EnsureBorderless(hwnd);
      }
      else
      {
         EnsureWindowed(hwnd, false);
      }
   }

   inline void OnProcessDetach(bool process_terminating);

   // Windows counts ShowCursor calls per thread, and only the count of the thread that owns the window under the cursor matters.
   // The game presents from another thread than the one that owns its window, so the calls have to be made over there:
   // a hook on that thread runs them when it receives our own message (the game's window procedure ignores it).
   namespace CursorHide
   {
      inline std::atomic<bool> want_hidden = false;
      inline std::atomic<HHOOK> hook = nullptr;
      inline std::atomic<uint32_t> active_calls = 0;
      // Present thread only
      inline DWORD hook_thread = 0;
      inline POINT last_pos = { LONG_MIN, LONG_MIN };
      inline uint64_t last_activity_ms = 0;
      inline uint64_t last_sent_ms = 0;

      inline UINT GetMessageId()
      {
         static const UINT id = RegisterWindowMessageW(L"LumaBlueReflectionCursor");
         return id;
      }

      // Only on the window's thread. "cursor_hidden" makes every ShowCursor(FALSE) get exactly one ShowCursor(TRUE)
      inline void Apply()
      {
         const bool want = want_hidden.load(std::memory_order_acquire);
         if (want == cursor_hidden.load(std::memory_order_relaxed)) return;
         ShowCursor(want ? FALSE : TRUE);
         cursor_hidden.store(want, std::memory_order_release);
      }

      inline LRESULT CALLBACK HookProc(int code, WPARAM wparam, LPARAM lparam)
      {
         active_calls.fetch_add(1, std::memory_order_acquire);
         if (code == HC_ACTION && lparam && reinterpret_cast<const CWPSTRUCT*>(lparam)->message == GetMessageId()) Apply();
         const LRESULT result = CallNextHookEx(nullptr, code, wparam, lparam);
         active_calls.fetch_sub(1, std::memory_order_release);
         return result;
      }

      // Decides from the current input whether the cursor should be hidden
      inline bool UpdateIdle(bool allowed, POINT pos, bool button_down, uint64_t now_ms)
      {
         if (!allowed || button_down || pos.x != last_pos.x || pos.y != last_pos.y)
         {
            last_pos = pos;
            last_activity_ms = now_ms;
            return false;
         }
         return now_ms - last_activity_ms >= cursor_idle_ms;
      }

      // Fallback for an addon that is unloaded without "OnProcessDetach": Windows would call into the unloaded hook
      struct DetachGuard
      {
         ~DetachGuard() { if (hook.load()) OnProcessDetach(false); }
      };

      inline void Request(HWND hwnd, bool hide, uint64_t now_ms)
      {
         const bool changed = want_hidden.exchange(hide, std::memory_order_acq_rel) != hide;
         if (hide == cursor_hidden.load(std::memory_order_acquire)) return;
         const DWORD thread = GetWindowThreadProcessId(hwnd, nullptr);
         if (thread == 0) return;
         if (thread == GetCurrentThreadId())
         {
            Apply();
            return;
         }
         if (!changed && now_ms - last_sent_ms < 250u) return; // Still on its way
         last_sent_ms = now_ms;
         if (hook_thread != thread)
         {
            static const DetachGuard detach_guard;
            if (const HHOOK old = hook.exchange(nullptr)) UnhookWindowsHookEx(old);
            hook.store(SetWindowsHookExW(WH_CALLWNDPROC, HookProc, nullptr, thread));
            hook_thread = hook.load() ? thread : 0;
         }
         if (hook_thread) SendNotifyMessageW(hwnd, GetMessageId(), 0, 0); // Doesn't wait for the other thread
      }

      inline void OnPresent(HWND hwnd, bool overlay_open)
      {
         const uint64_t now_ms = GetTickCount64();
         // Unlike GetCursorPos, this isn't frozen by ReShade while its overlay takes the mouse
         CURSORINFO info = {};
         info.cbSize = sizeof(info);
         RECT client = {};
         bool allowed = auto_hide_cursor && !overlay_open && GetForegroundWindow() == hwnd && GetCursorInfo(&info) && GetClientRect(hwnd, &client);
         if (allowed)
         {
            POINT pos = info.ptScreenPos;
            allowed = ScreenToClient(hwnd, &pos) && PtInRect(&client, pos);
         }
         bool button_down = false;
         if (allowed)
         {
            for (const int key : { VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2 })
               button_down |= (GetAsyncKeyState(key) & 0x8000) != 0;
         }
         Request(hwnd, UpdateIdle(allowed, info.ptScreenPos, button_down, now_ms), now_ms);
      }
   }

   // Shows the cursor again and removes the hook. Has to run before the addon is unloaded, can run more than once
   inline void OnProcessDetach(bool process_terminating)
   {
      if (process_terminating) return;
      CursorHide::want_hidden.store(false, std::memory_order_release);
      const HWND hwnd = target_hwnd.load(std::memory_order_acquire);
      if (cursor_hidden.load(std::memory_order_acquire))
      {
         const DWORD thread = CursorHide::hook_thread ? CursorHide::hook_thread : GetWindowThreadProcessId(hwnd, nullptr);
         if (thread == GetCurrentThreadId())
         {
            CursorHide::Apply();
         }
         else if (CursorHide::hook.load())
         {
            DWORD_PTR result = 0;
            SendMessageTimeoutW(hwnd, CursorHide::GetMessageId(), 0, 0, SMTO_ABORTIFHUNG, 100, &result);
         }
      }
      if (const HHOOK hook = CursorHide::hook.exchange(nullptr)) UnhookWindowsHookEx(hook);
      CursorHide::hook_thread = 0;
      const uint64_t deadline = GetTickCount64() + 50u;
      while (CursorHide::active_calls.load(std::memory_order_acquire) != 0u && GetTickCount64() < deadline)
         Sleep(0);
   }

   inline void OnPresent(bool overlay_open = false)
   {
      HWND hwnd = target_hwnd.load(std::memory_order_acquire);
      if (!hwnd) return;
      CursorHide::OnPresent(hwnd, overlay_open);

      // Focus-regain trigger: immediately re-verify when user Alt-Tabs back to the game
      const bool focused = (GetForegroundWindow() == hwnd);
      const bool prev_focused = was_focused.exchange(focused, std::memory_order_relaxed);
      if (focused && !prev_focused && mode == DisplayMode::Borderless)
      {
         burst_checks.store(15, std::memory_order_release);
         EnsureBorderless(hwnd);
         return;
      }

      if (mode != DisplayMode::Borderless) return;

      // Burst checks right after boot / swapchain resize / SetFullscreenState / Alt-Tab
      int remaining = burst_checks.load(std::memory_order_relaxed);
      if (remaining > 0)
      {
         burst_checks.store(remaining - 1, std::memory_order_relaxed);
         EnsureBorderless(hwnd);
         return;
      }

      // Permanent lightweight periodic check (~every 30 presents) so late window resets are always caught
      const uint32_t count = periodic_counter.fetch_add(1, std::memory_order_relaxed) + 1;
      if ((count % 30u) == 0u)
      {
         EnsureBorderless(hwnd);
      }
   }

   inline void DrawImGuiSettings(reshade::api::effect_runtime* runtime = nullptr)
   {
      int mode_idx = static_cast<int>(mode);
      if (ImGui::Combo("Window Mode", &mode_idx, "Borderless Fullscreen\0Windowed\0"))
      {
         mode_from_config = true;
         ApplyDisplayMode(static_cast<DisplayMode>(mode_idx), true);
         reshade::set_config_value(runtime, NAME, "WindowDisplayMode", mode_idx);
      }
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Switches between Borderless Fullscreen and standard centered Windowed mode.");
      }
      if (ImGui::Checkbox("Auto-Hide Mouse Cursor", &auto_hide_cursor)) reshade::set_config_value(runtime, NAME, "AutoHideCursor", auto_hide_cursor);
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Hides the mouse cursor after 2.5 seconds without mouse input.");
      }
   }
}
