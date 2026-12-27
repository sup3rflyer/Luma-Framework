#pragma once

#include <safetyhook.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

// Battle depth precision for Blue Reflection (2017 DX11). Fixes surfaces that flicker through each other in the background of battles.
//  - The field camera has zNear = 50 cm. GameModeBattle (0x008E02B0 -> 0x0086A210) gives its own camera zNear = 10 cm and zFar = 1 km.
//    What the depth buffer can tell apart at a distance z is about z * z * 2^-24 / zNear, and the rounding of the game's vertex
//    shaders (world position * mW2P) grows with z / zNear: both are 5 times as coarse in battles. The game's scene depth is
//    D32_FLOAT_S8X24 already, whose steps between 0.5 and 1 (all that is farther than 20 cm) are as large as D24's: the format can't help.
//  - ktgl::CCamera::Update (0x004C63E0) rebuilds the projection from the camera's fields. We change zNear and zFar there, right before
//    it does, so every matrix, constant and the culling frustum of the frame come from the same values, as they do in the field.
//  - "enabled": raises zNear, but only while what is closest to the camera, measured in the depth buffer of the last frames, is at least
//    twice as far. It is back at the game's 10 cm after a camera cut, when something gets closer, and without measurements. Effects and
//    other transparent surfaces do not write depth: one that is closer than zNear gets cut open. That is why this is off by default.
//  - "far_clip" of OnPresent: zFar goes to 4 km. CameraTools::extended_far_clip is limited to zNear * 8000, less than the game's own
//    1 km here, so the mountains of some battle stages (s100, s104, s107, s110) were still cut off, along a line that moves with the camera.
namespace DepthPrecision
{
   inline bool enabled = true;

   constexpr float kGameNear = 10.f, kGameFar = 100000.f, kExtendedFar = 400000.f;
   // Never 50: that is the field camera's value. zNear itself tells which cameras are ours.
   constexpr float kLevels[] = { kGameNear, 16.f, 24.f, 32.f, 48.f };
   constexpr uint32_t kStableFrames = 12; // Measurements in a row that must agree before zNear goes up
   constexpr float kLatencyFrames = 6.f;  // From a measurement on the GPU to the frame that uses it, with some room
   constexpr uint32_t kMaxBlindFrames = 8;

   // Decides on zNear. No game or D3D access, see tests/depth_precision_test.cpp
   struct Policy
   {
      float near_cm = kGameNear;
      float eye[3] = {}, forward[3] = {};
      float speed = 0.f; // cm per camera update
      float last_depth = 0.f;
      uint32_t stable = 0, blind = 0;
      bool has_pose = false;
      uint32_t cuts = 0, raises = 0, drops = 0;

      void Reset()
      {
         near_cm = kGameNear;
         stable = 0;
         last_depth = 0.f;
      }

      void OnCamera(const float new_eye[3], const float look[3])
      {
         float d[3] = { look[0] - new_eye[0], look[1] - new_eye[1], look[2] - new_eye[2] };
         const float length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
         if (!std::isfinite(length) || length < 1e-3f) { Reset(); has_pose = false; return; }
         for (float& v : d) v /= length;
         if (has_pose)
         {
            const float m[3] = { new_eye[0] - eye[0], new_eye[1] - eye[1], new_eye[2] - eye[2] };
            const float moved = std::sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
            const float facing = d[0] * forward[0] + d[1] * forward[1] + d[2] * forward[2];
            if (moved > 60.f || facing < 0.97f) // About 14 degrees
            {
               Reset();
               speed = 0.f;
               cuts++;
            }
            else speed = (std::max)(moved, speed * 0.9f);
         }
         std::memcpy(eye, new_eye, sizeof(eye));
         std::memcpy(forward, d, sizeof(forward));
         has_pose = true;
      }

      void OnDepth(float nearest)
      {
         if (!std::isfinite(nearest) || nearest <= 0.f) return;
         blind = 0;
         const float closing = last_depth > 0.f ? (std::max)(last_depth - nearest, 0.f) : 0.f;
         last_depth = nearest;
         const float expected = nearest - (std::max)(closing, speed) * kLatencyFrames;
         if (near_cm > kGameNear && expected < near_cm * 1.5f)
         {
            near_cm = Highest(expected);
            stable = 0;
            drops++;
            return;
         }
         const float target = Highest(expected);
         if (target <= near_cm) { stable = 0; return; }
         if (++stable < kStableFrames) return;
         near_cm = target;
         stable = 0;
         raises++;
      }

      void OnFrame()
      {
         if (++blind > kMaxBlindFrames) Reset();
      }

      static float Highest(float nearest)
      {
         float result = kGameNear;
         for (const float level : kLevels) if (level * 2.f <= nearest) result = level;
         return result;
      }
   };

   struct Readback
   {
      ID3D11Buffer* staging = nullptr;
      uint32_t id = 0, age = 0;
      bool pending = false;
   };

   struct State
   {
      std::mutex mutex; // Policy: written by the game's camera update and by the readback
      Policy policy;
      std::mutex gpu_mutex; // Only ever try_lock: Present holds the D3D11 lock, waiting here for a thread that wants it would hang
      ID3D11Device* device = nullptr; // Not owned, only to notice another one
      ID3D11ComputeShader* shader = nullptr;
      ID3D11Buffer* result = nullptr;
      ID3D11UnorderedAccessView* result_uav = nullptr;
      Readback readbacks[4];
      uint32_t next = 0, last_id = 0;
      std::atomic<bool> measured = false;
      bool failed = false;
      safetyhook::InlineHook update_hook;
      uint32_t present_count = 0;
      std::string status = "Waiting for game frame...";
   };
   inline State& Get()
   {
      static State& s = *new State();
      return s;
   }

   inline std::atomic<bool> installed = false, hook_ok = false;
   inline std::atomic<bool> raise_near = false, extend_far = false; // Copies of the settings for the game's threads
   inline std::atomic<uint32_t> active_calls = 0;
   inline std::atomic<uint32_t> battle_updates = 0, idle_presents = 1000; // In battle while the first one moves
   // For the interface and the dev tools
   inline std::atomic<float> stat_near = 0.f, stat_far = 0.f, stat_nearest = 0.f;
   inline std::atomic<uint32_t> stat_raises = 0, stat_drops = 0, stat_cuts = 0;

   inline bool InBattle() { return idle_presents.load(std::memory_order_relaxed) < 10u; }

   inline bool IsBattleCamera(float zn, float zf, uint32_t flags)
   {
      if ((flags & 3u) != 0u) return false; // Orthographic, or swapped depth
      if (!(zf >= kGameFar - 1.f && zf <= kExtendedFar + 1.f)) return false; // The title screen and dressing room have 10 cm to 100 m
      for (const float level : kLevels) if (zn == level) return true;
      return false;
   }

   // Offsets in ktgl::CCamera: +0x08 eye, +0x18 look at, +0x138 zNear, +0x13C zFar, +0x148 flags, +0x159 projection must be rebuilt
   inline void AdjustCamera(uint8_t* camera)
   {
      float& zn = *reinterpret_cast<float*>(camera + 0x138);
      float& zf = *reinterpret_cast<float*>(camera + 0x13C);
      if (!IsBattleCamera(zn, zf, *reinterpret_cast<const uint32_t*>(camera + 0x148))) return;
      battle_updates.fetch_add(1, std::memory_order_relaxed);
      float new_near = kGameNear, new_far = kGameFar;
      if (extend_far.load(std::memory_order_relaxed)) new_far = kExtendedFar;
      if (raise_near.load(std::memory_order_relaxed))
      {
         const auto* const cam_eye = reinterpret_cast<const float*>(camera + 0x08);
         const auto* const cam_look = reinterpret_cast<const float*>(camera + 0x18);
         // 0x00CF9244 copies the battle camera onto the stack with eye=(0,0,0) and look=orig.look-orig.eye
         // for skybox rendering. Give it the active zNear/zFar without feeding (0,0,0) into Policy::OnCamera
         // (otherwise main_cam <-> sky_copy would trigger 2 false camera cuts every frame and pin zNear to 10 cm).
         const bool is_origin_sky_copy = (cam_eye[0] == 0.f && cam_eye[1] == 0.f && cam_eye[2] == 0.f);
         auto& s = Get();
         const std::lock_guard lock(s.mutex);
         if (!is_origin_sky_copy)
            s.policy.OnCamera(cam_eye, cam_look);
         new_near = s.policy.near_cm;
         stat_raises.store(s.policy.raises, std::memory_order_relaxed);
         stat_drops.store(s.policy.drops, std::memory_order_relaxed);
         stat_cuts.store(s.policy.cuts, std::memory_order_relaxed);
      }
      if (zn != new_near || zf != new_far)
      {
         zn = new_near;
         zf = new_far;
         camera[0x159] = 1;
      }
      stat_near.store(new_near, std::memory_order_relaxed);
      stat_far.store(new_far, std::memory_order_relaxed);
   }

   inline void* __fastcall HookedUpdate(uint8_t* camera, uint8_t force_view, uint8_t force_projection)
   {
      active_calls.fetch_add(1, std::memory_order_acquire);
      if (reinterpret_cast<uintptr_t>(camera) >= 0x10000u) AdjustCamera(camera);
      void* const result = Get().update_hook.fastcall<void*>(camera, force_view, force_projection);
      active_calls.fetch_sub(1, std::memory_order_release);
      return result;
   }

   inline bool InstallAt(uint8_t* base)
   {
      auto& s = Get();
      static constexpr uint8_t kUpdateBytes[24] = {
         0x44, 0x88, 0x44, 0x24, 0x18, 0x88, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C,
         0x24, 0x08, 0x48, 0x83, 0xEC, 0x38, 0xC6, 0x44, 0x24, 0x20, 0x00, 0x48
      };
      // The projection builder must read the fields we write: movss xmm3, [CCamera + 0x138]
      static constexpr uint8_t kNearBytes[8] = { 0xF3, 0x0F, 0x10, 0x99, 0x38, 0x01, 0x00, 0x00 };
      const auto matches = [](const uint8_t* address, const uint8_t* expected, size_t size)
      {
         MEMORY_BASIC_INFORMATION mbi = {};
         if (VirtualQuery(address, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
         if (size > uintptr_t(mbi.BaseAddress) + mbi.RegionSize - uintptr_t(address)) return false;
         return std::memcmp(address, expected, size) == 0;
      };
      if (!matches(base + 0x004C63E0u, kUpdateBytes, sizeof(kUpdateBytes)) || !matches(base + 0x004C757Bu, kNearBytes, sizeof(kNearBytes)))
      {
         s.status = "Signature mismatch (disabled safely)";
         return false;
      }
      s.update_hook = safetyhook::create_inline(base + 0x004C63E0u, reinterpret_cast<void*>(&HookedUpdate), safetyhook::InlineHook::StartDisabled);
      if (!s.update_hook || !s.update_hook.enable())
      {
         s.update_hook = {};
         s.status = "Hook failed (disabled safely)";
         return false;
      }
      s.status = "Active";
      hook_ok.store(true, std::memory_order_release);
      return true;
   }

   inline void TryInstall()
   {
      if (installed.load(std::memory_order_acquire)) return;
      auto& s = Get();
      if (++s.present_count < 30) return; // Wait until SteamStub has unpacked .text
      installed.store(true, std::memory_order_release);
      auto* const exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(L"BLUE_REFLECTION.exe"));
      if (!exe) { s.status = "Inactive (non-game host)"; return; }
      InstallAt(exe);
   }

   // Distance to the closest pixel. "wid" (0x2E6CAA73) has the projection to world matrix of the same frame at c73, whose last
   // column turns depth into 1 / distance: no guess about which zNear the GPU's frame was made with.
   // Precompiled cs_5_0 bytecode (fxc /T cs_5_0 /E main /O3 /WX /Qstrip_reflect /Qstrip_debug) so no runtime D3DCompile / d3dcompiler.lib is needed.
   // HLSL source:
   //   cbuffer Wid : register(b0) { float4 unused[73]; row_major float4x4 mP2W; };
   //   Texture2D<float> depth : register(t0);
   //   RWByteAddressBuffer result : register(u0);
   //   groupshared uint nearest;
   //   [numthreads(8, 8, 1)]
   //   void main(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex)
   //   {
   //      if (index == 0) nearest = 0x7F7FFFFF;
   //      GroupMemoryBarrierWithGroupSync();
   //      const int2 p = id.xy * 2;
   //      uint width, height;
   //      depth.GetDimensions(width, height);
   //      if (all(p < int2(width, height)))
   //      {
   //         const int2 q = min(p + 1, int2(width, height) - 1);
   //         const float d = min(min(depth[p], depth[int2(q.x, p.y)]), min(depth[int2(p.x, q.y)], depth[q]));
   //         const float w = d * mP2W._m23 + mP2W._m33;
   //         if (d < 1.0 && w > 0.0) InterlockedMin(nearest, asuint(1.0 / w));
   //      }
   //      GroupMemoryBarrierWithGroupSync();
   //      if (index == 0) result.InterlockedMin(0, nearest);
   //   }
   static constexpr uint8_t kNearestCSBytecode[] = {
      0x44, 0x58, 0x42, 0x43, 0x26, 0xF2, 0x3A, 0xD7, 0x24, 0x06, 0x4F, 0xE9, 0x31, 0x34, 0xE4, 0x94,
      0xC9, 0xAF, 0xC4, 0x25, 0x01, 0x00, 0x00, 0x00, 0x3C, 0x04, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
      0x2C, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x00, 0x00, 0x4C, 0x00, 0x00, 0x00, 0x49, 0x53, 0x47, 0x4E,
      0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x4F, 0x53, 0x47, 0x4E,
      0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x53, 0x48, 0x45, 0x58,
      0xE8, 0x03, 0x00, 0x00, 0x50, 0x00, 0x05, 0x00, 0xFA, 0x00, 0x00, 0x00, 0x6A, 0x08, 0x00, 0x01,
      0x59, 0x00, 0x00, 0x04, 0x46, 0x8E, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x4D, 0x00, 0x00, 0x00,
      0x58, 0x18, 0x00, 0x04, 0x00, 0x70, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x55, 0x55, 0x00, 0x00,
      0x9D, 0x00, 0x00, 0x03, 0x00, 0xE0, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x5F, 0x00, 0x00, 0x02,
      0x00, 0x40, 0x02, 0x00, 0x5F, 0x00, 0x00, 0x02, 0x32, 0x00, 0x02, 0x00, 0x68, 0x00, 0x00, 0x02,
      0x03, 0x00, 0x00, 0x00, 0x9F, 0x00, 0x00, 0x04, 0x00, 0xF0, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x04, 0x00, 0x00, 0x00, 0x9B, 0x00, 0x00, 0x04, 0x08, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00,
      0x01, 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x02, 0x0A, 0x40, 0x02, 0x00, 0xA6, 0x00, 0x00, 0x07,
      0x12, 0xF0, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x01, 0x40, 0x00, 0x00, 0xFF, 0xFF, 0x7F, 0x7F, 0x15, 0x00, 0x00, 0x01, 0xBE, 0x18, 0x00, 0x01,
      0x29, 0x00, 0x00, 0x09, 0x32, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0x00, 0x02, 0x00,
      0x02, 0x40, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x3D, 0x10, 0x00, 0x89, 0xC2, 0x00, 0x00, 0x80, 0x43, 0x55, 0x15, 0x00,
      0x32, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x46, 0x7E, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x22, 0x00, 0x00, 0x07, 0xC2, 0x00, 0x10, 0x00,
      0x01, 0x00, 0x00, 0x00, 0x06, 0x04, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x04, 0x10, 0x00,
      0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x07, 0x42, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x3A, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x2A, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x1F, 0x00, 0x04, 0x03, 0x2A, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x23, 0x00, 0x00, 0x0E,
      0xC2, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x06, 0x04, 0x02, 0x00, 0x02, 0x40, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
      0x02, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x01, 0x00, 0x00, 0x00, 0x1E, 0x00, 0x00, 0x0A, 0x32, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x46, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x40, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF,
      0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x25, 0x00, 0x00, 0x07,
      0x32, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x46, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00,
      0xE6, 0x0A, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x36, 0x00, 0x00, 0x05, 0x42, 0x00, 0x10, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x01, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2D, 0x00, 0x00, 0x89,
      0xC2, 0x00, 0x00, 0x80, 0x43, 0x55, 0x15, 0x00, 0x12, 0x00, 0x10, 0x00, 0x02, 0x00, 0x00, 0x00,
      0x46, 0x0A, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0x7E, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x36, 0x00, 0x00, 0x05, 0xC2, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x56, 0x09, 0x10, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x2D, 0x00, 0x00, 0x89, 0xC2, 0x00, 0x00, 0x80, 0x43, 0x55, 0x15, 0x00,
      0x22, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x86, 0x0F, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x16, 0x7E, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x33, 0x00, 0x00, 0x07, 0x22, 0x00, 0x10, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x1A, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x10, 0x00,
      0x02, 0x00, 0x00, 0x00, 0x36, 0x00, 0x00, 0x05, 0x82, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x1A, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x2D, 0x00, 0x00, 0x89, 0xC2, 0x00, 0x00, 0x80,
      0x43, 0x55, 0x15, 0x00, 0x12, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC6, 0x0A, 0x10, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x46, 0x7E, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2D, 0x00, 0x00, 0x89,
      0xC2, 0x00, 0x00, 0x80, 0x43, 0x55, 0x15, 0x00, 0x42, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x46, 0x0F, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x96, 0x7C, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x33, 0x00, 0x00, 0x07, 0x12, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2A, 0x00, 0x10, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x33, 0x00, 0x00, 0x07,
      0x12, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x1A, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x32, 0x00, 0x00, 0x0B, 0x22, 0x00, 0x10, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3A, 0x80, 0x20, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x4B, 0x00, 0x00, 0x00, 0x3A, 0x80, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x4C, 0x00, 0x00, 0x00, 0x31, 0x00, 0x00, 0x07, 0x12, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x0A, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x40, 0x00, 0x00, 0x00, 0x00, 0x80, 0x3F,
      0x31, 0x00, 0x00, 0x07, 0x42, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x40, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x1A, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x07,
      0x12, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2A, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x0A, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F, 0x00, 0x04, 0x03, 0x0A, 0x00, 0x10, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x0E, 0x00, 0x00, 0x0A, 0x12, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x02, 0x40, 0x00, 0x00, 0x00, 0x00, 0x80, 0x3F, 0x00, 0x00, 0x80, 0x3F, 0x00, 0x00, 0x80, 0x3F,
      0x00, 0x00, 0x80, 0x3F, 0x1A, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0xB1, 0x00, 0x00, 0x07,
      0x00, 0xF0, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x0A, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x15, 0x00, 0x00, 0x01, 0x15, 0x00, 0x00, 0x01,
      0xBE, 0x18, 0x00, 0x01, 0x1F, 0x00, 0x00, 0x02, 0x0A, 0x40, 0x02, 0x00, 0xA5, 0x00, 0x00, 0x07,
      0x12, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x06, 0xF0, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0xB1, 0x00, 0x00, 0x07, 0x00, 0xE0, 0x11, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x01, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x10, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x15, 0x00, 0x00, 0x01, 0x3E, 0x00, 0x00, 0x01,
   };

   inline void ReleaseGPU(State& s)
   {
      const auto release = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
      release(s.shader);
      release(s.result_uav);
      release(s.result);
      for (auto& r : s.readbacks) { release(r.staging); r.pending = false; }
      s.device = nullptr;
      s.next = 0;
      s.failed = false;
   }

   inline bool EnsureGPU(State& s, ID3D11Device* device)
   {
      if (s.device != device)
      {
         ReleaseGPU(s);
         s.device = device;
      }
      if (s.failed) return false;
      if (s.shader) return true;
      s.failed = true;
      const HRESULT created = device->CreateComputeShader(kNearestCSBytecode, sizeof(kNearestCSBytecode), nullptr, &s.shader);
      if (FAILED(created)) return false;
      const D3D11_BUFFER_DESC desc = { 16, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0 };
      if (FAILED(device->CreateBuffer(&desc, nullptr, &s.result))) return false;
      D3D11_UNORDERED_ACCESS_VIEW_DESC view = {};
      view.Format = DXGI_FORMAT_R32_TYPELESS;
      view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
      view.Buffer.NumElements = 4;
      view.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
      if (FAILED(device->CreateUnorderedAccessView(s.result, &view, &s.result_uav))) return false;
      for (auto& r : s.readbacks)
      {
         const D3D11_BUFFER_DESC staging = { 16, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
         if (FAILED(device->CreateBuffer(&staging, nullptr, &r.staging))) return false;
      }
      s.failed = false;
      return true;
   }

   inline void Measure(State& s, ID3D11Device* device, ID3D11DeviceContext* context, ID3D11ShaderResourceView* depth, ID3D11Buffer* constants)
   {
      if (!depth || !constants) return;
      Readback& readback = s.readbacks[s.next];
      if (readback.pending || !EnsureGPU(s, device)) return; // The GPU is far behind: skip a frame rather than wait
      D3D11_BUFFER_DESC constants_desc;
      constants->GetDesc(&constants_desc);
      ID3D11Resource* resource = nullptr;
      depth->GetResource(&resource);
      ID3D11Texture2D* texture = nullptr;
      if (resource) { (void)resource->QueryInterface(&texture); resource->Release(); }
      if (!texture) return;
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      texture->Release();
      if (constants_desc.ByteWidth < 77 * 16 || (desc.BindFlags & D3D11_BIND_DEPTH_STENCIL) == 0 || desc.SampleDesc.Count != 1) return;

      ID3D11ComputeShader* old_shader = nullptr;
      ID3D11ClassInstance* old_instances[256] = {};
      UINT old_instance_count = 256;
      ID3D11Buffer* old_constants = nullptr;
      ID3D11ShaderResourceView* old_srv = nullptr;
      ID3D11UnorderedAccessView* old_uav = nullptr;
      context->CSGetShader(&old_shader, old_instances, &old_instance_count);
      context->CSGetConstantBuffers(0, 1, &old_constants);
      context->CSGetShaderResources(0, 1, &old_srv);
      context->CSGetUnorderedAccessViews(0, 1, &old_uav);

      // The second value tells whether a copy that was recorded in a command list has been executed yet
      const UINT start[4] = { 0x7F7FFFFFu, ++s.last_id, 0u, 0u };
      const UINT keep = UINT(-1);
      context->UpdateSubresource(s.result, 0, nullptr, start, 0, 0);
      context->CSSetShader(s.shader, nullptr, 0);
      context->CSSetConstantBuffers(0, 1, &constants);
      context->CSSetUnorderedAccessViews(0, 1, &s.result_uav, &keep);
      context->CSSetShaderResources(0, 1, &depth);
      context->Dispatch((desc.Width + 15) / 16, (desc.Height + 15) / 16, 1);

      context->CSSetUnorderedAccessViews(0, 1, &old_uav, &keep);
      context->CSSetShaderResources(0, 1, &old_srv);
      context->CSSetConstantBuffers(0, 1, &old_constants);
      context->CSSetShader(old_shader, old_instances, old_instance_count);
      context->CopyResource(readback.staging, s.result);
      readback.id = s.last_id;
      readback.age = 0;
      readback.pending = true;
      s.next = (s.next + 1) % std::size(s.readbacks);
      if (old_shader) old_shader->Release();
      for (UINT i = 0; i < old_instance_count; i++) if (old_instances[i]) old_instances[i]->Release();
      if (old_constants) old_constants->Release();
      if (old_srv) old_srv->Release();
      if (old_uav) old_uav->Release();
   }

   // Call right before the game's (or our) "wid" draw, 0x2E6CAA73: the GBuffer is complete, t5 is the scene depth. Only works in battles.
   inline void OnShadowMask(ID3D11Device* device, ID3D11DeviceContext* context)
   {
      if (!raise_near.load(std::memory_order_relaxed) || !hook_ok.load(std::memory_order_relaxed) || !InBattle()) return;
      auto& s = Get();
      const std::unique_lock lock(s.gpu_mutex, std::try_to_lock);
      if (!lock || s.measured.exchange(true)) return; // Once per frame
      ID3D11ShaderResourceView* depth = nullptr;
      ID3D11Buffer* constants = nullptr;
      context->PSGetShaderResources(5, 1, &depth);
      context->PSGetConstantBuffers(0, 1, &constants);
      Measure(s, device, context, depth, constants);
      if (depth) depth->Release();
      if (constants) constants->Release();
   }

   inline void Harvest(State& s, ID3D11DeviceContext* immediate)
   {
      for (uint32_t i = 0; i < std::size(s.readbacks); i++) // Oldest first
      {
         Readback& r = s.readbacks[(s.next + i) % std::size(s.readbacks)];
         if (!r.pending) continue;
         D3D11_MAPPED_SUBRESOURCE mapped;
         const HRESULT hr = immediate->Map(r.staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
         if (hr == DXGI_ERROR_WAS_STILL_DRAWING) break;
         if (FAILED(hr)) { r.pending = false; continue; }
         const float nearest = *static_cast<const float*>(mapped.pData);
         const uint32_t id = static_cast<const uint32_t*>(mapped.pData)[1];
         immediate->Unmap(r.staging, 0);
         if (id != r.id)
         {
            if (++r.age > 60u) r.pending = false; // Its command list was dropped
            break;
         }
         r.pending = false;
         stat_nearest.store(nearest, std::memory_order_relaxed);
         const std::lock_guard lock(s.mutex);
         s.policy.OnDepth(nearest);
      }
   }

   // "far_clip": the setting of the extended view distance, CameraTools::extended_far_clip
   inline void OnPresent(ID3D11Device* device, ID3D11DeviceContext* immediate, bool far_clip)
   {
      TryInstall();
      if (!hook_ok.load(std::memory_order_acquire)) return;
      extend_far.store(far_clip, std::memory_order_relaxed);
      raise_near.store(enabled, std::memory_order_relaxed);
      if (battle_updates.exchange(0, std::memory_order_relaxed) != 0u) idle_presents.store(0, std::memory_order_relaxed);
      else if (idle_presents.load(std::memory_order_relaxed) < 1000u) idle_presents.fetch_add(1, std::memory_order_relaxed);
      auto& s = Get();
      {
         const std::lock_guard lock(s.mutex);
         if (!enabled || !InBattle()) // Start from the game's value next time
         {
            s.policy.Reset();
            s.policy.has_pose = false;
         }
         else s.policy.OnFrame();
      }
      s.measured.store(false);
      if (!enabled || !device || !immediate) return;
      const std::unique_lock lock(s.gpu_mutex, std::try_to_lock);
      if (lock && EnsureGPU(s, device)) Harvest(s, immediate); // Also compiles the shader ahead of the first battle
   }

   inline void OnDestroyDevice()
   {
      auto& s = Get();
      const std::unique_lock lock(s.gpu_mutex, std::try_to_lock);
      if (lock) ReleaseGPU(s);
   }

   inline void Shutdown(bool process_terminating = false)
   {
      raise_near.store(false, std::memory_order_release);
      extend_far.store(false, std::memory_order_release);
      hook_ok.store(false, std::memory_order_release);
      if (process_terminating) return;
      auto& s = Get();
      if (s.update_hook) (void)s.update_hook.disable();
      const uint64_t deadline = GetTickCount64() + 50u;
      while (active_calls.load(std::memory_order_acquire) != 0u && GetTickCount64() < deadline) Sleep(0);
      s.update_hook = {};
      OnDestroyDevice();
   }
}
