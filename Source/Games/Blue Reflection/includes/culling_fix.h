#pragma once

#include <safetyhook.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

// Runtime byte-verified Frustum/Occluder Keep-Radius & FreeCam Rail-Wall Restore for Blue Reflection (2017 DX11):
//  - Installs lazily after SteamStub unpacks .text (present_count >= 30) and ONLY inside BLUE_REFLECTION.exe
//    after exact 24-byte verification of every hook & helper site.
//  - Hook 1 (MidHook at BLUE_REFLECTION.exe+0x00C120B0, inside EXSceneManager::CullWorker 0x00C11EC0..0x00C122CC):
//      Runs lock-free across all 3 culling worker threads immediately after BOTH 6-plane frustum culling and
//      software COccluder::TestOBB, right before pObj->SetVisible(isVisible). If an object was culled (isVisible==0),
//      is not forceHidden (pObj+0x1F9 == 0), and its 80-byte OBB (pObj+0x1A0) lies within keep_radius_m of the
//      active scene camera (*(float**)(pJobCtx+0x40)), keeps it visible so nearby behind/beside-camera walls,
//      doors, trees, and NPCs stay live in our DXR TLAS for complete 360-degree RT Reflections & RTGI!
//  - Hooks 2a/2b (InlineHooks at 0x006B2FB0 ApplyNonDisplayByRailCamera & 0x006B3760 RailCam_Hide_Direct):
//      When FreeCam is active, prevents rail-camera triggers from hiding walls (alpha=0) and immediately restores
//      already-hidden rail walls via FMWorld::RestoreDisplayFromRailCamera (0x006B32B0) + RailCam_Show_Direct (0x006B3530).
//  - Hooks 3a-3c: when Per-Pixel Camera Fade Sphere is active, the game no longer fades whole objects or characters for the
//      camera. That fade moves a mesh out of the GBuffer into the alpha-blended forward pass, which doesn't write depth and
//      doesn't cull back faces: its own triangles then cover each other in the order of the index buffer.
//      3a (MidHook at 0x006B2138, in FMWorld's camera occlusion fade 0x006B1930, job "animateCTFD"): hides an object entirely
//          within 150 cm of the camera (state 0, alpha 0), and halfway between camera and player (state 2, alpha 0.5).
//      3b (MidHook at 0x006B2908, in FMWorld's view distance fade 0x006B25F0, job "animateFTFD"): hides objects farther from
//          the camera than <disp_range> of the stage (state 3, alpha 0), shows them again 3 m closer.
//      3c (InlineHook at 0x006A0D30 FMCharacter::IsCameraTooClose): the same for characters.
//      3a and 3b only change the result of the game's tests, not whether it runs. So it also brings back, with its own smooth
//      fade, whatever was already hidden: by a map load (0x006B2C90 hides by distance once), or before the switch was turned on.
//  - Software COccluder bypass (byte-verified at BLUE_REFLECTION.exe+0x00C0DB13 -> g_bEnableOcclusionCulling at +0x01869378):
//      Disables the engine's 16-quad coarse software occlusion culler (which falsely culls distant buildings, trees, and bushes
//      behind pitched roofs and iron gates, causing visible background pop-in e.g. at Front Gate), while keeping exact 6-plane
//      frustum culling and forceHidden intact.
namespace CullingFix
{
   inline bool enabled = true;
   inline float keep_radius_m = 18.0f;                 // Omnidirectional DXR TLAS keep radius in meters (18 m = 1800 cm)
   inline bool disable_software_occluder = true;       // Disable coarse software COccluder quads to eliminate background pop-in
   inline bool restore_rail_walls_in_freecam = true;   // Restore nonDisplayByRailCamera walls while FreeCam is active
   inline bool disable_native_clip_fade = true;        // Suppress whole-object/character camera-clip fade when Fade Sphere is active
   inline bool disable_native_world_fade = true;
   inline bool disable_native_chara_fade = true;
   inline std::atomic<bool> suppress_world_fade = false;
   inline std::atomic<bool> suppress_chara_fade = false;

   inline std::atomic<bool> installed = false;
   inline std::atomic<bool> cull_hook_ok = false;
   inline std::atomic<bool> occluder_patch_ok = false;
   inline std::atomic<bool> rail_hooks_ok = false;
   inline std::atomic<bool> rail_helpers_ok = false;
   inline std::atomic<bool> clip_fade_hooks_ok = false;
   inline std::atomic<bool> restore_rail_walls_atomic = true;
   inline std::atomic<bool> suppress_native_clip_fade = false;
   inline std::atomic<uint32_t> active_calls = 0;
   inline std::atomic<float> active_radius_cm = 0.f;
   inline std::atomic<bool> freecam_restore_active = false;
   inline std::atomic<uint32_t> stat_kept_frame = 0;
   inline std::atomic<uint32_t> stat_kept_last_frame = 0;
   inline std::atomic<uint32_t> stat_rail_restores = 0;
   inline std::atomic<uint32_t> stat_clip_fade_skips = 0;

   struct ActiveCallGuard
   {
      ActiveCallGuard() { active_calls.fetch_add(1, std::memory_order_acquire); }
      ~ActiveCallGuard() { active_calls.fetch_sub(1, std::memory_order_release); }
   };

   struct KtglOBB
   {
      float center[4];      // +0x00..+0x0C: world-space center (cm), w=0
      float axis0[4];       // +0x10..+0x1C: unit X axis
      float axis1[4];       // +0x20..+0x2C: unit Y axis
      float axis2[4];       // +0x30..+0x3C: unit Z axis
      float halfExtents[4]; // +0x40..+0x4C: half-extents (cm)
   };
   static_assert(sizeof(KtglOBB) == 0x50, "KtglOBB must be 80 bytes");

   using FnVoidWorld = void(__fastcall*)(void*);
   using FnApplyRail = void(__fastcall*)(void*, bool);

   struct State
   {
      std::mutex init_mutex;
      std::mutex rail_replay_mutex;
      safetyhook::MidHook cull_hook;
      safetyhook::InlineHook apply_rail_hook;
      safetyhook::InlineHook hide_rail_hook;
      safetyhook::MidHook world_occlusion_fade_hook;
      safetyhook::MidHook world_distance_fade_hook;
      safetyhook::InlineHook chara_too_close_hook;
      uintptr_t exe_base = 0;
      uint8_t* occluder_flag_addr = nullptr;
      uint8_t occluder_orig_val = 1;
      FnVoidWorld fn_restore_rail = nullptr;
      FnVoidWorld fn_show_rail = nullptr;
      uint32_t present_count = 0;
      bool last_synced_freecam = false;
      void* last_fm_world = nullptr;
      static constexpr size_t kMaxPendingRailHides = 16;
      struct PendingApplyRail
      {
         void* fm_world = nullptr;
         bool force_flag = false;
      };
      std::vector<PendingApplyRail> swallowed_apply_rail;
      std::vector<void*> swallowed_hide_direct;
      std::string status = "Waiting for game frame...";
   };

   inline State& Get()
   {
      static State& s = *new State();
      return s;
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

   inline bool VerifyWritableByte(uint8_t* addr)
   {
      if (!addr) return false;
      MEMORY_BASIC_INFORMATION mbi = {};
      if (VirtualQuery(addr, &mbi, sizeof(mbi)) == 0) return false;
      if (mbi.State != MEM_COMMIT) return false;
      if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
      const DWORD p = mbi.Protect & 0xFF;
      if (p != PAGE_READWRITE && p != PAGE_EXECUTE_READWRITE && p != PAGE_WRITECOPY && p != PAGE_EXECUTE_WRITECOPY)
         return false;
      const uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
      const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
      return a < end;
   }

   inline bool IsOBBWithinRadius(const KtglOBB& obb, const float cam[3], float radius_cm)
   {
      if (!std::isfinite(obb.center[0]) || !std::isfinite(obb.center[1]) || !std::isfinite(obb.center[2])) return false;
      if (!std::isfinite(cam[0]) || !std::isfinite(cam[1]) || !std::isfinite(cam[2])) return false;
      if (!std::isfinite(obb.halfExtents[0]) || !std::isfinite(obb.halfExtents[1]) || !std::isfinite(obb.halfExtents[2])) return false;
      const float ex = (std::max)(obb.halfExtents[0], 0.f);
      const float ey = (std::max)(obb.halfExtents[1], 0.f);
      const float ez = (std::max)(obb.halfExtents[2], 0.f);
      const float max_e = (std::max)({ ex, ey, ez });
      if (max_e < 1e-3f || max_e > 10000.f) return false;

      auto validate_axis = [](const float src[4], float dst[3]) -> bool {
         if (!std::isfinite(src[0]) || !std::isfinite(src[1]) || !std::isfinite(src[2])) return false;
         const float len2 = src[0] * src[0] + src[1] * src[1] + src[2] * src[2];
         if (!(len2 >= 1e-4f && len2 <= 4.f)) return false;
         if (std::fabs(len2 - 1.f) > 0.01f)
         {
            const float inv = 1.f / std::sqrt(len2);
            dst[0] = src[0] * inv;
            dst[1] = src[1] * inv;
            dst[2] = src[2] * inv;
         }
         else
         {
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
         }
         return true;
      };
      float a0[3], a1[3], a2[3];
      if (!validate_axis(obb.axis0, a0) || !validate_axis(obb.axis1, a1) || !validate_axis(obb.axis2, a2)) return false;

      const float dx = cam[0] - obb.center[0];
      const float dy = cam[1] - obb.center[1];
      const float dz = cam[2] - obb.center[2];
      auto clampf = [](float v, float e) { return v < -e ? -e : (v > e ? e : v); };
      const float t0 = clampf(dx * a0[0] + dy * a0[1] + dz * a0[2], ex);
      const float t1 = clampf(dx * a1[0] + dy * a1[1] + dz * a1[2], ey);
      const float t2 = clampf(dx * a2[0] + dy * a2[1] + dz * a2[2], ez);
      const float rx = dx - (t0 * a0[0] + t1 * a1[0] + t2 * a2[0]);
      const float ry = dy - (t0 * a0[1] + t1 * a1[1] + t2 * a2[1]);
      const float rz = dz - (t0 * a0[2] + t1 * a1[2] + t2 * a2[2]);
      return (rx * rx + ry * ry + rz * rz) <= (radius_cm * radius_cm);
   }

   // Lock-free MidHook at BLUE_REFLECTION.exe+0x00C120B0 (runs in parallel across 3 culling threads)
   inline void OnCullWorkerMidHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      const float r_cm = active_radius_cm.load(std::memory_order_relaxed);
      if (r_cm <= 0.f) return;

      auto* is_vis = reinterpret_cast<uint8_t*>(ctx.rsp + 0x20);
      if (*is_vis != 0) return;

      const auto* pObj = *reinterpret_cast<const uint8_t* const*>(ctx.rsp + 0x28);
      const auto* pJob = *reinterpret_cast<const uint8_t* const*>(ctx.rsp + 0x30);
      if (!pObj || !pJob || pObj[0x1f9] != 0) return; // Respect EXModelBase::forceHidden!

      const float* camPos = *reinterpret_cast<const float* const*>(pJob + 0x40);
      if (!camPos) return;

      const auto* obb = reinterpret_cast<const KtglOBB*>(pObj + 0x1a0);
      if (IsOBBWithinRadius(*obb, camPos, r_cm))
      {
         *is_vis = 1;
         stat_kept_frame.fetch_add(1, std::memory_order_relaxed);
      }
   }

   inline void __fastcall HookedApplyNonDisplayByRailCamera(void* fm_world, bool force_flag)
   {
      const ActiveCallGuard guard;
      if (freecam_restore_active.load(std::memory_order_acquire))
      {
         if (fm_world)
         {
            auto& s = Get();
            const std::lock_guard lock(s.rail_replay_mutex);
            bool found = false;
            for (auto& e : s.swallowed_apply_rail)
            {
               if (e.fm_world == fm_world)
               {
                  e.force_flag = e.force_flag || force_flag;
                  found = true;
                  break;
               }
            }
            if (!found && s.swallowed_apply_rail.size() < State::kMaxPendingRailHides)
               s.swallowed_apply_rail.push_back({ fm_world, force_flag });
         }
         return;
      }
      if (auto& h = Get().apply_rail_hook) h.fastcall<void>(fm_world, force_flag);
   }

   inline void __fastcall HookedRailCamHideDirect(void* fm_world)
   {
      const ActiveCallGuard guard;
      if (freecam_restore_active.load(std::memory_order_acquire))
      {
         if (fm_world)
         {
            auto& s = Get();
            const std::lock_guard lock(s.rail_replay_mutex);
            if (std::find(s.swallowed_hide_direct.begin(), s.swallowed_hide_direct.end(), fm_world) == s.swallowed_hide_direct.end() &&
                s.swallowed_hide_direct.size() < State::kMaxPendingRailHides)
            {
               s.swallowed_hide_direct.push_back(fm_world);
            }
         }
         return;
      }
      if (auto& h = Get().hide_rail_hook) h.fastcall<void>(fm_world);
   }

   // After all tests of one object, before the game acts on them. Runs in parallel, only touches the stack of its own thread
   inline void OnWorldOcclusionFadeMidHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!suppress_world_fade.load(std::memory_order_relaxed)) return;
      auto* const between_camera_and_player = reinterpret_cast<uint8_t*>(ctx.rsp + 0x30);
      auto* const close_to_camera = reinterpret_cast<uint8_t*>(ctx.rsp + 0x31);
      if (*between_camera_and_player == 0 && *close_to_camera == 0) return;
      *between_camera_and_player = *close_to_camera = 0;
      stat_clip_fade_skips.fetch_add(1, std::memory_order_relaxed);
   }

   // As above, for the view distance
   inline void OnWorldDistanceFadeMidHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      if (!suppress_world_fade.load(std::memory_order_relaxed)) return;
      *reinterpret_cast<float*>(ctx.rsp + 0x3C) = 0.f; // Horizontal distance to the camera, squared
   }

   // Surgical hook on FMCharacter::IsCameraTooClose (0x006A0D30, called ONLY by FMPlayer/FMNpc/FMEnemy camera-fade checks):
   // Returning false suppresses whole-character camera-clip fading (handled per-pixel by Fade Sphere instead)
   // while letting 100% of the character visibility/dialogue/event fade state machines ([self+8], [self+0xE4], [self+0xF8]) run natively!
   inline bool __fastcall HookedCharaIsCameraTooClose(void* self, float dist_sq)
   {
      const ActiveCallGuard guard;
      if (suppress_chara_fade.load(std::memory_order_relaxed))
      {
         stat_clip_fade_skips.fetch_add(1, std::memory_order_relaxed);
         return false;
      }
      if (auto& h = Get().chara_too_close_hook) return h.fastcall<bool>(self, dist_sq);
      return false;
   }

   // Called from the gameplay thread (CameraTools::OnCameraHook, outside any mutex!) whenever FreeCam state changes
   inline void SyncFreeCamRailWalls(bool is_freecam)
   {
      const bool want_restore = is_freecam && restore_rail_walls_atomic.load(std::memory_order_relaxed);
      freecam_restore_active.store(want_restore, std::memory_order_release);

      if (!rail_helpers_ok.load(std::memory_order_acquire)) return;
      auto& s = Get();
      if (!s.exe_base) return;
      void* fm_world = *reinterpret_cast<void* const*>(s.exe_base + 0x01b6feb8);
      if (!fm_world)
      {
         s.last_fm_world = nullptr;
         s.last_synced_freecam = false;
         const std::lock_guard lock(s.rail_replay_mutex);
         s.swallowed_apply_rail.clear();
         s.swallowed_hide_direct.clear();
         return;
      }
      const bool world_changed = (fm_world != s.last_fm_world);
      if (!world_changed && want_restore == s.last_synced_freecam) return;
      s.last_synced_freecam = want_restore;
      s.last_fm_world = fm_world;

      if (want_restore)
      {
         {
            const std::lock_guard lock(s.rail_replay_mutex);
            s.swallowed_apply_rail.clear();
            s.swallowed_hide_direct.clear();
         }
         if (s.fn_restore_rail) s.fn_restore_rail(fm_world);
         if (s.fn_show_rail) s.fn_show_rail(fm_world);
         stat_rail_restores.fetch_add(1, std::memory_order_relaxed);
      }
      else
      {
         std::vector<State::PendingApplyRail> pending_apply;
         std::vector<void*> pending_hide;
         {
            const std::lock_guard lock(s.rail_replay_mutex);
            pending_apply.swap(s.swallowed_apply_rail);
            pending_hide.swap(s.swallowed_hide_direct);
         }
         // Only replay calls whose FMWorld* matches the currently live FMWorld singleton
         bool apply_force = false;
         for (const auto& e : pending_apply)
         {
            if (e.fm_world == fm_world && e.force_flag)
               apply_force = true;
         }
         if (s.apply_rail_hook)
            s.apply_rail_hook.fastcall<void>(fm_world, apply_force);
         if (s.hide_rail_hook && std::find(pending_hide.begin(), pending_hide.end(), fm_world) != pending_hide.end())
            s.hide_rail_hook.fastcall<void>(fm_world);
      }
   }

   inline void TryInstall()
   {
      if (installed.load(std::memory_order_acquire)) return;
      auto& s = Get();
      if (++s.present_count < 30) return; // Wait until SteamStub has unpacked .text

      const std::lock_guard lock(s.init_mutex);
      if (installed.load(std::memory_order_relaxed)) return;
      installed.store(true, std::memory_order_release);

      wchar_t exe_path[MAX_PATH] = {};
      GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
      std::wstring name = exe_path;
      for (auto& ch : name) ch = towlower(ch);
      if (name.find(L"blue_reflection.exe") == std::wstring::npos)
      {
         s.status = "Skipped (not BLUE_REFLECTION.exe)";
         return;
      }

      const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
      if (!base) { s.status = "GetModuleHandle failed"; return; }
      s.exe_base = base;

      // 1. MidHook at EXSceneManager::CullWorker + 0x1F0 (RVA 0x00C120B0)
      constexpr uint8_t kCullExpected[24] = {
         0x0F, 0xB6, 0x54, 0x24, 0x20, 0x48, 0x8B, 0x4C, 0x24, 0x28, 0xE8, 0xA1,
         0x8C, 0x00, 0x00, 0x48, 0x8B, 0x4C, 0x24, 0x28, 0xE8, 0x17, 0x88, 0x00
      };
      const auto* cull_addr = reinterpret_cast<const uint8_t*>(base + 0x00C120B0);
      if (VerifyReadableBytes(cull_addr, kCullExpected, sizeof(kCullExpected)))
      {
         s.cull_hook = safetyhook::create_mid(const_cast<uint8_t*>(cull_addr), &OnCullWorkerMidHook, safetyhook::MidHook::StartDisabled);
         const bool cull_ok = static_cast<bool>(s.cull_hook) && static_cast<bool>(s.cull_hook.enable());
         cull_hook_ok.store(cull_ok, std::memory_order_release);
      }

      // 1b. Software COccluder global flag (EXSceneManager::CullSetup at 0x00C0DB13 reads g_bEnableOcclusionCulling at 0x01869378)
      constexpr uint8_t kOccluderCheckExpected[29] = {
         0x48, 0x8B, 0x84, 0x24, 0xA0, 0x03, 0x00, 0x00,
         0x48, 0x83, 0xB8, 0x68, 0x05, 0x00, 0x00, 0x00,
         0x74, 0x79,
         0x0F, 0xB6, 0x05, 0x4C, 0xB8, 0xC5, 0x00,
         0x85, 0xC0,
         0x74, 0x6E
      };
      const auto* occ_code_addr = reinterpret_cast<const uint8_t*>(base + 0x00C0DB13);
      auto* occ_flag_addr = reinterpret_cast<uint8_t*>(base + 0x01869378);
      if (VerifyReadableBytes(occ_code_addr, kOccluderCheckExpected, sizeof(kOccluderCheckExpected)) &&
          VerifyWritableByte(occ_flag_addr) && *occ_flag_addr <= 1u)
      {
         s.occluder_flag_addr = occ_flag_addr;
         s.occluder_orig_val = *occ_flag_addr;
         occluder_patch_ok.store(true, std::memory_order_release);
      }

      // 2. Rail-camera wall-hiding hooks & restore helpers
      constexpr uint8_t kApplyRailExpected[24] = {
         0x88, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x56, 0x57, 0x48,
         0x81, 0xEC, 0xA8, 0x00, 0x00, 0x00, 0x0F, 0xB6, 0x84, 0x24, 0xC8, 0x00
      };
      constexpr uint8_t kHideShowRailExpected[24] = {
         0x48, 0x89, 0x4C, 0x24, 0x08, 0x56, 0x57, 0x48, 0x81, 0xEC, 0x98, 0x00,
         0x00, 0x00, 0x48, 0x8B, 0x84, 0x24, 0xB0, 0x00, 0x00, 0x00, 0x48, 0x05
      };
      constexpr uint8_t kGetWorldExpected[8] = {
         0x48, 0x8B, 0x05, 0xD1, 0x6F, 0x7B, 0x01, 0xC3
      };

      const auto* apply_addr   = reinterpret_cast<const uint8_t*>(base + 0x006B2FB0);
      const auto* hide_addr    = reinterpret_cast<const uint8_t*>(base + 0x006B3760);
      const auto* restore_addr = reinterpret_cast<const uint8_t*>(base + 0x006B32B0);
      const auto* show_addr    = reinterpret_cast<const uint8_t*>(base + 0x006B3530);
      const auto* getw_addr    = reinterpret_cast<const uint8_t*>(base + 0x003B8EE0);

      bool rail_ok = false;
      if (VerifyReadableBytes(apply_addr, kApplyRailExpected, sizeof(kApplyRailExpected)) &&
          VerifyReadableBytes(hide_addr, kHideShowRailExpected, sizeof(kHideShowRailExpected)))
      {
         s.apply_rail_hook = safetyhook::create_inline(const_cast<uint8_t*>(apply_addr), reinterpret_cast<void*>(&HookedApplyNonDisplayByRailCamera), safetyhook::InlineHook::StartDisabled);
         s.hide_rail_hook  = safetyhook::create_inline(const_cast<uint8_t*>(hide_addr), reinterpret_cast<void*>(&HookedRailCamHideDirect), safetyhook::InlineHook::StartDisabled);
         const bool apply_en = static_cast<bool>(s.apply_rail_hook) && static_cast<bool>(s.apply_rail_hook.enable());
         const bool hide_en  = static_cast<bool>(s.hide_rail_hook) && static_cast<bool>(s.hide_rail_hook.enable());
         rail_ok = apply_en && hide_en;
         rail_hooks_ok.store(rail_ok, std::memory_order_release);
      }

      if (rail_ok &&
          VerifyReadableBytes(getw_addr, kGetWorldExpected, sizeof(kGetWorldExpected)) &&
          VerifyReadableBytes(restore_addr, kHideShowRailExpected, sizeof(kHideShowRailExpected)) &&
          VerifyReadableBytes(show_addr, kHideShowRailExpected, sizeof(kHideShowRailExpected)))
      {
         s.fn_restore_rail = reinterpret_cast<FnVoidWorld>(const_cast<uint8_t*>(restore_addr));
         s.fn_show_rail    = reinterpret_cast<FnVoidWorld>(const_cast<uint8_t*>(show_addr));
         rail_helpers_ok.store(true, std::memory_order_release);
      }

      // 3. Whole-object & whole-character camera-clip proximity fade hooks (replaced by per-pixel 3D Fade Sphere):
      //    - FMWorld camera occlusion fade (0x006B1930 + 0x808): whole trees/pillars/props close to the camera or in front of the player
      //    - FMWorld view distance fade (0x006B25F0 + 0x318): whole props beyond the stage's <disp_range>
      //    - FMCharacter::IsCameraTooClose (0x006A0D30): suppresses ONLY the close-camera check inside FMPlayer/FMNpc/FMEnemy
      //      so their visibility & dialogue/event state machines continue running 100% natively!
      // The start of both functions has the size of the stack frame, which the offsets in the hooks depend on
      constexpr uint8_t kWorldOcclusionStartExpected[24] = {
         0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x56, 0x57, 0x48,
         0x81, 0xEC, 0x48, 0x02, 0x00, 0x00, 0x48, 0x63, 0x84, 0x24, 0x68, 0x02
      };
      constexpr uint8_t kWorldOcclusionExpected[24] = {
         0x8B, 0x44, 0x24, 0x6C, 0x89, 0x44, 0x24, 0x58, 0x83, 0x7C, 0x24, 0x58,
         0x00, 0x74, 0x1B, 0x83, 0x7C, 0x24, 0x58, 0x01, 0x0F, 0x84, 0x7E, 0x01
      };
      constexpr uint8_t kWorldDistanceStartExpected[24] = {
         0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x56, 0x57, 0x48,
         0x81, 0xEC, 0xC8, 0x00, 0x00, 0x00, 0x48, 0x63, 0x84, 0x24, 0xE8, 0x00
      };
      constexpr uint8_t kWorldDistanceExpected[24] = {
         0x8B, 0x44, 0x24, 0x40, 0x89, 0x44, 0x24, 0x38, 0x83, 0x7C, 0x24, 0x38,
         0x01, 0x0F, 0x84, 0xE3, 0x00, 0x00, 0x00, 0x83, 0x7C, 0x24, 0x38, 0x03
      };
      constexpr uint8_t kCharaTooCloseExpected[24] = {
         0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48,
         0x83, 0xEC, 0x38, 0xC6, 0x44, 0x24, 0x20, 0x00, 0x48, 0x8B, 0x44, 0x24
      };
      const auto* wo_start = reinterpret_cast<const uint8_t*>(base + 0x006B1930);
      const auto* wo_addr = reinterpret_cast<const uint8_t*>(base + 0x006B2138);
      const auto* wd_start = reinterpret_cast<const uint8_t*>(base + 0x006B25F0);
      const auto* wd_addr = reinterpret_cast<const uint8_t*>(base + 0x006B2908);
      const auto* cc_addr = reinterpret_cast<const uint8_t*>(base + 0x006A0D30);
      int clip_hooks_installed = 0;
      if (VerifyReadableBytes(wo_start, kWorldOcclusionStartExpected, sizeof(kWorldOcclusionStartExpected)) &&
          VerifyReadableBytes(wo_addr, kWorldOcclusionExpected, sizeof(kWorldOcclusionExpected)))
      {
         s.world_occlusion_fade_hook = safetyhook::create_mid(const_cast<uint8_t*>(wo_addr), &OnWorldOcclusionFadeMidHook, safetyhook::MidHook::StartDisabled);
         if (s.world_occlusion_fade_hook && s.world_occlusion_fade_hook.enable()) clip_hooks_installed++;
      }
      if (VerifyReadableBytes(wd_start, kWorldDistanceStartExpected, sizeof(kWorldDistanceStartExpected)) &&
          VerifyReadableBytes(wd_addr, kWorldDistanceExpected, sizeof(kWorldDistanceExpected)))
      {
         s.world_distance_fade_hook = safetyhook::create_mid(const_cast<uint8_t*>(wd_addr), &OnWorldDistanceFadeMidHook, safetyhook::MidHook::StartDisabled);
         if (s.world_distance_fade_hook && s.world_distance_fade_hook.enable()) clip_hooks_installed++;
      }
      if (VerifyReadableBytes(cc_addr, kCharaTooCloseExpected, sizeof(kCharaTooCloseExpected)))
      {
         s.chara_too_close_hook = safetyhook::create_inline(const_cast<uint8_t*>(cc_addr), reinterpret_cast<void*>(&HookedCharaIsCameraTooClose), safetyhook::InlineHook::StartDisabled);
         if (s.chara_too_close_hook && s.chara_too_close_hook.enable()) clip_hooks_installed++;
      }
      constexpr int kClipHooks = 3;
      clip_fade_hooks_ok.store(clip_hooks_installed == kClipHooks, std::memory_order_release);

      if (cull_hook_ok.load(std::memory_order_relaxed) && rail_ok)
         s.status = (clip_hooks_installed == kClipHooks)
            ? "Active (OBB 360-cull + FreeCam rail-wall + no whole-obj clip fade)"
            : "Active (OBB 360-cull + FreeCam rail-wall restore)";
      else if (cull_hook_ok.load(std::memory_order_relaxed))
         s.status = "Active (OBB 360-cull only; rail signature mismatch)";
      else
         s.status = "Signature mismatch (disabled safely)";
      if (occluder_patch_ok.load(std::memory_order_relaxed))
         s.status += " + no occluder pop-in";
   }

   inline void OnPresent(bool dxr_active, bool fade_sphere_active = true, bool in_cutscene_playback = false)
   {
      TryInstall();
      if (occluder_patch_ok.load(std::memory_order_acquire))
      {
         auto& s = Get();
         if (s.occluder_flag_addr)
         {
            const uint8_t want = (enabled && disable_software_occluder) ? 0u : s.occluder_orig_val;
            if (*s.occluder_flag_addr != want)
               *s.occluder_flag_addr = want;
         }
      }
      restore_rail_walls_atomic.store(restore_rail_walls_in_freecam, std::memory_order_relaxed);
      const bool base_clip = disable_native_clip_fade && fade_sphere_active;
      suppress_native_clip_fade.store(base_clip, std::memory_order_relaxed);
      suppress_world_fade.store(base_clip && disable_native_world_fade, std::memory_order_relaxed);
      // During normal cutscene playback our per-pixel stage fade sphere is disabled so foreground props stay solid;
      // let the game's own tight FMCharacter::IsCameraTooClose (char_radius + 40 cm ≈ 65-75 cm) run natively so
      // characters placed directly inside the camera lens fade out while normal OTS foregrounds (120+ cm) stay solid.
      suppress_chara_fade.store(base_clip && disable_native_chara_fade && !in_cutscene_playback, std::memory_order_relaxed);
      const float r_cm = (enabled && dxr_active && keep_radius_m > 0.f) ? (std::clamp(keep_radius_m, 0.f, 50.f) * 100.f) : 0.f;
      active_radius_cm.store(r_cm, std::memory_order_relaxed);
      stat_kept_last_frame.store(stat_kept_frame.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed);
   }

   inline void Shutdown(bool process_terminating = false)
   {
      active_radius_cm.store(0.f, std::memory_order_release);
      freecam_restore_active.store(false, std::memory_order_release);
      suppress_native_clip_fade.store(false, std::memory_order_release);
      suppress_world_fade.store(false, std::memory_order_release);
      suppress_chara_fade.store(false, std::memory_order_release);
      rail_helpers_ok.store(false, std::memory_order_release);
      clip_fade_hooks_ok.store(false, std::memory_order_release);
      const bool had_occluder = occluder_patch_ok.exchange(false, std::memory_order_acq_rel);
      if (process_terminating) return; // Avoid Windows Loader Lock deadlock on process termination
      auto& s = Get();
      if (had_occluder && s.occluder_flag_addr)
      {
         *s.occluder_flag_addr = s.occluder_orig_val;
         s.occluder_flag_addr = nullptr;
      }
      {
         const std::lock_guard lock(s.rail_replay_mutex);
         s.swallowed_apply_rail.clear();
         s.swallowed_hide_direct.clear();
      }
      if (s.cull_hook) (void)s.cull_hook.disable();
      if (s.apply_rail_hook) (void)s.apply_rail_hook.disable();
      if (s.hide_rail_hook) (void)s.hide_rail_hook.disable();
      if (s.world_occlusion_fade_hook) (void)s.world_occlusion_fade_hook.disable();
      if (s.world_distance_fade_hook) (void)s.world_distance_fade_hook.disable();
      if (s.chara_too_close_hook) (void)s.chara_too_close_hook.disable();
      const uint64_t deadline = GetTickCount64() + 50u;
      while (active_calls.load(std::memory_order_acquire) != 0u && GetTickCount64() < deadline)
         Sleep(0);
      s.cull_hook = {};
      s.apply_rail_hook = {};
      s.hide_rail_hook = {};
      s.world_occlusion_fade_hook = {};
      s.world_distance_fade_hook = {};
      s.chara_too_close_hook = {};
   }
}
