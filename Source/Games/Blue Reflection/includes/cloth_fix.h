#pragma once

#include "render_scale.h"

#include <safetyhook.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

// Framerate-independent character physics for Blue Reflection (2017 DX11).
//
// All four active character physics systems in the game had framerate-dependent defects that made skirts, hair,
// ribbons, ponytails, and swing bones noticeably stiffer/heavier at 60 fps and above (and worse at 90-144+ fps):
//
//  1. ktgl::CVerletClothObject (hair strands & chest ribbons, 0x00B3A7FF):
//     Originally capped at 1 fixed 60 Hz substep per rendered frame, causing slow motion below 60 fps and catch-up
//     bursts above 60 Hz. Raised to 4 substeps/frame (full speed down to the engine's 15 fps / 66.7 ms dt clamp) and
//     restored to 1 dynamically when disabled or shut down.
//
//  2. ktgl::CClothBaseObject::PrepFrame (0x00B19D80 — shared by skirts CClothObject, hair CVerletClothObject,
//     and ponytails CPonytailObject):
//     (a) Ran BEFORE the 60 Hz fixed-step accumulator check and unconditionally overwrote prev_root_matrix / prev_vel.
//         Above 60 fps, frames with steps == 0 (50% at 120 fps, 58% at 144 fps) silently discarded root acceleration
//         and hip-sway impulses. We now defer PrepFrame across steps == 0 frames and pass the true accumulated dt on
//         the frame that actually simulates (with frame-age expiry so culled/paused objects never inject stale time).
//     (b) Its default soft acceleration limiter (1 / (1 + |a| / 7200 cm/s^2), 1 / (1 + |a_ang| / 125.66 rad/s^2))
//         crushed discrete start/stop/turn impulses proportional to 1 / dt = FPS (~2-3x less skirt/hair follow-through
//         at 60-120 fps than at 15-30 fps). We scale those per-instance squared limits relative to the 30 fps console
//         reference (ref_dt = 1/30 s) and also keep the hard teleport-reset threshold anchored at <= 1/60 s so fast
//         frames never falsely reset cloth while genuine teleports still reset cleanly.
//
//  3. ktgl::CSwingStd (second-order damped spring modes: Mode 8 bust at 0x00EED4A0, Mode 7 at 0x00EEEC20, and
//     Mode 9 point 1 at 0x00EEDDB0; plus low-FPS substepping in CSwingParam::Update at 0x00EEC050):
//     Second-order modes ran once per rendered frame with flat per-frame damping (0.75^FPS/s -> 3x stiffer at 60 fps,
//     6x at 120 fps), and Modes 8 & 9 omitted * dt on their primary spring force. We normalize those spring forces by
//     dt / ref_dt, normalize per-frame damping with pow(damp, dt / ref_dt) / 1.001f, preserve Mode 9's negative-
//     feedback second point (which is already first-order framerate-independent), leave first-order Modes 3/4/6
//     faithful to the 30 fps reference, and substep CSwingParam::Update when dt > ref_dt (< 28.6 fps).
//
//  4. CSwingStd wind ring buffers (0x00EEA7E7, 0x00EEB4F9):
//     Writer computed step count as (int)((dt + 0.001) * 60), which truncated to 0 above ~63.8 fps and froze wind
//     propagation. Replaced writer with fractional 60 Hz accumulation (skipping forced 0.001 s pause frames) and
//     locked reader head [param+0x8C] directly to writer head [root+0x25B0] so warm-ups, pauses, substeps, and
//     Mode 6/9 double-reads can never desync the delay buffer.
namespace ClothFix
{
   inline bool enabled = true;

   // Reference console timestep (30 fps) for soft-limiter & second-order swing physics normalization
   constexpr float kRefDt = 1.0f / 30.0f;
   constexpr float kClothStepDt = 1.0f / 60.0f;

   // Byte-verified RVAs in BLUE_REFLECTION.exe
   constexpr uint32_t kVerletLimitSite    = 0x00B3A7FFu; // mov edi, 1; movaps xmm11, xmm7
   constexpr uint8_t  kVerletOrigSteps    = 1u;
   constexpr uint8_t  kVerletMostSteps    = 4u;          // Down to 15 fps (engine clamps dt at 66.7 ms)

   constexpr uint32_t kPrepFrameRva       = 0x00B19D80u;
   constexpr uint32_t kClothDtorRva       = 0x00B179B0u;
   constexpr uint32_t kClothIdleRva       = 0x00B1A880u;

   constexpr uint32_t kSwingUpdateRva     = 0x00EEC050u;
   constexpr uint32_t kMode38SpringRva    = 0x00EED77Au;
   constexpr uint32_t kMode38Damp8Rva     = 0x00EEDCD6u;
   constexpr uint32_t kMode47Damp7Rva     = 0x00EEF655u;
   constexpr uint32_t kMode69Spring1Rva   = 0x00EEE1E1u;
   constexpr uint32_t kMode69Damp9Rva     = 0x00EEEA8Fu;
   constexpr uint32_t kMode69PostRva      = 0x00EEEB43u;
   constexpr uint32_t kSetWindTicksRva    = 0x00EEA7E7u;
   constexpr uint32_t kParamWindTicksRva  = 0x00EEB4F9u;

   // CClothBaseObject subclass vtable RVAs -> fixed-step accumulator offsets
   constexpr uintptr_t kVtSkinnedCloth    = 0x013FD130u; // accum +0x178
   constexpr uintptr_t kVtCloth           = 0x013FD270u; // accum +0x1A8 (mode +0xC0 != 0 && != 1)
   constexpr uintptr_t kVtPonytail        = 0x013FD2A0u; // accum +0x16C
   constexpr uintptr_t kVtVerletCloth     = 0x013FD2D0u; // accum +0x178
   constexpr uintptr_t kVtVerletPonytail  = 0x013FD2F8u; // accum +0x16C

   constexpr size_t   kMaxTrackedEntries  = 4096u;
   constexpr uint64_t kMaxPendingFrameAge = 3u;
   constexpr uint32_t kMaxInstallTries    = 120u;

   using FnPrepFrame = uint8_t(__fastcall*)(uint8_t* self, void* out_frame_data, float dt, float inv_dt, void* bone_ctx, uint8_t* out_reset);
   using FnSwingParamUpdate = void(__fastcall*)(
      uint8_t* self, float dt, float scale, uint8_t is_reset,
      float* bone_mat, const float* parent_mat, float* pos, float* vel_old,
      float* vel, uint8_t* reset_ptr, const float* bind_mat);

   struct PendingClothDt
   {
      float dt = 0.f;
      uint64_t frame = 0u;
   };

   struct State
   {
      uintptr_t exe_base = 0;
      uint8_t* verlet_patch_addr = nullptr;
      bool verlet_currently_patched = false;
      uint32_t tries = 0;
      bool install_done = false;
      std::string status = "Waiting for game code...";
      std::string failed_hooks;

      safetyhook::InlineHook prep_frame_hook;
      safetyhook::MidHook cloth_dtor_hook;
      safetyhook::MidHook cloth_idle_hook;

      safetyhook::InlineHook swing_update_hook;
      safetyhook::MidHook mode38_spring_hook;
      safetyhook::MidHook mode38_damp8_hook;
      safetyhook::MidHook mode47_damp7_hook;
      safetyhook::MidHook mode69_spring1_hook;
      safetyhook::MidHook mode69_damp9_hook;
      safetyhook::MidHook mode69_post_hook;

      safetyhook::MidHook set_wind_hook;
      safetyhook::MidHook param_wind_hook;

      std::mutex cloth_mutex;
      std::unordered_map<uintptr_t, PendingClothDt> pending_cloth_dt;

      std::mutex wind_mutex;
      std::unordered_map<uintptr_t, float> wind_root_frac;
   };

   inline State& Get()
   {
      static State& s = *new State();
      return s;
   }

   inline std::atomic<bool> active = true;
   inline std::atomic<bool> verlet_cap_ok = false;
   inline std::atomic<bool> prep_frame_ok = false;
   inline std::atomic<bool> swing_hooks_ok = false;
   inline std::atomic<bool> wind_hooks_ok = false;
   inline std::atomic<uint32_t> active_calls = 0;
   inline std::atomic<uint64_t> present_frame = 0;

   // Diagnostics & telemetry
   inline std::atomic<uint64_t> prep_calls = 0;
   inline std::atomic<uint64_t> prep_deferred = 0;
   inline std::atomic<uint64_t> prep_scaled = 0;
   inline std::atomic<uint64_t> swing_mode8_calls = 0;
   inline std::atomic<uint64_t> swing_mode7_calls = 0;
   inline std::atomic<uint64_t> swing_mode9_calls = 0;
   inline std::atomic<uint64_t> swing_substeps = 0;
   inline std::atomic<uint64_t> wind_ticks_fixed = 0;
   inline std::atomic<float> last_cloth_dt_ms = 0.f;
   inline std::atomic<float> last_swing_dt_ms = 0.f;
   inline std::atomic<uint32_t> tracked_cloth_count = 0;

   struct ActiveCallGuard
   {
      ActiveCallGuard() { active_calls.fetch_add(1, std::memory_order_acquire); }
      ~ActiveCallGuard() { active_calls.fetch_sub(1, std::memory_order_release); }
   };

   inline bool Matches(const uint8_t* addr, const uint8_t* expected, size_t len)
   {
      return RenderScale::Matches(addr, expected, len);
   }

   inline void RecordHookFailure(const char* name)
   {
      auto& f = Get().failed_hooks;
      if (!f.empty()) f += ',';
      f += name;
   }

   // Create disabled, assign into slot first, then enable — eliminates the race window between activation and slot storage
   inline bool InstallMidHook(safetyhook::MidHook& slot, uint8_t* target, safetyhook::MidHookFn fn, const char* name)
   {
      auto res = safetyhook::MidHook::create(target, fn, safetyhook::MidHook::StartDisabled);
      if (!res)
      {
         RecordHookFailure(name);
         return false;
      }
      slot = std::move(*res);
      if (!slot.enable())
      {
         slot = {};
         RecordHookFailure(name);
         return false;
      }
      return true;
   }

   template <typename Fn>
   inline bool InstallInlineHook(safetyhook::InlineHook& slot, uint8_t* target, Fn fn, const char* name)
   {
      auto res = safetyhook::InlineHook::create(target, reinterpret_cast<void*>(fn), safetyhook::InlineHook::StartDisabled);
      if (!res)
      {
         RecordHookFailure(name);
         return false;
      }
      slot = std::move(*res);
      if (!slot.enable())
      {
         slot = {};
         RecordHookFailure(name);
         return false;
      }
      return true;
   }

   inline bool SyncVerletCap(bool want_patched)
   {
      auto& s = Get();
      if (!s.verlet_patch_addr) return false;
      if (s.verlet_currently_patched == want_patched) return true;
      const uint8_t val = want_patched ? kVerletMostSteps : kVerletOrigSteps;
      if (!RenderScale::WriteCode(s.verlet_patch_addr, &val, 1u)) return false;
      s.verlet_currently_patched = want_patched;
      return true;
   }

   // Converts a per-30fps damping retention factor d in [0, 1] to the equivalent factor for timestep dt
   inline float DampForDt(float damp30, float dt)
   {
      if (!std::isfinite(damp30) || damp30 <= 0.f) return 0.f;
      if (damp30 >= 1.f) return 1.f;
      const float ratio = std::clamp(dt / kRefDt, 0.01f, 2.0f);
      return std::pow(damp30, ratio);
   }

   inline uint32_t GetClothAccumOffset(const uint8_t* self, uintptr_t exe_base)
   {
      if (!self || !exe_base) return 0u;
      const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(self);
      if (vt <= exe_base) return 0u;
      const uintptr_t vt_rva = vt - exe_base;
      const uint32_t mode = *reinterpret_cast<const uint32_t*>(self + 0xC0u);
      switch (vt_rva)
      {
      case kVtCloth:
         // Mode 0 = disabled, Mode 1 = VarStep (no accumulator), any other value (default 2) = fixed-step at +0x1A8
         return (mode != 0u && mode != 1u) ? 0x1A8u : 0u;
      case kVtVerletCloth:
      case kVtSkinnedCloth:
         return (mode != 0u) ? 0x178u : 0u;
      case kVtPonytail:
      case kVtVerletPonytail:
         return (mode != 0u) ? 0x16Cu : 0u;
      default:
         return 0u;
      }
   }

   inline void ErasePendingDt(uintptr_t key)
   {
      auto& s = Get();
      const std::lock_guard lock(s.cloth_mutex);
      s.pending_cloth_dt.erase(key);
      tracked_cloth_count.store(static_cast<uint32_t>(s.pending_cloth_dt.size()), std::memory_order_relaxed);
   }

   inline void AddPendingDt(uintptr_t key, float dt)
   {
      auto& s = Get();
      const uint64_t cur_frame = present_frame.load(std::memory_order_relaxed);
      const std::lock_guard lock(s.cloth_mutex);
      if (s.pending_cloth_dt.size() >= kMaxTrackedEntries && s.pending_cloth_dt.find(key) == s.pending_cloth_dt.end())
         s.pending_cloth_dt.clear();
      PendingClothDt& entry = s.pending_cloth_dt[key];
      if (cur_frame > entry.frame && (cur_frame - entry.frame) > kMaxPendingFrameAge) entry.dt = 0.f;
      entry.dt = (std::min)(entry.dt + dt, 0.05f);
      entry.frame = cur_frame;
      tracked_cloth_count.store(static_cast<uint32_t>(s.pending_cloth_dt.size()), std::memory_order_relaxed);
   }

   inline float TakePendingDt(uintptr_t key)
   {
      auto& s = Get();
      const uint64_t cur_frame = present_frame.load(std::memory_order_relaxed);
      const std::lock_guard lock(s.cloth_mutex);
      const auto it = s.pending_cloth_dt.find(key);
      if (it == s.pending_cloth_dt.end()) return 0.f;
      const PendingClothDt entry = it->second;
      s.pending_cloth_dt.erase(it);
      tracked_cloth_count.store(static_cast<uint32_t>(s.pending_cloth_dt.size()), std::memory_order_relaxed);
      if (cur_frame > entry.frame && (cur_frame - entry.frame) > kMaxPendingFrameAge) return 0.f;
      return entry.dt;
   }

   inline int AccumWindTicks(std::unordered_map<uintptr_t, float>& map, uintptr_t key, float dt60)
   {
      auto& s = Get();
      const std::lock_guard lock(s.wind_mutex);
      if (map.size() >= kMaxTrackedEntries && map.find(key) == map.end()) map.clear();
      float& frac = map[key];
      frac += dt60;
      if (!std::isfinite(frac) || frac < 0.f) frac = 0.f;
      const int ticks = std::clamp(static_cast<int>(std::floor(frac)), 0, 16);
      frac -= static_cast<float>(ticks);
      if (frac > 1.f) frac = 0.f;
      return ticks;
   }

   // -------------------------------------------------------------------------
   // Hook 1: CClothBaseObject::PrepFrame (0x00B19D80)
   // -------------------------------------------------------------------------
   inline uint8_t __fastcall HookPrepFrame(
      uint8_t* self, void* out_frame_data, float dt, float inv_dt, void* bone_ctx, uint8_t* out_reset)
   {
      const ActiveCallGuard guard;
      auto& s = Get();
      const auto orig = s.prep_frame_hook.original<FnPrepFrame>();
      if (!orig) return 1u;

      prep_calls.fetch_add(1, std::memory_order_relaxed);
      if (std::isfinite(dt) && dt > 0.f)
         last_cloth_dt_ms.store(std::clamp(dt * 1000.f, 0.f, 10000.f), std::memory_order_relaxed);

      const uintptr_t key = reinterpret_cast<uintptr_t>(self);
      if (!active.load(std::memory_order_relaxed) || !self || !std::isfinite(dt) || dt <= 0.f)
      {
         if (self) ErasePendingDt(key);
         return orig(self, out_frame_data, dt, inv_dt, bone_ctx, out_reset);
      }

      // Bit 6 (0x40) = first-frame init; Bit 8 (0x100) = inside Reset() warmup loop -> pass straight through
      const uint32_t flags = *reinterpret_cast<const uint32_t*>(self + 0xB8u);
      if ((flags & 0x140u) != 0u)
      {
         ErasePendingDt(key);
         return orig(self, out_frame_data, dt, inv_dt, bone_ctx, out_reset);
      }

      // Predict whether the caller's fixed-step accumulator will take 0 steps this frame
      const uint32_t accum_off = GetClothAccumOffset(self, s.exe_base);
      if (accum_off != 0u)
      {
         const float sim_hz = *reinterpret_cast<const float*>(self + 0x168u);
         const float accum = *reinterpret_cast<const float*>(self + accum_off);
         if (std::isfinite(sim_hz) && sim_hz > 1.f && sim_hz < 1000.f && std::isfinite(accum))
         {
            const float steps_f = std::floor((accum + dt) * sim_hz + 0.5f);
            const int steps = (steps_f > 0.f && steps_f < 1000.f) ? static_cast<int>(steps_f) : 0;
            if (steps == 0)
            {
               // Defer PrepFrame so prev_root_matrix and prev_vel are preserved until the frame that simulates
               AddPendingDt(key, dt);
               if (out_reset) *out_reset = 0u;
               if (out_frame_data) std::memset(out_frame_data, 0, 0x60u);
               prep_deferred.fetch_add(1, std::memory_order_relaxed);
               return 1u;
            }
         }
      }

      // Frame will simulate: consume any fresh deferred dt from skipped >60 fps frames
      const float pending = TakePendingDt(key);
      float eff_dt = dt + pending;
      if (!std::isfinite(eff_dt) || eff_dt <= 0.f) eff_dt = dt;
      const float eff_inv_dt = 1.0f / eff_dt;

      // Normalize the soft acceleration limiter (bit 3 = 0x08) to the 30 fps reference so discrete start/stop/turn
      // impulses keep their intended strength at 60-240 fps instead of being crushed proportionally to FPS.
      // Also prevent the hard teleport-reset threshold (bit 2 = 0x04) from shrinking below its 60 fps distance on fast frames.
      const bool scale_soft = ((flags & 0x08u) != 0u) && (eff_dt < kRefDt);
      const bool scale_hard = ((flags & 0x04u) != 0u) && (eff_dt < kClothStepDt);

      float orig_hard_lin = 0.f, orig_hard_ang = 0.f;
      float orig_soft_lin = 0.f, orig_soft_ang = 0.f;

      if (scale_hard)
      {
         const float h_scale = std::clamp(kClothStepDt / eff_dt, 1.0f, 4.0f);
         const float h_sq = h_scale * h_scale;
         orig_hard_lin = *reinterpret_cast<float*>(self + 0x128u);
         orig_hard_ang = *reinterpret_cast<float*>(self + 0x12Cu);
         *reinterpret_cast<float*>(self + 0x128u) = orig_hard_lin * h_sq;
         *reinterpret_cast<float*>(self + 0x12Cu) = orig_hard_ang * h_sq;
      }
      if (scale_soft)
      {
         const float s_scale = std::clamp(kRefDt / eff_dt, 1.0f, 4.0f);
         const float s_sq = s_scale * s_scale;
         orig_soft_lin = *reinterpret_cast<float*>(self + 0x130u);
         orig_soft_ang = *reinterpret_cast<float*>(self + 0x134u);
         *reinterpret_cast<float*>(self + 0x130u) = orig_soft_lin * s_sq;
         *reinterpret_cast<float*>(self + 0x134u) = orig_soft_ang * s_sq;
         prep_scaled.fetch_add(1, std::memory_order_relaxed);
      }

      const uint8_t ok = orig(self, out_frame_data, eff_dt, eff_inv_dt, bone_ctx, out_reset);

      if (scale_soft)
      {
         *reinterpret_cast<float*>(self + 0x130u) = orig_soft_lin;
         *reinterpret_cast<float*>(self + 0x134u) = orig_soft_ang;
      }
      if (scale_hard)
      {
         *reinterpret_cast<float*>(self + 0x128u) = orig_hard_lin;
         *reinterpret_cast<float*>(self + 0x12Cu) = orig_hard_ang;
      }
      return ok;
   }

   inline void OnClothDtorOrIdle(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (ctx.rcx >= 0x10000u) ErasePendingDt(ctx.rcx);
   }

   // -------------------------------------------------------------------------
   // Hook 4: CSwingParam::Update (0x00EEC050) — substep when dt > 1/30 s
   // -------------------------------------------------------------------------
   inline void __fastcall HookSwingParamUpdate(
      uint8_t* self, float dt, float scale, uint8_t is_reset,
      float* bone_mat, const float* parent_mat, float* pos, float* vel_old,
      float* vel, uint8_t* reset_ptr, const float* bind_mat)
   {
      const ActiveCallGuard guard;
      auto& s = Get();
      const auto orig = s.swing_update_hook.original<FnSwingParamUpdate>();
      if (!orig) return;

      if (std::isfinite(dt) && dt > 0.f)
         last_swing_dt_ms.store(std::clamp(dt * 1000.f, 0.f, 10000.f), std::memory_order_relaxed);

      if (!active.load(std::memory_order_relaxed) || !self || is_reset != 0u ||
          (reset_ptr && *reset_ptr != 0u) || !std::isfinite(dt) || dt <= kRefDt * 1.05f)
      {
         orig(self, dt, scale, is_reset, bone_mat, parent_mat, pos, vel_old, vel, reset_ptr, bind_mat);
         return;
      }

      // Below ~28.6 fps: substep into <= 1/30 s increments so spring integration stays unconditionally stable
      const int n = std::clamp(static_cast<int>(std::ceil(dt / kRefDt - 1e-4f)), 2, 4);
      const float sub_dt = dt / static_cast<float>(n);
      float saved_bone[16];
      if (bone_mat) std::memcpy(saved_bone, bone_mat, sizeof(saved_bone));

      swing_substeps.fetch_add(static_cast<uint64_t>(n - 1), std::memory_order_relaxed);
      for (int i = 0; i < n; i++)
      {
         if (i > 0 && bone_mat) std::memcpy(bone_mat, saved_bone, sizeof(saved_bone));
         orig(self, sub_dt, scale, 0u, bone_mat, parent_mat, pos, vel_old, vel, reset_ptr, bind_mat);
      }
   }

   // -------------------------------------------------------------------------
   // Hooks 5-6: CSwingParam Mode 8 (0x00EED4A0 — 990 bust bones; Mode 3 left faithful)
   // -------------------------------------------------------------------------
   inline void OnMode38Spring(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!active.load(std::memory_order_relaxed) || ctx.rdi < 0x10000u) return;
      if (*reinterpret_cast<const uint8_t*>(ctx.rdi + 0x47u) != 8u) return;
      const float dt = *reinterpret_cast<const float*>(ctx.rbp + 0x78u);
      if (!std::isfinite(dt) || dt <= 0.f) return;
      ctx.xmm6.f32[0] *= std::clamp(dt / kRefDt, 0.01f, 1.25f);
      swing_mode8_calls.fetch_add(1, std::memory_order_relaxed);
   }

   inline void OnMode38Damp8(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!active.load(std::memory_order_relaxed)) return;
      const float dt = *reinterpret_cast<const float*>(ctx.rbp + 0x78u);
      if (!std::isfinite(dt) || dt <= 0.f) return;
      // Divide out the game's hardcoded 1.001 velocity multiplier and scale per-frame damping to dt
      ctx.xmm1.f32[0] = DampForDt(ctx.xmm1.f32[0], dt) / 1.001f;
   }

   // -------------------------------------------------------------------------
   // Hook 7: CSwingParam Mode 7 (0x00EEEC20 — 12 bones; Mode 4 hair/bangs left faithful)
   // -------------------------------------------------------------------------
   inline void OnMode47Damp7(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!active.load(std::memory_order_relaxed)) return;
      const float dt = *reinterpret_cast<const float*>(ctx.rbp + 0x118u);
      if (!std::isfinite(dt) || dt <= 0.f) return;
      ctx.xmm1.f32[0] = DampForDt(ctx.xmm1.f32[0], dt) / 1.001f;
      swing_mode7_calls.fetch_add(1, std::memory_order_relaxed);
   }

   // -------------------------------------------------------------------------
   // Hooks 8-10: CSwingParam Mode 9 (0x00EEDDB0 — 24 bones; Mode 6 sleeves & Mode 9 point 2 left faithful)
   // -------------------------------------------------------------------------
   inline void OnMode69Spring1(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!active.load(std::memory_order_relaxed) || ctx.r15 < 0x10000u) return;
      if (*reinterpret_cast<const uint8_t*>(ctx.r15 + 0x47u) != 9u) return;
      const float dt = ctx.xmm6.f32[0];
      if (!std::isfinite(dt) || dt <= 0.f) return;
      ctx.xmm12.f32[0] *= std::clamp(dt / kRefDt, 0.01f, 1.25f);
      swing_mode9_calls.fetch_add(1, std::memory_order_relaxed);
   }

   inline void OnMode69Damp9(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!active.load(std::memory_order_relaxed)) return;
      const float dt = *reinterpret_cast<const float*>(ctx.rbp + 0xE8u);
      if (!std::isfinite(dt) || dt <= 0.f) return;
      ctx.xmm3.f32[0] = DampForDt(ctx.xmm3.f32[0], dt) / 1.001f;
   }

   inline void OnMode69Post(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!active.load(std::memory_order_relaxed) || ctx.r15 < 0x10000u) return;
      if (*reinterpret_cast<const uint8_t*>(ctx.r15 + 0x47u) != 9u) return;
      const float dt = *reinterpret_cast<const float*>(ctx.rbp + 0xE8u);
      if (!std::isfinite(dt) || dt <= 0.f) return;
      // Mode 9's second point stores negative velocity (old - new) in [r15+0x70..0x7C], making it first-order and
      // already framerate-independent. Undo OnMode69Damp9's damping change on [r15+0x70..0x7C] so only point 1 uses
      // normalized second-order damping while point 2 keeps its exact original (1.001 * d) damping and stability.
      const int raw_drag = static_cast<int>(*reinterpret_cast<const uint8_t*>(ctx.r15 + 0xA0u));
      const float d = (std::max)(0.f, static_cast<float>(100 - raw_drag) * 0.01f);
      if (d <= 0.f) return;
      const float damp_dt = DampForDt(d, dt);
      if (damp_dt <= 1e-6f) return;
      const float restore = (1.001f * d) / damp_dt;
      float* const vel2 = reinterpret_cast<float*>(ctx.r15 + 0x70u);
      vel2[0] *= restore;
      vel2[1] *= restore;
      vel2[2] *= restore;
      vel2[3] *= restore;
   }

   // -------------------------------------------------------------------------
   // Hooks 11-12: CSwingStd wind ring buffers (fix >63.8 fps freeze + keep reader locked to writer)
   // -------------------------------------------------------------------------
   inline void OnSetWindTicks(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!active.load(std::memory_order_relaxed) || ctx.r8 < 0x10000u) return;
      const float raw_ticks = ctx.xmm2.f32[0];
      if (!std::isfinite(raw_ticks)) return;
      // Skip paused/reset frames where the game forces dt = 0.001 s (raw_ticks = 0.12)
      if (raw_ticks <= 0.15f)
      {
         ctx.xmm2.f32[0] = 0.f;
         return;
      }
      const float dt60 = std::clamp(raw_ticks - 0.06f, 0.f, 16.f);
      const int ticks = AccumWindTicks(Get().wind_root_frac, ctx.r8, dt60);
      ctx.xmm2.f32[0] = static_cast<float>(ticks) + 0.25f;
      if (ticks > 0 && raw_ticks < 1.0f) wind_ticks_fixed.fetch_add(1, std::memory_order_relaxed);
   }

   inline void OnParamWindTicks(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!active.load(std::memory_order_relaxed) || ctx.r8 < 0x10000u) return;
      // Copy writer head index ([root+0x25B0] == [[param+0x80]+0x2590]) into reader head [param+0x8C] and skip
      // the per-param increment loop so warm-ups, pauses, substeps, and Mode 6/9 double-reads stay in lockstep.
      const uint8_t* const ring_base = *reinterpret_cast<const uint8_t* const*>(ctx.r8 + 0x80u);
      const uint32_t ring_cap = *reinterpret_cast<const uint32_t*>(ctx.r8 + 0x90u);
      if (reinterpret_cast<uintptr_t>(ring_base) < 0x10000u || ring_cap == 0u || ring_cap > 4096u) return;
      const uint32_t writer_idx = *reinterpret_cast<const uint32_t*>(ring_base + 0x2590u);
      if (writer_idx >= ring_cap) return;
      const uint32_t prev_idx = *reinterpret_cast<const uint32_t*>(ctx.r8 + 0x8Cu);
      const int orig_ticks = static_cast<int>(ctx.rcx);
      *reinterpret_cast<uint32_t*>(ctx.r8 + 0x8Cu) = writer_idx;
      ctx.rcx = 0u;
      if (writer_idx != prev_idx && orig_ticks == 0) wind_ticks_fixed.fetch_add(1, std::memory_order_relaxed);
   }

   // Returns false only if the game code isn't unpacked yet (retry on next Present)
   inline bool TryInstall(uint8_t* base)
   {
      auto& s = Get();
      s.exe_base = reinterpret_cast<uintptr_t>(base);

      // 1. Existing CVerletClothObject substep cap patch (1 -> 4 steps/frame, toggleable)
      constexpr uint8_t kVerletOrig[9]    = { 0xBF, kVerletOrigSteps, 0x00, 0x00, 0x00, 0x44, 0x0F, 0x28, 0xDF };
      constexpr uint8_t kVerletPatched[9] = { 0xBF, kVerletMostSteps, 0x00, 0x00, 0x00, 0x44, 0x0F, 0x28, 0xDF };
      const bool verlet_match = Matches(base + kVerletLimitSite, kVerletOrig, sizeof(kVerletOrig));
      const bool verlet_already = Matches(base + kVerletLimitSite, kVerletPatched, sizeof(kVerletPatched));
      if (!verlet_match && !verlet_already) return false;

      s.verlet_patch_addr = base + kVerletLimitSite + 1u;
      s.verlet_currently_patched = verlet_already;
      verlet_cap_ok.store(SyncVerletCap(enabled), std::memory_order_release);

      // 2. CClothBaseObject::PrepFrame + destructor/Idle cleanup
      constexpr uint8_t kPrepBytes[20] = {
         0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x55, 0x56, 0x57,
         0x48, 0x8D, 0xA8, 0x08, 0xFF, 0xFF, 0xFF, 0x48, 0x81, 0xEC
      };
      constexpr uint8_t kDtorBytes[19] = {
         0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8D, 0x05, 0x43,
         0x57, 0x8E, 0x00, 0x48, 0x8B, 0xD9, 0x48, 0x89, 0x01
      };
      constexpr uint8_t kIdleBytes[15] = {
         0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x57, 0x48, 0x81,
         0xEC, 0xE0, 0x00, 0x00, 0x00
      };
      if (Matches(base + kPrepFrameRva, kPrepBytes, sizeof(kPrepBytes)) &&
          Matches(base + kClothDtorRva, kDtorBytes, sizeof(kDtorBytes)) &&
          Matches(base + kClothIdleRva, kIdleBytes, sizeof(kIdleBytes)))
      {
         const bool ok_dtor = InstallMidHook(s.cloth_dtor_hook, base + kClothDtorRva, OnClothDtorOrIdle, "cloth_dtor");
         const bool ok_idle = InstallMidHook(s.cloth_idle_hook, base + kClothIdleRva, OnClothDtorOrIdle, "cloth_idle");
         const bool ok_prep = InstallInlineHook(s.prep_frame_hook, base + kPrepFrameRva, &HookPrepFrame, "prep_frame");
         if (ok_dtor && ok_idle && ok_prep)
         {
            prep_frame_ok.store(true, std::memory_order_release);
         }
         else
         {
            s.prep_frame_hook = {};
            s.cloth_dtor_hook = {};
            s.cloth_idle_hook = {};
         }
      }
      else
      {
         RecordHookFailure("cloth_sig");
      }

      // 3. CSwingStd second-order framerate normalization (Modes 7/8/9 + low-FPS substepping)
      constexpr uint8_t kSwingUpdBytes[21] = {
         0x48, 0x8B, 0xC4, 0x48, 0x89, 0x68, 0x18, 0x48, 0x89, 0x70, 0x20,
         0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x70
      };
      constexpr uint8_t kM38SprBytes[18] = {
         0xF3, 0x0F, 0x59, 0x75, 0x70, 0xF3, 0x45, 0x0F, 0x58, 0xF9,
         0xF3, 0x0F, 0x59, 0xC6, 0xF3, 0x0F, 0x59, 0xCE
      };
      constexpr uint8_t kM38DampBytes[18] = {
         0x41, 0x0F, 0x2F, 0xCE, 0x73, 0x04, 0x41, 0x0F, 0x28, 0xCE,
         0xF3, 0x0F, 0x59, 0xD1, 0xF3, 0x0F, 0x59, 0xD9
      };
      constexpr uint8_t kM47DampBytes[18] = {
         0x41, 0x0F, 0x2F, 0xCF, 0x73, 0x04, 0x41, 0x0F, 0x28, 0xCF,
         0xF3, 0x0F, 0x59, 0xD1, 0xF3, 0x0F, 0x59, 0xD9
      };
      constexpr uint8_t kM69Spr1Bytes[18] = {
         0xF3, 0x44, 0x0F, 0x59, 0x64, 0x24, 0x4C, 0x41, 0x0F, 0x28,
         0xDC, 0xF3, 0x0F, 0x59, 0xD8, 0x41, 0x0F, 0x28
      };
      constexpr uint8_t kM69DampBytes[22] = {
         0xF3, 0x0F, 0x10, 0x15, 0x59, 0xCB, 0x50, 0x00, 0xF3, 0x0F,
         0x5E, 0x95, 0xE8, 0x00, 0x00, 0x00, 0x0F, 0x28, 0xC2, 0x0F, 0x28, 0xCA
      };
      constexpr uint8_t kM69PostBytes[20] = {
         0xF3, 0x41, 0x0F, 0x59, 0x5F, 0x7C, 0xF3, 0x41, 0x0F, 0x11,
         0x5F, 0x7C, 0x41, 0x8B, 0x5D, 0x30, 0x41, 0x8B, 0x7D, 0x34
      };

      const bool swing_sig_ok =
         Matches(base + kSwingUpdateRva,        kSwingUpdBytes, sizeof(kSwingUpdBytes)) &&
         Matches(base + kMode38SpringRva - 10u, kM38SprBytes,   sizeof(kM38SprBytes))   &&
         Matches(base + kMode38Damp8Rva  - 10u, kM38DampBytes,  sizeof(kM38DampBytes))  &&
         Matches(base + kMode47Damp7Rva  - 10u, kM47DampBytes,  sizeof(kM47DampBytes))  &&
         Matches(base + kMode69Spring1Rva - 7u, kM69Spr1Bytes,  sizeof(kM69Spr1Bytes))  &&
         Matches(base + kMode69Damp9Rva  - 16u, kM69DampBytes,  sizeof(kM69DampBytes))  &&
         Matches(base + kMode69PostRva   - 12u, kM69PostBytes,  sizeof(kM69PostBytes));

      if (swing_sig_ok)
      {
         const bool ok =
            InstallInlineHook(s.swing_update_hook, base + kSwingUpdateRva,   &HookSwingParamUpdate, "swing_update") &&
            InstallMidHook(s.mode38_spring_hook,   base + kMode38SpringRva,  OnMode38Spring,        "m8_spring")    &&
            InstallMidHook(s.mode38_damp8_hook,    base + kMode38Damp8Rva,   OnMode38Damp8,         "m8_damp")      &&
            InstallMidHook(s.mode47_damp7_hook,    base + kMode47Damp7Rva,   OnMode47Damp7,         "m7_damp")      &&
            InstallMidHook(s.mode69_spring1_hook,  base + kMode69Spring1Rva, OnMode69Spring1,       "m9_spring1")   &&
            InstallMidHook(s.mode69_damp9_hook,    base + kMode69Damp9Rva,   OnMode69Damp9,         "m9_damp")      &&
            InstallMidHook(s.mode69_post_hook,     base + kMode69PostRva,    OnMode69Post,          "m9_post");
         if (ok)
         {
            swing_hooks_ok.store(true, std::memory_order_release);
         }
         else
         {
            s.swing_update_hook = {};
            s.mode38_spring_hook = {};
            s.mode38_damp8_hook = {};
            s.mode47_damp7_hook = {};
            s.mode69_spring1_hook = {};
            s.mode69_damp9_hook = {};
            s.mode69_post_hook = {};
         }
      }
      else
      {
         RecordHookFailure("swing_sig");
      }

      // 4. CSwingStd wind ring buffers (fix >63.8 fps freeze + lock reader to writer)
      constexpr uint8_t kSetWindBytes[16] = {
         0xF3, 0x48, 0x0F, 0x2C, 0xDA, 0xF3, 0x0F, 0x10, 0x15, 0x20,
         0x65, 0x23, 0x00, 0x83, 0xFB, 0x04
      };
      constexpr uint8_t kParamWindBytes[17] = {
         0xF3, 0x0F, 0x59, 0x05, 0x34, 0x9B, 0x23, 0x00, 0xF3, 0x48,
         0x0F, 0x2C, 0xC8, 0x85, 0xC9, 0x74, 0x2A
      };
      if (Matches(base + kSetWindTicksRva,       kSetWindBytes,   sizeof(kSetWindBytes)) &&
          Matches(base + kParamWindTicksRva - 13u, kParamWindBytes, sizeof(kParamWindBytes)))
      {
         const bool ok =
            InstallMidHook(s.set_wind_hook,   base + kSetWindTicksRva,   OnSetWindTicks,   "set_wind") &&
            InstallMidHook(s.param_wind_hook, base + kParamWindTicksRva, OnParamWindTicks, "param_wind");
         if (ok)
         {
            wind_hooks_ok.store(true, std::memory_order_release);
         }
         else
         {
            s.set_wind_hook = {};
            s.param_wind_hook = {};
         }
      }
      else
      {
         RecordHookFailure("wind_sig");
      }

      return true;
   }

   inline void FinishInstallLog(bool installed)
   {
      auto& s = Get();
      const bool v = verlet_cap_ok.load(std::memory_order_acquire);
      const bool p = prep_frame_ok.load(std::memory_order_acquire);
      const bool sw = swing_hooks_ok.load(std::memory_order_acquire);
      const bool w = wind_hooks_ok.load(std::memory_order_acquire);
      if (v && p && sw && w)
      {
         s.status = "Active (verlet+cloth+swing+wind)";
         reshade::log::message(reshade::log::level::info,
            "Blue Reflection ClothFix: active (Verlet 4x substeps, PrepFrame high-FPS inertia/skip fix, Swing Modes 7/8/9 + wind lockstep)");
      }
      else if (v || p || sw || w)
      {
         s.status = std::string("Partial (v=") + (v ? "1" : "0") + " p=" + (p ? "1" : "0") + " sw=" + (sw ? "1" : "0") + " w=" + (w ? "1" : "0") + ")";
         if (!s.failed_hooks.empty()) s.status += " failed=[" + s.failed_hooks + "]";
         reshade::log::message(reshade::log::level::warning, ("Blue Reflection ClothFix: " + s.status).c_str());
      }
      else
      {
         s.status = installed ? "Hooks failed (disabled safely)" : "Signature mismatch (disabled safely)";
         if (!s.failed_hooks.empty()) s.status += " [" + s.failed_hooks + "]";
         reshade::log::message(reshade::log::level::warning, ("Blue Reflection ClothFix: " + s.status).c_str());
      }
   }

   // Called on device creation; retries in OnPresent if SteamStub hasn't unpacked yet
   inline void Install()
   {
      active.store(enabled, std::memory_order_relaxed);
      auto& s = Get();
      if (s.install_done) return;
      auto* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(L"BLUE_REFLECTION.exe"));
      if (!base)
      {
         s.status = "Inactive (non-game host)";
         s.install_done = true;
         return;
      }
      if (TryInstall(base))
      {
         s.install_done = true;
         FinishInstallLog(true);
      }
   }

   inline void OnPresent()
   {
      present_frame.fetch_add(1, std::memory_order_relaxed);
      active.store(enabled, std::memory_order_relaxed);
      auto& s = Get();
      if (s.install_done)
      {
         if (s.verlet_patch_addr) (void)SyncVerletCap(enabled);
         return;
      }
      auto* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(L"BLUE_REFLECTION.exe"));
      if (!base)
      {
         s.status = "Inactive (non-game host)";
         s.install_done = true;
         return;
      }
      if (TryInstall(base))
      {
         s.install_done = true;
         FinishInstallLog(true);
      }
      else if (++s.tries >= kMaxInstallTries)
      {
         s.install_done = true;
         FinishInstallLog(false);
      }
   }

   inline void Shutdown(bool process_terminating = false)
   {
      active.store(false, std::memory_order_release);
      prep_frame_ok.store(false, std::memory_order_release);
      swing_hooks_ok.store(false, std::memory_order_release);
      wind_hooks_ok.store(false, std::memory_order_release);
      if (process_terminating) return;
      auto& s = Get();
      s.install_done = true;
      (void)SyncVerletCap(false);
      auto disable_mid = [](safetyhook::MidHook& h) { if (h) (void)h.disable(); };
      auto disable_inl = [](safetyhook::InlineHook& h) { if (h) (void)h.disable(); };
      disable_inl(s.prep_frame_hook);
      disable_mid(s.cloth_dtor_hook);
      disable_mid(s.cloth_idle_hook);
      disable_inl(s.swing_update_hook);
      disable_mid(s.mode38_spring_hook);
      disable_mid(s.mode38_damp8_hook);
      disable_mid(s.mode47_damp7_hook);
      disable_mid(s.mode69_spring1_hook);
      disable_mid(s.mode69_damp9_hook);
      disable_mid(s.mode69_post_hook);
      disable_mid(s.set_wind_hook);
      disable_mid(s.param_wind_hook);

      // Drain in-flight callbacks before releasing trampoline memory; if any thread is still inside a hook, keep
      // the disabled hook objects allocated rather than freeing executable stub memory out from under it.
      const uint64_t deadline = GetTickCount64() + 100u;
      while (active_calls.load(std::memory_order_acquire) != 0u && GetTickCount64() < deadline) Sleep(0);
      if (active_calls.load(std::memory_order_acquire) == 0u)
      {
         s.prep_frame_hook = {};
         s.cloth_dtor_hook = {};
         s.cloth_idle_hook = {};
         s.swing_update_hook = {};
         s.mode38_spring_hook = {};
         s.mode38_damp8_hook = {};
         s.mode47_damp7_hook = {};
         s.mode69_spring1_hook = {};
         s.mode69_damp9_hook = {};
         s.mode69_post_hook = {};
         s.set_wind_hook = {};
         s.param_wind_hook = {};
      }
      s.status = "Off";
   }
}
