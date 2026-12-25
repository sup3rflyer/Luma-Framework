#pragma once

#include <d3d10_1.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <intrin.h>

#if ENABLE_SAFETYHOOK
#include <safetyhook.hpp>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

// Track C1 + C2: Native Frame Pacing, Low-Latency VSync, VRR/Tearing Precision Limiter,
// XInput disconnected-slot backoff, 1 ms OS timer resolution, OpenMP passive wait policy,
// and live cutscene/sync diagnostic telemetry for Blue Reflection (DX11).
//
// Hooks native IDXGISwapChain::Present (vtable 8) and IDXGISwapChain1::Present1 (vtable 22)
// BELOW ReShade so HDR output, ReShade effects, DLAA, and DXR passes are 100% untouched.
// All pacing/limiter behavior is strictly gated on WindowFix::IsGameWindow(hwnd) so automated
// test hosts (addon_host / dlaa_host) are never slowed down.
namespace FramePacing
{
   enum class PresentMode : int
   {
      LowLatencyVSync = 0, // SyncInterval=1, BufferCount=4, MaxFrameLatency=1 (Flip Discard)
      VrrTearingPaced = 1, // SyncInterval=0, guarded ALLOW_TEARING + precision QPC/high-res timer FPS limiter
      GameDefault = 2,     // Pass game Present arguments through untouched (stripping ALLOW_TEARING if SyncInterval > 0)
   };

   // User settings (persisted in ReShade.ini)
   inline PresentMode present_mode = PresentMode::LowLatencyVSync;
   inline float fps_limit = 60.0f;           // Used in VrrTearingPaced (0 = unlimited, 30..240 FPS)

#if DEVELOPMENT
   // Frames that the game may prepare ahead of the display. Luma sets 1; DevIPC "frame_latency" tries others
   inline int dev_frame_latency = 0;
   inline void ApplyFrameLatency(ID3D11Device* device)
   {
      static int applied = 0;
      if (dev_frame_latency == applied) return;
      applied = dev_frame_latency;
      com_ptr<IDXGIDevice1> dxgi_device;
      if (SUCCEEDED(device->QueryInterface(&dxgi_device))) dxgi_device->SetMaximumFrameLatency(UINT((std::max)(1, applied)));
   }
#endif

   // Optional dev diagnostic hooks (KERNEL32!Sleep + dwmapi!DwmGetCompositionTimingInfo filtered to BLUE_REFLECTION.exe)
   // Disabled by default so normal play never intercepts KERNEL32!Sleep; enable live from Dev UI when probing frame caps.
   inline bool enable_diagnostic_hooks = false;

   // Native ktgl::CParticleEffect non-blocking readback fix (D3D11_MAP_FLAG_DO_NOT_WAIT on 4B staging readbacks)
   inline bool particle_nonblocking_readback = true;

   // Updates the vertices of the engine's 2D lines without reading them back from the GPU first (see "OnLineBufferLock()")
   inline bool buffer_lock_no_stall = true;

   // Shows the engine's NowLoading icon after 0.25 s instead of 1 s, so short room loads don't look like a freeze
   inline bool fast_loading_icon = true;

   // Suppresses recording of the next N frame-time samples (e.g. during blocking 4K DevIPC grab/grab_burst readbacks)
   inline std::atomic<int> suppress_pacing_samples = 0;

   inline void SuppressNextSample(int count = 2)
   {
      if (count <= 0) return;
      int cur = suppress_pacing_samples.load(std::memory_order_relaxed);
      while (cur < count && !suppress_pacing_samples.compare_exchange_weak(cur, count, std::memory_order_release, std::memory_order_relaxed)) {}
   }

   constexpr size_t kFrameTimeHistorySize = 240;

   struct TelemetryStats
   {
      float avg_ms = 0.f;
      float p99_ms = 0.f;
      float max_ms = 0.f;
      float jitter_ms = 0.f;
      uint32_t sample_count = 0;
   };

   // Work that can cause a hitch, summed up between two presents. Add to these from any thread:
   //   FramePacing::GetHitchCounters().blas_built.fetch_add(n, std::memory_order_relaxed);
   struct HitchCounters
   {
      std::atomic<uint32_t> blas_built = 0;
      std::atomic<uint32_t> tex_built = 0;
      std::atomic<uint32_t> uv_built = 0;
      std::atomic<uint32_t> readback_kb = 0;
      std::atomic<uint32_t> releases = 0;
      std::atomic<uint32_t> shaders_created = 0;
      std::atomic<uint32_t> ramps_rebuilt = 0;
      std::atomic<uint32_t> exec_wait_us = 0;
      std::atomic<uint32_t> cap_wait_us = 0;
      std::atomic<uint32_t> alloc_wait_us = 0; // Waiting for the GPU to finish with a D3D12 command allocator
      std::atomic<uint32_t> so_gs_created = 0; // Geometry shaders for stream output, compiled by the driver on creation
      std::atomic<uint32_t> game_map_us = 0;   // The game's own reads of buffers: how long "Map" blocked it. See "OnParticleBufLockMap()"
   };

   inline HitchCounters& GetHitchCounters()
   {
      static HitchCounters counters;
      return counters;
   }

   constexpr float kHitchMs = 25.f;
   constexpr float kHitchLogMs = 35.f;
   constexpr float kHitchSevereMs = 50.f;
   constexpr float kLoadStallMs = 500.f;      // From here on it's a loading screen or a blocking load, not a gameplay hitch
   constexpr float kMaxAverageMs = 2000.f;    // Longer frames stay out of the rolling average
   constexpr uint32_t kHitchHistorySize = 64;
   constexpr uint32_t kMaxHitchLogs = 60;

   struct HitchEvent
   {
      uint32_t frame_idx = 0; // "FrameIndex", as in the DevIPC status and the snapshots
      float dt_ms = 0.f;
      bool is_load_stall = false;
      uint32_t blas = 0;
      uint32_t tex = 0;
      uint32_t uv = 0;
      uint32_t readback_kb = 0;
      uint32_t releases = 0;
      uint32_t shaders = 0;
      uint32_t ramps = 0;
      float exec_wait_ms = 0.f;
      float cap_wait_ms = 0.f;
      float alloc_wait_ms = 0.f;
      uint32_t so_gs = 0;
      float game_map_ms = 0.f;
      uint32_t tid = 0; // Thread that presented
   };

   // Reads and clears the counters in one step each, so nothing that another thread adds meanwhile gets lost: it counts for the next frame
   inline HitchEvent TakeHitchCounters()
   {
      auto& c = GetHitchCounters();
      const auto take = [](std::atomic<uint32_t>& counter) { return counter.exchange(0u, std::memory_order_relaxed); };
      HitchEvent e;
      e.blas = take(c.blas_built);
      e.tex = take(c.tex_built);
      e.uv = take(c.uv_built);
      e.readback_kb = take(c.readback_kb);
      e.releases = take(c.releases);
      e.shaders = take(c.shaders_created);
      e.ramps = take(c.ramps_rebuilt);
      e.exec_wait_ms = float(take(c.exec_wait_us)) / 1000.f;
      e.cap_wait_ms = float(take(c.cap_wait_us)) / 1000.f;
      e.alloc_wait_ms = float(take(c.alloc_wait_us)) / 1000.f;
      e.so_gs = take(c.so_gs_created);
      e.game_map_ms = float(take(c.game_map_us)) / 1000.f;
      return e;
   }

   inline void ResetHitchCounters()
   {
      (void)TakeHitchCounters();
   }

   // Since the start of the game or "Reset Probe Counters"
   struct HitchStats
   {
      uint32_t hitch_count_25ms = 0; // All frames from 25 ms, load stalls included
      uint32_t hitch_count_50ms = 0; // All frames from 50 ms, load stalls included
      uint32_t load_stall_count = 0;
      float worst_hitch_ms = 0.f; // Without load stalls
      float worst_load_ms = 0.f;
   };

   struct State
   {
      std::mutex init_mutex;

      // OS timer resolution (dynamically loaded from winmm.dll outside DllMain loader lock)
      using TimePeriodFn = UINT(WINAPI*)(UINT);
      HMODULE winmm_dll = nullptr;
      TimePeriodFn time_end_period = nullptr;
      bool timer_period_active = false;

      // High-resolution QPC & waitable timer for VrrTearingPaced FPS limiter
      int64_t qpc_freq = 0;
      int64_t next_frame_qpc = 0;
      int64_t last_present_qpc = 0;
      HANDLE wait_timer = nullptr;

      // Tracked game swapchain & DXGI frame-latency waitable object
      std::atomic<IDXGISwapChain*> active_swapchain = nullptr;
      std::atomic<HANDLE> waitable_handle = nullptr;
      std::atomic<HMODULE> exe_mod = nullptr;
      uintptr_t exe_base = 0;

      // Swapchain & present state telemetry
      std::atomic<uint32_t> swapchain_buffers = 0;
      std::atomic<uint32_t> swapchain_flags = 0;
      std::atomic<bool> tearing_supported = false;
      std::atomic<bool> swapchain_has_tearing = false;
      std::atomic<bool> waitable_active = false;
      std::atomic<bool> present_hook_ok = false;
      std::atomic<bool> present1_hook_ok = false;
      std::atomic<bool> xinput_hook_ok = false;
      std::atomic<bool> sleep_hook_ok = false;
      std::atomic<bool> dwm_hook_ok = false;
      std::atomic<bool> particle_fix_attempted = false;
      std::atomic<bool> particle_hook_ok = false;
      std::atomic<uint32_t> particle_stalls_avoided = 0;
      std::atomic<uint32_t> particle_active_calls = 0;
      std::atomic<bool> buffer_lock_attempted = false;
      std::atomic<bool> buffer_lock_hook_ok = false;
      std::atomic<uint32_t> buffer_stalls_avoided = 0;
      std::atomic<uint32_t> buffer_lock_active_calls = 0;
      std::atomic<int> sleep_active_calls = 0;
      std::atomic<uint32_t> on_present_count = 0;

      // Cutscene / present telemetry
      std::atomic<uint32_t> raw_sync_interval = 0;
      std::atomic<uint32_t> sync2_frames = 0;
      std::atomic<uint32_t> present_caller_rva = 0;
      std::atomic<uint32_t> total_presents = 0;

      // CPU / sync diagnostic probe telemetry (atomic-only, zero locks on hot path)
      std::atomic<uint32_t> sleep_calls = 0;
      std::atomic<uint32_t> sleep_max_ms = 0;
      std::atomic<uint32_t> sleep_last_rva = 0;
      std::atomic<uint32_t> dwm_timing_calls = 0;
      std::atomic<uint32_t> dwm_last_rva = 0;
      std::atomic<uint32_t> staging_read_maps = 0;
      std::atomic<uint32_t> read_map_buf = 0;
      std::atomic<uint32_t> read_map_tex = 0;
      std::atomic<uint32_t> read_map_rw = 0;
      std::atomic<uint32_t> read_map_buf_4b_staging = 0;
      std::array<std::atomic<uint32_t>, 4> read_map_rvas = {}; // The game's code that reads the 4 byte buffers back (of any other read until the first of those), innermost first
      std::atomic<uint32_t>& read_map_rva_top = read_map_rvas[0];
      std::atomic<uint32_t>& read_map_rva_caller = read_map_rvas[1];
      std::atomic<uint32_t> xinput_cached_skips = 0;
      std::atomic<uint32_t> xinput_block_seq = 0;
      std::atomic<bool> xinput_was_blocked = false;

      // XInput1_3 disconnected-slot 1000 ms backoff timestamps (per slot 0..3)
      std::array<std::atomic<uint64_t>, 4> xinput_retry_tick = {};

      // Lock-free rolling frametime ring buffer (in milliseconds)
      std::array<std::atomic<float>, kFrameTimeHistorySize> ft_ring = {};
      std::atomic<uint32_t> ft_write_count = 0;
      std::atomic<float> cached_avg_ms = 0.f;
      std::atomic<float> cached_p99_ms = 0.f;
      std::atomic<float> cached_max_ms = 0.f;
      std::atomic<float> cached_jitter_ms = 0.f;

      // Hitch log. Only locked by frames that hitched and by whoever displays it
      std::mutex hitch_mutex;
      std::array<HitchEvent, kHitchHistorySize> hitch_ring = {};
      uint32_t hitch_write_count = 0;
      uint32_t hitch_logs = 0;
      HitchStats hitch_stats;

      // NowLoading icon delay (see "SyncFastLoadingIcon()")
      std::atomic<bool> loading_icon_applied = false;
      std::atomic<bool> loading_icon_blocked = false; // Not the known executable, or shut down

#if ENABLE_SAFETYHOOK
      safetyhook::InlineHook present_hook;
      safetyhook::InlineHook present1_hook;
      safetyhook::InlineHook get_device_hook;
      safetyhook::InlineHook xinput13_hook;
      safetyhook::InlineHook sleep_hook;
      safetyhook::InlineHook dwm_timing_hook;
      safetyhook::MidHook particle_slot23_pre_hook;
      safetyhook::MidHook particle_slot23_post_hook;
      safetyhook::MidHook particle_slot24_pre_hook;
      safetyhook::MidHook particle_slot24_post_hook;
      safetyhook::MidHook particle_buflock_map_hook;
      safetyhook::MidHook buffer_lock_hook;
#endif
   };

   inline State& Get()
   {
      static State* s = new State();
      return *s;
   }

   inline int64_t QpcNow()
   {
      LARGE_INTEGER li = {};
      QueryPerformanceCounter(&li);
      return li.QuadPart;
   }

   inline int64_t EnsureQpcFreq(State& s)
   {
      if (s.qpc_freq <= 0)
      {
         LARGE_INTEGER li = {};
         QueryPerformanceFrequency(&li);
         s.qpc_freq = li.QuadPart > 0 ? li.QuadPart : 10000000LL;
      }
      return s.qpc_freq;
   }

   // Safe to call from DllMain(DLL_PROCESS_ATTACH): zero DLL loads or loader-lock calls.
   inline void OnProcessAttach()
   {
      // Prevent OpenMP / thread-pool busy-wait spin cycles on CPU threads
      SetEnvironmentVariableW(L"OMP_WAIT_POLICY", L"PASSIVE");
      // Request triple-buffered flip-model swapchain for smooth low-latency VSync & VRR pacing.
      // Disable FRAME_LATENCY_WAITABLE_OBJECT so DXGI honors IDXGIDevice1::SetMaximumFrameLatency(1)
      // natively without waitable-semaphore stalls during boot / focus transitions.
      // One more for frame generation: a frame hands two pictures to the display while another one is on it. The game draws into the next buffer early in the frame, and with 3 of them the card stood still until the next refresh.
      swapchain_min_back_buffer_count = 4;
      swapchain_use_waitable_object = false;
   }

   // Safe to call outside DllMain (e.g. Game::OnInit / OnInitSwapchain): acquires 1 ms OS timer resolution via winmm.dll.
   inline void EnsureTimerResolution()
   {
      auto& s = Get();
      const std::lock_guard lock(s.init_mutex);
      EnsureQpcFreq(s);
      if (s.timer_period_active) return;

      if (!s.winmm_dll)
         s.winmm_dll = LoadLibraryW(L"winmm.dll");
      if (!s.winmm_dll) return;

      auto p_begin = reinterpret_cast<State::TimePeriodFn>(GetProcAddress(s.winmm_dll, "timeBeginPeriod"));
      auto p_end = reinterpret_cast<State::TimePeriodFn>(GetProcAddress(s.winmm_dll, "timeEndPeriod"));
      if (p_begin && p_end && p_begin(1) == 0)
      {
         s.time_end_period = p_end;
         s.timer_period_active = true;
      }
   }

   inline TelemetryStats ComputeFrameTimeStats()
   {
      auto& s = Get();
      const uint32_t total = s.ft_write_count.load(std::memory_order_acquire);
      const uint32_t n = (std::min)(total, static_cast<uint32_t>(kFrameTimeHistorySize));
      TelemetryStats out = {};
      out.sample_count = n;
      if (n == 0) return out;

      std::array<float, kFrameTimeHistorySize> samples = {};
      const uint32_t start = (total >= kFrameTimeHistorySize) ? (total % kFrameTimeHistorySize) : 0u;
      double sum = 0.0;
      double jitter_sum = 0.0;
      float prev = 0.f;
      for (uint32_t i = 0; i < n; ++i)
      {
         const float v = s.ft_ring[(start + i) % kFrameTimeHistorySize].load(std::memory_order_relaxed);
         samples[i] = v;
         sum += v;
         if (i > 0) jitter_sum += std::fabs(double(v) - double(prev));
         prev = v;
      }

      std::sort(samples.begin(), samples.begin() + n);
      out.avg_ms = static_cast<float>(sum / double(n));
      out.max_ms = samples[n - 1];
      const uint32_t p99_idx = (std::min)(n - 1, static_cast<uint32_t>(std::ceil(double(n) * 0.99)) - 1u);
      out.p99_ms = samples[p99_idx];
      out.jitter_ms = (n > 1) ? static_cast<float>(jitter_sum / double(n - 1)) : 0.f;

      s.cached_avg_ms.store(out.avg_ms, std::memory_order_relaxed);
      s.cached_p99_ms.store(out.p99_ms, std::memory_order_relaxed);
      s.cached_max_ms.store(out.max_ms, std::memory_order_relaxed);
      s.cached_jitter_ms.store(out.jitter_ms, std::memory_order_relaxed);
      return out;
   }

   // Returns the lifetime stats, and the most recent events, newest first
   inline HitchStats GetHitches(HitchEvent* out = nullptr, uint32_t max_count = 0, uint32_t* out_count = nullptr)
   {
      auto& s = Get();
      const std::lock_guard lock(s.hitch_mutex);
      const uint32_t n = out ? (std::min)({ max_count, s.hitch_write_count, kHitchHistorySize }) : 0u;
      for (uint32_t i = 0; i < n; ++i)
         out[i] = s.hitch_ring[(s.hitch_write_count - 1u - i) % kHitchHistorySize];
      if (out_count) *out_count = n;
      return s.hitch_stats;
   }

   inline void RecordHitch(State& s, HitchEvent e, float dt_ms)
   {
      e.frame_idx = cb_luma_global_settings.FrameIndex;
      e.dt_ms = dt_ms;
      e.is_load_stall = dt_ms >= kLoadStallMs;
      e.tid = GetCurrentThreadId();
      bool log = false;
      {
         const std::lock_guard lock(s.hitch_mutex);
         s.hitch_ring[s.hitch_write_count++ % kHitchHistorySize] = e;
         auto& stats = s.hitch_stats;
         stats.hitch_count_25ms++;
         if (dt_ms >= kHitchSevereMs) stats.hitch_count_50ms++;
         if (e.is_load_stall) stats.load_stall_count++;
         float& worst = e.is_load_stall ? stats.worst_load_ms : stats.worst_hitch_ms;
         worst = (std::max)(worst, dt_ms);
#if DEVELOPMENT
         if (dt_ms >= kHitchLogMs && s.hitch_logs < kMaxHitchLogs)
         {
            s.hitch_logs++;
            log = true;
         }
#endif
      }
      if (log)
      {
         char msg[400];
         snprintf(msg, sizeof(msg),
            "Blue Reflection %s: %.2f ms at frame %u (blas=%u tex=%u uv=%u readback=%u KB releases=%u shaders=%u ramps=%u exec_wait=%.2f ms cap_wait=%.2f ms alloc_wait=%.2f ms so_gs=%u game_map=%.2f ms tid=%u)",
            e.is_load_stall ? "load stall" : "hitch", e.dt_ms, e.frame_idx, e.blas, e.tex, e.uv, e.readback_kb, e.releases, e.shaders, e.ramps, e.exec_wait_ms, e.cap_wait_ms, e.alloc_wait_ms, e.so_gs, e.game_map_ms, e.tid);
         reshade::log::message(reshade::log::level::info, msg);
      }
   }

   // Call once per present, after it returned
   inline void RecordFrameTime(State& s)
   {
      const HitchEvent work = TakeHitchCounters(); // Every present starts the counters over, also when the frame isn't recorded
      const int64_t freq = EnsureQpcFreq(s);
      const int64_t now = QpcNow();
      int sup = suppress_pacing_samples.load(std::memory_order_acquire);
      while (sup > 0)
      {
         if (suppress_pacing_samples.compare_exchange_weak(sup, sup - 1, std::memory_order_acq_rel, std::memory_order_acquire))
         {
            s.last_present_qpc = now;
            return;
         }
      }
      if (s.last_present_qpc != 0 && now > s.last_present_qpc)
      {
         const float dt_ms = static_cast<float>(double(now - s.last_present_qpc) * 1000.0 / double(freq));
         if (dt_ms >= kHitchMs)
         {
            RecordHitch(s, work, dt_ms);
         }
         if (dt_ms > 0.05f && dt_ms < kMaxAverageMs)
         {
            const uint32_t idx = s.ft_write_count.fetch_add(1, std::memory_order_relaxed);
            s.ft_ring[idx % kFrameTimeHistorySize].store(dt_ms, std::memory_order_relaxed);
            if (((idx + 1u) % 30u) == 0u)
            {
               ComputeFrameTimeStats();
            }
         }
      }
      s.last_present_qpc = now;
   }

   inline void PacePrecisionFpsLimit(State& s, float target_fps)
   {
      if (target_fps <= 0.f)
      {
         s.next_frame_qpc = 0;
         return;
      }

      const int64_t freq = EnsureQpcFreq(s);
      const int64_t target_ticks = static_cast<int64_t>(std::llround(double(freq) / double(target_fps)));
      if (target_ticks <= 0) return;

      if (!s.wait_timer)
      {
         s.wait_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
         if (!s.wait_timer)
            s.wait_timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
      }

      int64_t now = QpcNow();
      const int64_t reset_threshold = freq / 20; // 50 ms
      if (s.next_frame_qpc == 0 || now > s.next_frame_qpc + reset_threshold)
      {
         s.next_frame_qpc = now + target_ticks;
         return;
      }

      const int64_t spin_margin = (freq * 15) / 10000; // 1.5 ms hybrid spin tail
      while (now < s.next_frame_qpc)
      {
         const int64_t remaining = s.next_frame_qpc - now;
         if (remaining > spin_margin && s.wait_timer)
         {
            const int64_t sleep_100ns = ((remaining - spin_margin) * 10000000LL) / freq;
            if (sleep_100ns >= 1000LL) // >= 0.1 ms
            {
               LARGE_INTEGER due = {};
               due.QuadPart = -sleep_100ns;
               if (SetWaitableTimer(s.wait_timer, &due, 0, nullptr, nullptr, FALSE))
               {
                  WaitForSingleObject(s.wait_timer, 50);
               }
            }
            else
            {
               _mm_pause();
            }
         }
         else
         {
            _mm_pause();
         }
         now = QpcNow();
      }

      s.next_frame_qpc += target_ticks;
      if (now > s.next_frame_qpc + target_ticks)
      {
         s.next_frame_qpc = now;
      }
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

   // The engine's NowLoading thread (0xC5BDB0) waits until a load took as long as the float at 0x141CAB8 (1 s) before it draws its icon.
   // Only two instructions read that float: the comparison there, and 0xC5C2C0, which sets the elapsed time to twice the float to show the icon right away. Both keep working with any positive value.
   constexpr uintptr_t kLoadingIconDelayRva = 0x0141CAB8u;
   constexpr float kLoadingIconDelayOriginal = 1.0f;
   constexpr float kLoadingIconDelayFast = 0.25f;

   inline bool WriteLoadingIconDelay(uintptr_t exe_base, float from, float to)
   {
      auto* const target = reinterpret_cast<uint8_t*>(exe_base + kLoadingIconDelayRva);
      if (!VerifyReadableBytes(target, reinterpret_cast<const uint8_t*>(&from), sizeof(from))) return false;
      DWORD old_protect = 0;
      if (!VirtualProtect(target, sizeof(to), PAGE_READWRITE, &old_protect)) return false;
      LONG bits = 0;
      std::memcpy(&bits, &to, sizeof(bits));
      InterlockedExchange(reinterpret_cast<volatile LONG*>(target), bits); // The loading thread can be reading it
      DWORD unused = 0;
      VirtualProtect(target, sizeof(to), old_protect, &unused);
      return true;
   }

   // Brings the game's float in line with "fast_loading_icon". Only call once the game is presenting, SteamStub has unpacked its code by then
   inline void SyncFastLoadingIcon(State& s)
   {
      if (s.loading_icon_applied.load(std::memory_order_acquire) == fast_loading_icon || s.loading_icon_blocked.load(std::memory_order_acquire)) return;
      const std::lock_guard lock(s.init_mutex);
      const bool enable = fast_loading_icon;
      if (s.loading_icon_applied.load(std::memory_order_relaxed) == enable || s.loading_icon_blocked.load(std::memory_order_relaxed)) return;

      HMODULE exe = GetModuleHandleW(L"BLUE_REFLECTION.exe");
      if (!exe)
      {
         s.loading_icon_blocked.store(true, std::memory_order_release);
         return;
      }
      const uintptr_t base = reinterpret_cast<uintptr_t>(exe);

      bool ok = true;
      if (enable)
      {
         // comiss xmm0, [rip+0x7C0BE0]; jb +0x124
         static constexpr uint8_t kCompare[13] = { 0x0F, 0x2F, 0x05, 0xE0, 0x0B, 0x7C, 0x00, 0x0F, 0x82, 0x24, 0x01, 0x00, 0x00 };
         // movss xmm0, [rip+0x7C07E7]; mulss xmm0, [rip+0x4C499B]
         static constexpr uint8_t kForceShow[16] = { 0xF3, 0x0F, 0x10, 0x05, 0xE7, 0x07, 0x7C, 0x00, 0xF3, 0x0F, 0x59, 0x05, 0x9B, 0x49, 0x4C, 0x00 };
         static_assert(0x00C5BED1u + 7u + 0x7C0BE0u == kLoadingIconDelayRva && 0x00C5C2C9u + 8u + 0x7C07E7u == kLoadingIconDelayRva);
         ok = VerifyReadableBytes(reinterpret_cast<const uint8_t*>(base + 0x00C5BED1u), kCompare, sizeof(kCompare)) &&
              VerifyReadableBytes(reinterpret_cast<const uint8_t*>(base + 0x00C5C2C9u), kForceShow, sizeof(kForceShow));
      }
      ok = ok && WriteLoadingIconDelay(base, enable ? kLoadingIconDelayOriginal : kLoadingIconDelayFast, enable ? kLoadingIconDelayFast : kLoadingIconDelayOriginal);
      if (!ok)
      {
         s.loading_icon_blocked.store(true, std::memory_order_release);
         reshade::log::message(reshade::log::level::warning, "Blue Reflection FramePacing: loading icon delay signature mismatch or write failure, left as it is");
         return;
      }
      s.loading_icon_applied.store(enable, std::memory_order_release);
      reshade::log::message(reshade::log::level::info, enable ? "Blue Reflection FramePacing: loading icon delay 1.0 s -> 0.25 s" : "Blue Reflection FramePacing: loading icon delay restored to 1.0 s");
   }

   inline thread_local int64_t tls_map_start_qpc = 0; // Of the read that the game is in the middle of, or 0

#if ENABLE_SAFETYHOOK
   inline thread_local bool tls_particle_nonblocking = false;

   struct ParticleCallGuard
   {
      ParticleCallGuard() { Get().particle_active_calls.fetch_add(1, std::memory_order_acquire); }
      ~ParticleCallGuard() { Get().particle_active_calls.fetch_sub(1, std::memory_order_release); }
   };

   inline void OnParticleSlot23Pre(safetyhook::Context&)
   {
      const ParticleCallGuard guard;
      tls_particle_nonblocking = particle_nonblocking_readback;
   }

   inline void OnParticleSlot23Post(safetyhook::Context& ctx)
   {
      const ParticleCallGuard guard;
      tls_particle_nonblocking = false;
      tls_map_start_qpc = 0; // Still set if the read failed
      if (ctx.rsp >= 0x10000 && *reinterpret_cast<void* const*>(ctx.rsp + 0x40) == nullptr)
      {
         auto& s = Get();
         s.particle_stalls_avoided.fetch_add(1, std::memory_order_relaxed);
         ctx.rip = s.exe_base + 0x00E8FD6Fu;
      }
   }

   inline void OnParticleSlot24Pre(safetyhook::Context&)
   {
      const ParticleCallGuard guard;
      tls_particle_nonblocking = particle_nonblocking_readback;
   }

   inline void OnParticleSlot24Post(safetyhook::Context& ctx)
   {
      const ParticleCallGuard guard;
      tls_particle_nonblocking = false;
      tls_map_start_qpc = 0; // Still set if the read failed
      if (ctx.rsp >= 0x10000 && *reinterpret_cast<void* const*>(ctx.rsp + 0x50) == nullptr)
      {
         auto& s = Get();
         s.particle_stalls_avoided.fetch_add(1, std::memory_order_relaxed);
         ctx.rip = s.exe_base + 0x00E8FEE0u;
      }
   }

   inline void OnParticleBufLockMap(safetyhook::Context& ctx)
   {
      const ParticleCallGuard guard;
      tls_map_start_qpc = (ctx.r9 & 0xFFFFFFFFu) == 1u /* D3D11_MAP_READ */ ? QpcNow() : 0; // "OnMapResource()" comes from inside of this call, once the driver returned
      if (tls_particle_nonblocking && (ctx.r9 & 0xFFFFFFFFu) == 1u /* D3D11_MAP_READ */)
      {
         ctx.r13 = 0x00100000u; /* D3D11_MAP_FLAG_DO_NOT_WAIT */
      }
   }

   inline void TryInstallParticleFix()
   {
      auto& s = Get();
      if (s.particle_fix_attempted.load(std::memory_order_acquire)) return;
      const std::lock_guard lock(s.init_mutex);
      if (s.particle_fix_attempted.load(std::memory_order_relaxed)) return;
      s.particle_fix_attempted.store(true, std::memory_order_release);

      HMODULE exe = GetModuleHandleW(L"BLUE_REFLECTION.exe");
      if (!exe) return;
      s.exe_mod.store(exe, std::memory_order_release);
      const uintptr_t base_addr = reinterpret_cast<uintptr_t>(exe);
      s.exe_base = base_addr;
      const auto* base = reinterpret_cast<const uint8_t*>(exe);

      static constexpr uint8_t kSlot23Pre[12] = { 0x0F, 0xB6, 0xC8, 0x48, 0xC7, 0x44, 0x24, 0x40, 0x00, 0x00, 0x00, 0x00 };
      static constexpr uint8_t kSlot23Post[13] = { 0x48, 0x8B, 0x44, 0x24, 0x40, 0x8B, 0x08, 0x89, 0x8B, 0xB8, 0x00, 0x00, 0x00 };
      static constexpr uint8_t kSlot24Pre[13] = { 0x0F, 0xB6, 0xC8, 0x4C, 0x89, 0x7C, 0x24, 0x50, 0x48, 0x8D, 0x54, 0x24, 0x50 };
      static constexpr uint8_t kSlot24Post[13] = { 0x48, 0x8B, 0x44, 0x24, 0x50, 0x8B, 0x08, 0x89, 0x8F, 0xB8, 0x00, 0x00, 0x00 };
      static constexpr uint8_t kBufLockMap[10] = { 0x44, 0x89, 0x6C, 0x24, 0x20, 0xFF, 0x50, 0x70, 0x8B, 0xF0 };

      const bool sig_ok =
         VerifyReadableBytes(base + 0x00E8FD2Du, kSlot23Pre, sizeof(kSlot23Pre)) &&
         VerifyReadableBytes(base + 0x00E8FD4Eu, kSlot23Post, sizeof(kSlot23Post)) &&
         VerifyReadableBytes(base + 0x00E8FEA2u, kSlot24Pre, sizeof(kSlot24Pre)) &&
         VerifyReadableBytes(base + 0x00E8FEBFu, kSlot24Post, sizeof(kSlot24Post)) &&
         VerifyReadableBytes(base + 0x00A4167Cu, kBufLockMap, sizeof(kBufLockMap));
      if (!sig_ok)
      {
         reshade::log::message(reshade::log::level::warning, "Blue Reflection FramePacing: CParticleEffect readback signature mismatch, hook skipped");
         return;
      }

      auto h23_pre = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x00E8FD2Du), OnParticleSlot23Pre, safetyhook::MidHook::StartDisabled);
      auto h23_post = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x00E8FD4Eu), OnParticleSlot23Post, safetyhook::MidHook::StartDisabled);
      auto h24_pre = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x00E8FEA2u), OnParticleSlot24Pre, safetyhook::MidHook::StartDisabled);
      auto h24_post = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x00E8FEBFu), OnParticleSlot24Post, safetyhook::MidHook::StartDisabled);
      auto h_map = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x00A4167Cu), OnParticleBufLockMap, safetyhook::MidHook::StartDisabled);

      if (!h23_pre || !h23_post || !h24_pre || !h24_post || !h_map)
      {
         reshade::log::message(reshade::log::level::warning, "Blue Reflection FramePacing: CParticleEffect MidHook::create failed, all 5 hooks aborted");
         return;
      }

      // Move disabled hooks into permanent state BEFORE enabling so live hooks are never moved
      s.particle_slot23_pre_hook = std::move(*h23_pre);
      s.particle_slot23_post_hook = std::move(*h23_post);
      s.particle_slot24_pre_hook = std::move(*h24_pre);
      s.particle_slot24_post_hook = std::move(*h24_post);
      s.particle_buflock_map_hook = std::move(*h_map);

      // Enable Post null-guards first, then MapFlags hook, then Pre TLS arms so no non-blocking Lock can run unguarded.
      const bool en_ok =
         static_cast<bool>(s.particle_slot23_post_hook.enable()) &&
         static_cast<bool>(s.particle_slot24_post_hook.enable()) &&
         static_cast<bool>(s.particle_buflock_map_hook.enable()) &&
         static_cast<bool>(s.particle_slot23_pre_hook.enable()) &&
         static_cast<bool>(s.particle_slot24_pre_hook.enable());

      if (!en_ok)
      {
         (void)s.particle_slot23_pre_hook.disable();
         (void)s.particle_slot24_pre_hook.disable();
         (void)s.particle_buflock_map_hook.disable();
         (void)s.particle_slot23_post_hook.disable();
         (void)s.particle_slot24_post_hook.disable();
         const uint64_t deadline = GetTickCount64() + 50u;
         while (s.particle_active_calls.load(std::memory_order_acquire) != 0u && GetTickCount64() < deadline)
            SwitchToThread();
         s.particle_slot23_pre_hook = {};
         s.particle_slot23_post_hook = {};
         s.particle_slot24_pre_hook = {};
         s.particle_slot24_post_hook = {};
         s.particle_buflock_map_hook = {};
         reshade::log::message(reshade::log::level::warning, "Blue Reflection FramePacing: CParticleEffect MidHook::enable failed, all 5 hooks rolled back");
         return;
      }

      s.particle_hook_ok.store(true, std::memory_order_release);
      reshade::log::message(reshade::log::level::info, "Blue Reflection FramePacing: CParticleEffect non-blocking readback hooks active (5/5 verified)");
   }

   // The engine's 2D lines (EXPrimLines2D) keep their vertices in CPU memory, and copy all of them to a dynamic vertex buffer after every change (0xD13AC0).
   // They lock that buffer for reading and writing though (lock type 2), so the engine's lock (0xA1CEC0) creates a staging buffer, copies the vertex buffer to it and waits for the GPU to get there.
   // Nothing ever reads the result: the copy overwrites the whole buffer. Lock type 3 is what the engine uses for that everywhere else, it maps dynamic buffers with D3D11_MAP_WRITE_DISCARD.
   // The game only has one other lock of type 2 (0xD165A2). It is of a buffer that the GPU writes, and stays as it is.
   constexpr uint32_t kEngineLockReadWrite = 2u;
   constexpr uint32_t kEngineLockDiscard = 3u;
   constexpr uint64_t kLineVertexSize = 0x1Cu;

   inline void OnLineBufferLock(safetyhook::Context& ctx)
   {
      auto& s = Get();
      s.buffer_lock_active_calls.fetch_add(1, std::memory_order_acquire);
      if (buffer_lock_no_stall && static_cast<uint32_t>(ctx.r8) == kEngineLockReadWrite)
      {
         struct LineVertices
         {
            uint32_t first; // Always 0
            uint32_t count;
            const uint8_t* vertex_buffer; // ktgl::CDX11VertexBuffer. +0x20: size in bytes, +0x2C: dynamic
            const void* data;
         };
         const auto* const lines = *reinterpret_cast<const LineVertices* const*>(ctx.rsp + 0x40);
         const uint8_t* const vb = lines->vertex_buffer;
         // Discarding is only right as long as the copy that follows covers the whole buffer
         if (vb && vb[0x2C] != 0 && lines->first == 0u && lines->count != 0u && *reinterpret_cast<const uint64_t*>(vb + 0x20) == lines->count * kLineVertexSize)
         {
            ctx.r8 = kEngineLockDiscard;
            s.buffer_stalls_avoided.fetch_add(1, std::memory_order_relaxed);
         }
      }
      s.buffer_lock_active_calls.fetch_sub(1, std::memory_order_release);
   }

   // Only call once the game is presenting, SteamStub has unpacked its code by then
   inline void TryInstallBufferLockFix()
   {
      auto& s = Get();
      if (s.buffer_lock_attempted.load(std::memory_order_acquire)) return;
      const std::lock_guard lock(s.init_mutex);
      if (s.buffer_lock_attempted.load(std::memory_order_relaxed)) return;
      s.buffer_lock_attempted.store(true, std::memory_order_release);

      HMODULE exe = GetModuleHandleW(L"BLUE_REFLECTION.exe");
      if (!exe) return;
      const auto* base = reinterpret_cast<const uint8_t*>(exe);

      // mov r8d, 2; mov rdx, [rsp+0x28]; mov rax, [rsp+0x40]; mov rcx, [rax+8]; call 0xA1CEA0
      static constexpr uint8_t kLineLock[24] = { 0x41, 0xB8, 0x02, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x54, 0x24, 0x28, 0x48, 0x8B, 0x44, 0x24, 0x40, 0x48, 0x8B, 0x48, 0x08, 0xE8, 0xA3, 0x93, 0xD0 };
      // memcpy(locked + first * 0x1C, data, count * 0x1C)
      static constexpr uint8_t kLineCopy[51] = {
         0x48, 0x8B, 0x44, 0x24, 0x40, 0x8B, 0x40, 0x04, 0x48, 0x6B, 0xC0, 0x1C, 0x48, 0x8B, 0x4C, 0x24, 0x40, 0x8B, 0x09, 0x48, 0x6B, 0xC9, 0x1C, 0x48, 0x8B, 0x54,
         0x24, 0x20, 0x48, 0x03, 0xD1, 0x48, 0x8B, 0xCA, 0x4C, 0x8B, 0xC0, 0x48, 0x8B, 0x44, 0x24, 0x40, 0x48, 0x8B, 0x50, 0x10, 0xE8, 0x9C, 0x1E, 0x05, 0x00 };
      // In the lock: discard = type == 3; if (dynamic && discard)
      static constexpr uint8_t kLockDiscard[22] = { 0x83, 0xF8, 0x03, 0x75, 0x05, 0x41, 0xB4, 0x01, 0xEB, 0x03, 0x45, 0x32, 0xE4, 0x80, 0x79, 0x2C, 0x00, 0x74, 0x7B, 0x45, 0x84, 0xE4 };
      if (!VerifyReadableBytes(base + 0x00D13AE4u, kLineLock, sizeof(kLineLock)) ||
          !VerifyReadableBytes(base + 0x00D13B11u, kLineCopy, sizeof(kLineCopy)) ||
          !VerifyReadableBytes(base + 0x00A1CF57u, kLockDiscard, sizeof(kLockDiscard)))
      {
         reshade::log::message(reshade::log::level::warning, "Blue Reflection FramePacing: 2D line buffer lock signature mismatch, hook skipped");
         return;
      }

      // Right after the lock type got set. Both sizes of jump (5 and 14 bytes) end before the call, and nothing jumps in between
      auto hook = safetyhook::MidHook::create(const_cast<uint8_t*>(base + 0x00D13AEAu), OnLineBufferLock, safetyhook::MidHook::StartDisabled);
      if (hook)
      {
         s.buffer_lock_hook = std::move(*hook);
         if (s.buffer_lock_hook.enable())
         {
            s.buffer_lock_hook_ok.store(true, std::memory_order_release);
            reshade::log::message(reshade::log::level::info, "Blue Reflection FramePacing: 2D line buffer lock hook active");
            return;
         }
         s.buffer_lock_hook = {};
      }
      reshade::log::message(reshade::log::level::warning, "Blue Reflection FramePacing: 2D line buffer lock hook failed");
   }

   inline void SamplePresentCallerRva(State& s, const void* direct_ret)
   {
      HMODULE exe = s.exe_mod.load(std::memory_order_relaxed);
      if (!exe) return;
      if (Hooks::IsAddressInModule(direct_ret, exe))
      {
         s.present_caller_rva.store(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(direct_ret) - reinterpret_cast<uintptr_t>(exe)), std::memory_order_relaxed);
         return;
      }
      // Present hook runs below ReShade, so walk a few stack frames to locate BLUE_REFLECTION.exe's caller RVA
      void* frames[16] = {};
      const USHORT captured = CaptureStackBackTrace(1, 16, frames, nullptr);
      for (USHORT i = 0; i < captured; ++i)
      {
         if (Hooks::IsAddressInModule(frames[i], exe))
         {
            s.present_caller_rva.store(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(frames[i]) - reinterpret_cast<uintptr_t>(exe)), std::memory_order_relaxed);
            return;
         }
      }
   }

   // Guard against DXGI Present -> Present1 internal delegation causing double pacing/waits
   inline thread_local int g_present_reentry_depth = 0;

   struct PresentReentryGuard
   {
      bool entered = false;
      PresentReentryGuard()
      {
         entered = (g_present_reentry_depth == 0);
         ++g_present_reentry_depth;
      }
      ~PresentReentryGuard()
      {
         --g_present_reentry_depth;
      }
   };

   inline void PreparePresent(IDXGISwapChain* sc, UINT& sync_interval, UINT& flags, const void* ret_addr, bool& out_wait_after)
   {
      out_wait_after = false;
      auto& s = Get();

      const bool is_test = (flags & DXGI_PRESENT_TEST) != 0;
      if (is_test)
      {
         flags &= ~DXGI_PRESENT_ALLOW_TEARING;
         return;
      }

      const UINT raw_sync = sync_interval;
      const uint32_t prev_raw_sync = s.raw_sync_interval.exchange(raw_sync, std::memory_order_relaxed);
      if (raw_sync >= 2u)
      {
         s.sync2_frames.fetch_add(1, std::memory_order_relaxed);
      }

      const uint32_t present_idx = s.total_presents.fetch_add(1, std::memory_order_relaxed);
      if (present_idx >= 30u)
      {
         TryInstallParticleFix(); // Both only do something once
         TryInstallBufferLockFix();
         SyncFastLoadingIcon(s); // Also follows the setting
      }
      if (present_idx == 0u || prev_raw_sync != raw_sync || (present_idx % 120u) == 0u)
      {
         SamplePresentCallerRva(s, ret_addr);
      }

      const PresentMode mode = FrameGeneration::IsActive() ? PresentMode::LowLatencyVSync : present_mode; // Generated frames need vsync
      if (mode == PresentMode::LowLatencyVSync)
      {
         s.next_frame_qpc = 0;
         sync_interval = (std::max)(raw_sync, 1u); // The game always asks for 1, it only sets its interval on startup
         flags &= ~DXGI_PRESENT_ALLOW_TEARING;
         // Rely on triple-buffered Flip Discard + IDXGIDevice1::SetMaximumFrameLatency(1) for low-latency VSync
         // without blocking on a DXGI waitable semaphore after Present.
         out_wait_after = false;
      }
      else if (mode == PresentMode::VrrTearingPaced)
      {
         float effective_fps = fps_limit;
         if (raw_sync >= 2u)
         {
            effective_fps = (effective_fps > 0.f) ? (std::min)(effective_fps, 30.0f) : 30.0f;
         }
         PacePrecisionFpsLimit(s, effective_fps);

         sync_interval = 0u;
         BOOL is_fullscreen = FALSE;
         if (sc) sc->GetFullscreenState(&is_fullscreen, nullptr);
         if ((flags & DXGI_PRESENT_TEST) == 0 && s.swapchain_has_tearing.load(std::memory_order_relaxed) && !is_fullscreen)
         {
            flags |= DXGI_PRESENT_ALLOW_TEARING;
         }
         else
         {
            flags &= ~DXGI_PRESENT_ALLOW_TEARING;
         }
      }
      else // PresentMode::GameDefault
      {
         s.next_frame_qpc = 0;
         if (sync_interval > 0u)
         {
            flags &= ~DXGI_PRESENT_ALLOW_TEARING;
         }
      }
   }

   inline void FinishPresent(HRESULT hr, bool wait_after, bool is_test)
   {
      if (is_test) return;
      auto& s = Get();
      if (wait_after && SUCCEEDED(hr) && hr != DXGI_STATUS_OCCLUDED)
      {
         HANDLE h = s.waitable_handle.load(std::memory_order_acquire);
         if (h)
         {
            WaitForSingleObjectEx(h, 1000, TRUE);
         }
      }
      RecordFrameTime(s);
   }

   inline HRESULT STDMETHODCALLTYPE HookedPresent(IDXGISwapChain* sc, UINT sync_interval, UINT flags)
   {
      auto& s = Get();
      PresentReentryGuard guard;
      if (!guard.entered || sc != s.active_swapchain.load(std::memory_order_acquire))
      {
         return s.present_hook.stdcall<HRESULT>(sc, sync_interval, flags);
      }

      const bool is_test = (flags & DXGI_PRESENT_TEST) != 0;
      bool wait_after = false;
      PreparePresent(sc, sync_interval, flags, _ReturnAddress(), wait_after);
      const auto present = [&](UINT interval, UINT present_flags) { return s.present_hook.stdcall<HRESULT>(sc, interval, present_flags); };
      if (!is_test && !FrameGeneration::IsActive()) FrameGeneration::OnInactive(sc);
      const HRESULT hr = !is_test && FrameGeneration::IsActive() ? FrameGeneration::PresentPair(sc, flags, cb_luma_global_settings.ScenePeakWhite, cb_luma_global_settings.UIPaperWhite, present) : present(sync_interval, flags);
      FinishPresent(hr, wait_after, is_test);
#if DEVELOPMENT
      if (!is_test) FrameGeneration::OnFramePresented(sc);
#endif
      return hr;
   }

   inline HRESULT STDMETHODCALLTYPE HookedPresent1(IDXGISwapChain1* sc, UINT sync_interval, UINT present_flags, const DXGI_PRESENT_PARAMETERS* present_parameters)
   {
      auto& s = Get();
      PresentReentryGuard guard;
      if (!guard.entered || static_cast<IDXGISwapChain*>(sc) != s.active_swapchain.load(std::memory_order_acquire))
      {
         return s.present1_hook.stdcall<HRESULT>(sc, sync_interval, present_flags, present_parameters);
      }

      const bool is_test = (present_flags & DXGI_PRESENT_TEST) != 0;
      bool wait_after = false;
      PreparePresent(static_cast<IDXGISwapChain*>(sc), sync_interval, present_flags, _ReturnAddress(), wait_after);
      const auto present = [&](UINT interval, UINT flags) { return s.present1_hook.stdcall<HRESULT>(sc, interval, flags, present_parameters); };
      if (!is_test && !FrameGeneration::IsActive()) FrameGeneration::OnInactive(sc);
      const HRESULT hr = !is_test && FrameGeneration::IsActive() ? FrameGeneration::PresentPair(sc, present_flags, cb_luma_global_settings.ScenePeakWhite, cb_luma_global_settings.UIPaperWhite, present) : present(sync_interval, present_flags);
      FinishPresent(hr, wait_after, is_test);
#if DEVELOPMENT
      if (!is_test) FrameGeneration::OnFramePresented(sc);
#endif
      return hr;
   }

   // The Steam overlay creates a D3D11.1 context state (since its update from 2026-12-21), and from then on the device of the game also answers as ID3D10Device.
   // RTSS (MSI Afterburner) then takes the game for a D3D10 one, and all of its screenshots are black. The game only uses D3D11, so nothing needs that answer
   inline HRESULT STDMETHODCALLTYPE HookedGetDevice(IDXGISwapChain* sc, REFIID riid, void** device)
   {
      if (device && (riid == __uuidof(ID3D10Device) || riid == __uuidof(ID3D10Device1)))
      {
         *device = nullptr;
         return E_NOINTERFACE;
      }
      return Get().get_device_hook.stdcall<HRESULT>(sc, riid, device);
   }

   inline uint32_t WINAPI HookedXInput13GetState(uint32_t user_index, void* state)
   {
      auto& s = Get();
      if (CameraTools::in_internal_xinput_poll)
         return s.xinput13_hook.stdcall<uint32_t>(user_index, state);

      constexpr uint32_t kErrorDeviceNotConnected = 1167u;
      if (user_index < 4u)
      {
#if DEVELOPMENT
         const bool bypass = VirtualPad::IsActive();
#else
         const bool bypass = false;
#endif
         if (!bypass)
         {
            const uint64_t now_ms = GetTickCount64();
            const uint64_t retry_at = s.xinput_retry_tick[user_index].load(std::memory_order_relaxed);
            if (retry_at != 0u && now_ms < retry_at)
            {
               s.xinput_cached_skips.fetch_add(1, std::memory_order_relaxed);
               return kErrorDeviceNotConnected;
            }
            const uint32_t res = s.xinput13_hook.stdcall<uint32_t>(user_index, state);
            if (res == 0u)
            {
               s.xinput_retry_tick[user_index].store(0u, std::memory_order_relaxed);
               // Mute all controller input to the game while FreeCam is active so the character never moves
               if (CameraTools::block_game_controller.load(std::memory_order_relaxed))
               {
                  if (!s.xinput_was_blocked.exchange(true, std::memory_order_relaxed))
                     s.xinput_block_seq.fetch_add(1, std::memory_order_relaxed);
                  if (state)
                  {
                     auto* bytes = static_cast<uint8_t*>(state);
                     const uint32_t pkt = 0x70000000u + s.xinput_block_seq.load(std::memory_order_relaxed);
                     std::memcpy(bytes, &pkt, 4);
                     std::memset(bytes + 4, 0, 12);
                  }
               }
               else if (s.xinput_was_blocked.load(std::memory_order_relaxed))
               {
                  s.xinput_was_blocked.store(false, std::memory_order_relaxed);
               }
            }
            else if (res == kErrorDeviceNotConnected)
            {
               // Stagger disconnected slots by slot * 250 ms initially (and after >200 ms stalls)
               // so all 4 disconnected slots never retry on the same frame.
               const uint64_t delay_ms = (retry_at == 0u || now_ms > retry_at + 200u) ? (1000u + uint64_t(user_index) * 250u) : 1000u;
               s.xinput_retry_tick[user_index].store(now_ms + delay_ms, std::memory_order_relaxed);
            }
            return res;
         }
      }
      return s.xinput13_hook.stdcall<uint32_t>(user_index, state);
   }

   struct SleepCallGuard
   {
      std::atomic<int>& counter;
      explicit SleepCallGuard(std::atomic<int>& c) : counter(c) { counter.fetch_add(1, std::memory_order_acquire); }
      ~SleepCallGuard() { counter.fetch_sub(1, std::memory_order_release); }
   };

   inline void WINAPI HookedSleep(DWORD dwMilliseconds)
   {
      const void* ret = _ReturnAddress();
      auto& s = Get();
      const SleepCallGuard guard(s.sleep_active_calls);
      HMODULE exe = s.exe_mod.load(std::memory_order_relaxed);
      if (exe && Hooks::IsAddressInModule(ret, exe))
      {
         s.sleep_calls.fetch_add(1, std::memory_order_relaxed);
         uint32_t prev = s.sleep_max_ms.load(std::memory_order_relaxed);
         while (dwMilliseconds > prev && !s.sleep_max_ms.compare_exchange_weak(prev, dwMilliseconds, std::memory_order_relaxed)) {}
         s.sleep_last_rva.store(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ret) - reinterpret_cast<uintptr_t>(exe)), std::memory_order_relaxed);
      }
      // Use unsafe_stdcall so SafetyHook's internal hook mutex is never held across the sleep duration
      // (blocking other threads calling Sleep or disabling the hook); teardown drains sleep_active_calls safely.
      s.sleep_hook.unsafe_stdcall<void>(dwMilliseconds);
   }

   inline HRESULT WINAPI HookedDwmGetCompositionTimingInfo(HWND hwnd, void* pTimingInfo)
   {
      const void* ret = _ReturnAddress();
      auto& s = Get();
      HMODULE exe = s.exe_mod.load(std::memory_order_relaxed);
      if (exe && Hooks::IsAddressInModule(ret, exe))
      {
         s.dwm_timing_calls.fetch_add(1, std::memory_order_relaxed);
         s.dwm_last_rva.store(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ret) - reinterpret_cast<uintptr_t>(exe)), std::memory_order_relaxed);
      }
      return s.dwm_timing_hook.stdcall<HRESULT>(hwnd, pTimingInfo);
   }

   inline void EnsureDiagnosticHooksLocked(State& s);

   inline void InstallNativeGameHooksLocked(State& s, IDXGISwapChain* native_sc)
   {
      if (native_sc && !s.present_hook)
      {
         void* fn_present = Hooks::GetVirtualFunction(native_sc, 8);
         if (fn_present)
         {
            auto h = safetyhook::InlineHook::create(fn_present, reinterpret_cast<void*>(&HookedPresent), safetyhook::InlineHook::StartDisabled);
            if (h)
            {
               s.present_hook = std::move(*h);
               if (s.present_hook.enable())
                  s.present_hook_ok.store(true, std::memory_order_release);
               else
                  s.present_hook = {};
            }
         }
      }

      if (native_sc && !s.get_device_hook)
      {
         if (void* fn_get_device = Hooks::GetVirtualFunction(native_sc, 7))
         {
            auto h = safetyhook::InlineHook::create(fn_get_device, reinterpret_cast<void*>(&HookedGetDevice), safetyhook::InlineHook::StartDisabled);
            if (h)
            {
               s.get_device_hook = std::move(*h);
               if (!s.get_device_hook.enable())
                  s.get_device_hook = {};
            }
         }
      }

      if (native_sc && !s.present1_hook)
      {
         com_ptr<IDXGISwapChain1> sc1;
         if (SUCCEEDED(native_sc->QueryInterface(IID_PPV_ARGS(&sc1))) && sc1)
         {
            void* fn_present1 = Hooks::GetVirtualFunction(sc1.get(), 22);
            if (fn_present1)
            {
               auto h = safetyhook::InlineHook::create(fn_present1, reinterpret_cast<void*>(&HookedPresent1), safetyhook::InlineHook::StartDisabled);
               if (h)
               {
                  s.present1_hook = std::move(*h);
                  if (s.present1_hook.enable())
                     s.present1_hook_ok.store(true, std::memory_order_release);
                  else
                     s.present1_hook = {};
               }
            }
         }
      }

      HMODULE exe = GetModuleHandleW(L"BLUE_REFLECTION.exe");
      s.exe_mod.store(exe, std::memory_order_release);
      if (!exe) return;

      if (!s.xinput13_hook)
      {
         if (HMODULE m13 = GetModuleHandleW(L"XINPUT1_3.dll"))
         {
            void* fn = reinterpret_cast<void*>(GetProcAddress(m13, MAKEINTRESOURCEA(2)));
            if (!fn) fn = reinterpret_cast<void*>(GetProcAddress(m13, "XInputGetState"));
            if (fn)
            {
               auto h = safetyhook::InlineHook::create(fn, reinterpret_cast<void*>(&HookedXInput13GetState), safetyhook::InlineHook::StartDisabled);
               if (h)
               {
                  s.xinput13_hook = std::move(*h);
                  if (s.xinput13_hook.enable())
                     s.xinput_hook_ok.store(true, std::memory_order_release);
                  else
                     s.xinput13_hook = {};
               }
            }
         }
      }

      if (enable_diagnostic_hooks)
      {
         EnsureDiagnosticHooksLocked(s);
      }
   }

   inline void EnsureDiagnosticHooksLocked(State& s)
   {
      if (!s.sleep_hook)
      {
         if (HMODULE k32 = GetModuleHandleW(L"kernel32.dll"))
         {
            if (void* fn = reinterpret_cast<void*>(GetProcAddress(k32, "Sleep")))
            {
               auto h = safetyhook::InlineHook::create(fn, reinterpret_cast<void*>(&HookedSleep), safetyhook::InlineHook::StartDisabled);
               if (h)
               {
                  s.sleep_hook = std::move(*h);
                  s.sleep_hook_ok.store(true, std::memory_order_release);
                  if (enable_diagnostic_hooks) Hooks::SetEnabled(s.sleep_hook, true);
               }
            }
         }
      }

      if (!s.dwm_timing_hook)
      {
         if (HMODULE dwm = GetModuleHandleW(L"dwmapi.dll"))
         {
            if (void* fn = reinterpret_cast<void*>(GetProcAddress(dwm, "DwmGetCompositionTimingInfo")))
            {
               auto h = safetyhook::InlineHook::create(fn, reinterpret_cast<void*>(&HookedDwmGetCompositionTimingInfo), safetyhook::InlineHook::StartDisabled);
               if (h)
               {
                  s.dwm_timing_hook = std::move(*h);
                  s.dwm_hook_ok.store(true, std::memory_order_release);
                  if (enable_diagnostic_hooks) Hooks::SetEnabled(s.dwm_timing_hook, true);
               }
            }
         }
      }
   }
#endif

   inline void SetDiagnosticHooksEnabled(bool enabled)
   {
      enable_diagnostic_hooks = enabled;
#if ENABLE_SAFETYHOOK
      auto& s = Get();
      const std::lock_guard lock(s.init_mutex);
      if (enabled) EnsureDiagnosticHooksLocked(s);
      if (s.sleep_hook) Hooks::SetEnabled(s.sleep_hook, enabled);
      if (s.dwm_timing_hook) Hooks::SetEnabled(s.dwm_timing_hook, enabled);
#endif
   }

   inline void OnInitSwapchain(reshade::api::swapchain* swapchain)
   {
      if (!swapchain) return;
      auto* native_sc = reinterpret_cast<IDXGISwapChain*>(swapchain->get_native());
      if (!native_sc) return;

      DXGI_SWAP_CHAIN_DESC desc = {};
      if (FAILED(native_sc->GetDesc(&desc))) return;

      // Strictly gate ALL pacing, VSync, limiter, and native hooks on the real game window
      if (!WindowFix::IsGameWindow(desc.OutputWindow)) return;

      EnsureTimerResolution();

      auto& s = Get();
      const std::lock_guard lock(s.init_mutex);

      s.swapchain_buffers.store(desc.BufferCount, std::memory_order_relaxed);
      s.swapchain_flags.store(desc.Flags, std::memory_order_relaxed);
      const bool tearing_ok = IsAllowTearingSupported();
      const bool has_tearing = (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
      const bool has_waitable = (desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0;
      s.tearing_supported.store(tearing_ok, std::memory_order_relaxed);
      s.swapchain_has_tearing.store(has_tearing, std::memory_order_relaxed);

      const bool same_sc = (s.active_swapchain.load(std::memory_order_acquire) == native_sc);
      if (!same_sc)
      {
         HANDLE old_h = s.waitable_handle.exchange(nullptr, std::memory_order_acq_rel);
         if (old_h) CloseHandle(old_h);
         s.active_swapchain.store(native_sc, std::memory_order_release);
      }

      bool waitable_ready = false;
      if (has_waitable)
      {
         com_ptr<IDXGISwapChain2> sc2;
         if (SUCCEEDED(native_sc->QueryInterface(IID_PPV_ARGS(&sc2))) && sc2)
         {
            sc2->SetMaximumFrameLatency(1);
            HANDLE cur_h = s.waitable_handle.load(std::memory_order_acquire);
            if (!cur_h)
            {
               cur_h = sc2->GetFrameLatencyWaitableObject();
               s.waitable_handle.store(cur_h, std::memory_order_release);
            }
            waitable_ready = (cur_h != nullptr);
         }
      }
      else
      {
         HANDLE old_h = s.waitable_handle.exchange(nullptr, std::memory_order_acq_rel);
         if (old_h) CloseHandle(old_h);
      }
      s.waitable_active.store(waitable_ready, std::memory_order_relaxed);
      s.next_frame_qpc = 0;

#if ENABLE_SAFETYHOOK
      InstallNativeGameHooksLocked(s, native_sc);
#endif

      char msg[256];
      snprintf(msg, sizeof(msg),
         "Blue Reflection FramePacing: swapchain buffers=%u flags=0x%X tearing_support=%d sc_tearing=%d waitable=%d hooks(P=%d P1=%d XI=%d)",
         desc.BufferCount, desc.Flags, int(tearing_ok), int(has_tearing), int(waitable_ready),
         int(s.present_hook_ok.load()), int(s.present1_hook_ok.load()), int(s.xinput_hook_ok.load()));
      reshade::log::message(reshade::log::level::info, msg);
   }

   inline void OnDestroySwapchain(reshade::api::swapchain* swapchain, bool resize)
   {
      if (resize || !swapchain) return;
      auto* native_sc = reinterpret_cast<IDXGISwapChain*>(swapchain->get_native());
      auto& s = Get();
      const std::lock_guard lock(s.init_mutex);
      if (native_sc && s.active_swapchain.load(std::memory_order_acquire) == native_sc)
      {
         s.active_swapchain.store(nullptr, std::memory_order_release);
         HANDLE h = s.waitable_handle.exchange(nullptr, std::memory_order_acq_rel);
         if (h) CloseHandle(h);
         s.waitable_active.store(false, std::memory_order_relaxed);
         s.next_frame_qpc = 0;
      }
   }

   inline void OnPresent()
   {
#if ENABLE_SAFETYHOOK
      auto& s = Get();
      const uint32_t count = s.on_present_count.fetch_add(1, std::memory_order_relaxed) + 1u;
      if (count >= 30u || s.total_presents.load(std::memory_order_relaxed) >= 30u)
      {
         TryInstallParticleFix(); // Both only do something once
         TryInstallBufferLockFix();
      }
#endif
   }

   inline void OnMapResource(reshade::api::resource res, bool is_tex, reshade::api::map_access access)
   {
      if (access != reshade::api::map_access::read_only && access != reshade::api::map_access::read_write)
         return;

      auto& s = Get();
      if (tls_map_start_qpc != 0)
      {
         const int64_t us = (QpcNow() - tls_map_start_qpc) * 1000000ll / EnsureQpcFreq(s);
         tls_map_start_qpc = 0;
         if (!is_tex && us > 0) GetHitchCounters().game_map_us.fetch_add(uint32_t((std::min)(us, 10000000ll)), std::memory_order_relaxed);
      }
      s.staging_read_maps.fetch_add(1, std::memory_order_relaxed);
      if (is_tex)
         s.read_map_tex.fetch_add(1, std::memory_order_relaxed);
      else
         s.read_map_buf.fetch_add(1, std::memory_order_relaxed);

      if (access == reshade::api::map_access::read_write)
         s.read_map_rw.fetch_add(1, std::memory_order_relaxed);

      bool is_4b_staging = false;
      if (!is_tex && res.handle != 0)
      {
         com_ptr<ID3D11Buffer> buf;
         auto* d3d_res = reinterpret_cast<ID3D11Resource*>(res.handle);
         if (SUCCEEDED(d3d_res->QueryInterface(IID_PPV_ARGS(&buf))) && buf)
         {
            D3D11_BUFFER_DESC bd = {};
            buf->GetDesc(&bd);
            if (bd.ByteWidth == 4u && bd.Usage == D3D11_USAGE_STAGING)
            {
               is_4b_staging = true;
            }
         }
      }

      // Other reads only fill the call stack in until the first one of 4 bytes, so they never hide its caller
      const uint32_t count_4b = is_4b_staging ? s.read_map_buf_4b_staging.fetch_add(1, std::memory_order_relaxed) + 1u : 0u;
      if (is_4b_staging ? (count_4b <= 8u || (count_4b & 255u) == 0u) : (s.read_map_buf_4b_staging.load(std::memory_order_relaxed) == 0u && s.read_map_rvas[0].load(std::memory_order_relaxed) == 0u))
      {
         HMODULE exe = s.exe_mod.load(std::memory_order_relaxed);
         if (!exe)
         {
            exe = GetModuleHandleW(L"BLUE_REFLECTION.exe");
            if (exe) s.exe_mod.store(exe, std::memory_order_release);
         }
         if (exe)
         {
            void* frames[24] = {}; // Enough to get through ReShade and add-ons
            const USHORT captured = CaptureStackBackTrace(0, USHORT(std::size(frames)), frames, nullptr);
            size_t found = 0;
            const uintptr_t base_addr = reinterpret_cast<uintptr_t>(exe);
            for (USHORT i = 0; i < captured && found < s.read_map_rvas.size(); ++i)
            {
               if (Hooks::IsAddressInModule(frames[i], exe))
                  s.read_map_rvas[found++].store(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(frames[i]) - base_addr), std::memory_order_relaxed);
            }
            if (found > 0)
               for (; found < s.read_map_rvas.size(); ++found) s.read_map_rvas[found].store(0u, std::memory_order_relaxed);
         }
      }
   }

   inline void OnMapResource(reshade::api::map_access access)
   {
      OnMapResource({ 0 }, false, access);
   }

   inline void ResetProbeCounters()
   {
      auto& s = Get();
      s.sync2_frames.store(0, std::memory_order_relaxed);
      s.sleep_calls.store(0, std::memory_order_relaxed);
      s.sleep_max_ms.store(0, std::memory_order_relaxed);
      s.sleep_last_rva.store(0, std::memory_order_relaxed);
      s.dwm_timing_calls.store(0, std::memory_order_relaxed);
      s.dwm_last_rva.store(0, std::memory_order_relaxed);
      s.staging_read_maps.store(0, std::memory_order_relaxed);
      s.read_map_buf.store(0, std::memory_order_relaxed);
      s.read_map_tex.store(0, std::memory_order_relaxed);
      s.read_map_rw.store(0, std::memory_order_relaxed);
      s.read_map_buf_4b_staging.store(0, std::memory_order_relaxed);
      for (auto& rva : s.read_map_rvas) rva.store(0, std::memory_order_relaxed);
      s.particle_stalls_avoided.store(0, std::memory_order_relaxed);
      s.buffer_stalls_avoided.store(0, std::memory_order_relaxed);
      s.xinput_cached_skips.store(0, std::memory_order_relaxed);
      s.ft_write_count.store(0, std::memory_order_relaxed);
      s.cached_avg_ms.store(0.f, std::memory_order_relaxed);
      s.cached_p99_ms.store(0.f, std::memory_order_relaxed);
      s.cached_max_ms.store(0.f, std::memory_order_relaxed);
      s.cached_jitter_ms.store(0.f, std::memory_order_relaxed);
      const std::lock_guard lock(s.hitch_mutex);
      s.hitch_write_count = 0;
      s.hitch_stats = {};
   }

   inline void Shutdown(bool process_terminating = false)
   {
      if (process_terminating) return;
      auto& s = Get();
      const std::lock_guard lock(s.init_mutex);

      s.active_swapchain.store(nullptr, std::memory_order_release);
#if ENABLE_SAFETYHOOK
      if (s.particle_slot23_pre_hook) (void)s.particle_slot23_pre_hook.disable();
      if (s.particle_slot24_pre_hook) (void)s.particle_slot24_pre_hook.disable();
      if (s.particle_buflock_map_hook) (void)s.particle_buflock_map_hook.disable();
      if (s.particle_slot23_post_hook) (void)s.particle_slot23_post_hook.disable();
      if (s.particle_slot24_post_hook) (void)s.particle_slot24_post_hook.disable();
      if (s.buffer_lock_hook) (void)s.buffer_lock_hook.disable();
      const uint64_t deadline = GetTickCount64() + 50u;
      while ((s.particle_active_calls.load(std::memory_order_acquire) != 0u || s.buffer_lock_active_calls.load(std::memory_order_acquire) != 0u) && GetTickCount64() < deadline)
         Sleep(0);
      s.buffer_lock_hook = {};
      s.particle_slot23_pre_hook = {};
      s.particle_slot23_post_hook = {};
      s.particle_slot24_pre_hook = {};
      s.particle_slot24_post_hook = {};
      s.particle_buflock_map_hook = {};

      s.present_hook = {};
      s.present1_hook = {};
      s.get_device_hook = {};
      s.xinput13_hook = {};
      if (s.sleep_hook)
      {
         (void)s.sleep_hook.disable();
         const uint64_t sleep_deadline = GetTickCount64() + 50u;
         while (s.sleep_active_calls.load(std::memory_order_acquire) > 0 && GetTickCount64() < sleep_deadline)
            SwitchToThread();
         // Only release the trampoline if no sleeping threads remain inside HookedSleep
         if (s.sleep_active_calls.load(std::memory_order_acquire) == 0)
            s.sleep_hook = {};
      }
      s.dwm_timing_hook = {};
#endif
      s.loading_icon_blocked.store(true, std::memory_order_release);
      if (s.loading_icon_applied.exchange(false, std::memory_order_acq_rel))
      {
         if (HMODULE exe = GetModuleHandleW(L"BLUE_REFLECTION.exe"))
            WriteLoadingIconDelay(reinterpret_cast<uintptr_t>(exe), kLoadingIconDelayFast, kLoadingIconDelayOriginal);
      }
      s.particle_hook_ok.store(false, std::memory_order_relaxed);
      s.buffer_lock_hook_ok.store(false, std::memory_order_relaxed);
      s.present_hook_ok.store(false, std::memory_order_relaxed);
      s.present1_hook_ok.store(false, std::memory_order_relaxed);
      s.xinput_hook_ok.store(false, std::memory_order_relaxed);
      s.sleep_hook_ok.store(false, std::memory_order_relaxed);
      s.dwm_hook_ok.store(false, std::memory_order_relaxed);

      HANDLE wh = s.waitable_handle.exchange(nullptr, std::memory_order_acq_rel);
      if (wh && !process_terminating) CloseHandle(wh);
      s.waitable_active.store(false, std::memory_order_relaxed);

      if (s.wait_timer)
      {
         if (!process_terminating) CloseHandle(s.wait_timer);
         s.wait_timer = nullptr;
      }

      if (s.timer_period_active && s.time_end_period)
      {
         s.time_end_period(1);
         s.timer_period_active = false;
      }
      if (s.winmm_dll && !process_terminating)
      {
         FreeLibrary(s.winmm_dll);
         s.winmm_dll = nullptr;
         s.time_end_period = nullptr;
      }
   }

   inline void OnProcessDetach(bool process_terminating = false)
   {
      Shutdown(process_terminating);
   }

   inline void LoadConfigs(reshade::api::effect_runtime* runtime = nullptr)
   {
      int mode_val = static_cast<int>(present_mode);
      if (reshade::get_config_value(runtime, NAME, "FramePacingPresentMode", mode_val))
      {
         if (mode_val >= 0 && mode_val <= 2)
            present_mode = static_cast<PresentMode>(mode_val);
      }
      reshade::get_config_value(runtime, NAME, "FramePacingFpsLimit", fps_limit);
      if (fps_limit > 0.f && fps_limit < 30.f) fps_limit = 30.f;
      if (fps_limit > 240.f) fps_limit = 240.f;
      reshade::get_config_value(runtime, NAME, "BufferLockNoStall", buffer_lock_no_stall);
      reshade::get_config_value(runtime, NAME, "FastLoadingIcon", fast_loading_icon);
   }

   inline void DrawImGuiSettings(reshade::api::effect_runtime* runtime = nullptr)
   {
      int mode_idx = static_cast<int>(present_mode);
      if (ImGui::Combo("Present Mode", &mode_idx, "Low-Latency VSync (Recommended)\0VRR / Tearing + Precision Limiter\0Game Default\0"))
      {
         present_mode = static_cast<PresentMode>(mode_idx);
         Get().next_frame_qpc = 0;
         reshade::set_config_value(runtime, NAME, "FramePacingPresentMode", mode_idx);
      }
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip(
            "Low-Latency VSync: SyncInterval=1, triple buffering (3 buffers), and MaxFrameLatency=1 for ultra-even frame pacing with minimal input lag.\n"
            "VRR / Tearing + Precision Limiter: SyncInterval=0 with guarded ALLOW_TEARING and high-resolution waitable timer + spin-tail FPS cap.\n"
            "Game Default: Passes the game's Present arguments through untouched.");
      }

      if (present_mode == PresentMode::VrrTearingPaced)
      {
         ImGui::Indent();
         const char* fmt = (fps_limit < 1.f) ? "Unlimited" : "%.0f FPS";
         if (ImGui::SliderFloat("FPS Limit", &fps_limit, 0.f, 240.f, fmt))
         {
            if (fps_limit > 0.f && fps_limit < 15.f) fps_limit = 0.f;
            else if (fps_limit >= 15.f && fps_limit < 30.f) fps_limit = 30.f;
            else fps_limit = std::round(fps_limit);
            Get().next_frame_qpc = 0;
            reshade::set_config_value(runtime, NAME, "FramePacingFpsLimit", fps_limit);
         }
         if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
         {
            ImGui::SetTooltip("Precision frame rate cap used in VRR / Tearing mode (0 = Unlimited, 30..240 FPS).");
         }
         DrawResetButton(fps_limit, 60.f, "FramePacingFpsLimit", runtime);
         ImGui::Unindent();
      }

      if (ImGui::Checkbox("Faster Loading Icon", &fast_loading_icon))
      {
         reshade::set_config_value(runtime, NAME, "FastLoadingIcon", fast_loading_icon);
      }
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Shows the game's loading icon after a quarter of a second instead of a full second, so short loads between rooms don't look like a freeze.");
      }

      const auto& s = Get();
      const float avg = s.cached_avg_ms.load(std::memory_order_relaxed);
      if (avg > 0.01f)
      {
         ImGui::TextDisabled("Pacing: %.2f ms avg (%.1f FPS) | p99 %.2f ms | jitter %.2f ms | %u buf | Waitable:%s | Tearing:%s",
            avg, 1000.f / avg,
            s.cached_p99_ms.load(std::memory_order_relaxed),
            s.cached_jitter_ms.load(std::memory_order_relaxed),
            s.swapchain_buffers.load(std::memory_order_relaxed),
            s.waitable_active.load(std::memory_order_relaxed) ? "ON" : "OFF",
            s.swapchain_has_tearing.load(std::memory_order_relaxed) ? "ON" : "OFF");
      }
   }

   inline void DrawImGuiDevTelemetry()
   {
      auto& s = Get();
      const TelemetryStats st = ComputeFrameTimeStats();
      ImGui::Separator();
      ImGui::TextUnformatted("Frame Pacing & Sync Probe Telemetry");
      ImGui::Text("Hooks: Present=%d Present1=%d XInput1_3=%d Sleep=%d(%s) DwmTiming=%d(%s)",
         int(s.present_hook_ok.load()), int(s.present1_hook_ok.load()), int(s.xinput_hook_ok.load()),
         int(s.sleep_hook_ok.load()), enable_diagnostic_hooks ? "on" : "off",
         int(s.dwm_hook_ok.load()), enable_diagnostic_hooks ? "on" : "off");
      ImGui::Text("Swapchain: %u buffers, flags=0x%X, tearing_support=%d, sc_tearing=%d, waitable=%d",
         s.swapchain_buffers.load(), s.swapchain_flags.load(),
         int(s.tearing_supported.load()), int(s.swapchain_has_tearing.load()), int(s.waitable_active.load()));
      ImGui::Text("Present: raw_sync=%u, sync2_frames=%u, caller=BLUE_REFLECTION.exe+0x%X",
         s.raw_sync_interval.load(), s.sync2_frames.load(), s.present_caller_rva.load());
      ImGui::Text("Frametime (%u frames): avg=%.2f ms (%.1f FPS), p99=%.2f ms, max=%.2f ms, jitter=%.2f ms",
         st.sample_count, st.avg_ms, st.avg_ms > 0.01f ? (1000.f / st.avg_ms) : 0.f,
         st.p99_ms, st.max_ms, st.jitter_ms);
      ImGui::Text("CPU/Sync probe: Sleep=%u (max %u ms, last +0x%X) | DwmTiming=%u (last +0x%X)",
         s.sleep_calls.load(), s.sleep_max_ms.load(), s.sleep_last_rva.load(),
         s.dwm_timing_calls.load(), s.dwm_last_rva.load());
      ImGui::Text("Staging read maps: %u (buf=%u tex=%u rw=%u 4B=%u rva=+0x%X/+0x%X/+0x%X/+0x%X) | XInput1_3 skips: %u",
         s.staging_read_maps.load(), s.read_map_buf.load(), s.read_map_tex.load(), s.read_map_rw.load(),
         s.read_map_buf_4b_staging.load(), s.read_map_rvas[0].load(), s.read_map_rvas[1].load(), s.read_map_rvas[2].load(), s.read_map_rvas[3].load(),
         s.xinput_cached_skips.load());
      ImGui::Text("Particle readback hook: %d (%s) | stalls avoided: %u",
         int(s.particle_hook_ok.load()), particle_nonblocking_readback ? "on" : "off",
         s.particle_stalls_avoided.load());
      ImGui::Text("2D line buffer lock hook: %d (%s) | stalls avoided: %u",
         int(s.buffer_lock_hook_ok.load()), buffer_lock_no_stall ? "on" : "off",
         s.buffer_stalls_avoided.load());
      ImGui::Text("Loading icon delay: %s%s", s.loading_icon_applied.load() ? "0.25 s" : "1.0 s (original)", s.loading_icon_blocked.load() ? ", patch blocked" : "");

      HitchEvent hitches[8];
      uint32_t hitch_count = 0;
      const HitchStats hs = GetHitches(hitches, uint32_t(std::size(hitches)), &hitch_count);
      ImGui::Text("Hitches: %u >= 25 ms, %u >= 50 ms (worst %.1f ms) | load stalls >= 500 ms: %u (worst %.1f ms)",
         hs.hitch_count_25ms, hs.hitch_count_50ms, hs.worst_hitch_ms, hs.load_stall_count, hs.worst_load_ms);
      for (uint32_t i = 0; i < hitch_count; ++i)
      {
         const HitchEvent& e = hitches[i];
         ImGui::Text("  #%u %.1f ms%s: blas=%u tex=%u uv=%u readback=%u KB releases=%u shaders=%u ramps=%u exec_wait=%.2f ms cap_wait=%.2f ms alloc_wait=%.2f ms so_gs=%u game_map=%.2f ms tid=%u",
            e.frame_idx, e.dt_ms, e.is_load_stall ? " (load)" : "", e.blas, e.tex, e.uv, e.readback_kb, e.releases, e.shaders, e.ramps, e.exec_wait_ms, e.cap_wait_ms, e.alloc_wait_ms, e.so_gs, e.game_map_ms, e.tid);
      }

      bool diag = enable_diagnostic_hooks;
      if (ImGui::Checkbox("Diagnostic Hooks (Sleep + DwmGetCompositionTimingInfo)", &diag))
      {
         SetDiagnosticHooksEnabled(diag);
      }
      ImGui::SameLine();
      if (ImGui::SmallButton("Reset Probe Counters"))
      {
         ResetProbeCounters();
      }
   }
}
