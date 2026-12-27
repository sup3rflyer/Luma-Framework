#pragma once

#include "fast_load.h"

// The white patch in front of Yuzu's ears. It is a mistake in the game's models, not in a shader.
// The hair there is a separate piece of 30 vertices (both ears), 0.3 cm above the rest of the hair. All other hair has its own shader settings (vHDifCtl, v2ndRefColor, vRefShift, ...).
// The settings of this piece are missing in four of Yuzu's outfits (school, reflector, and two more), and vHDifCtl is zero in 16 others. So the light on it doesn't match the hair around it.
// In the last two outfits Gust merged the piece into the main hair, with the same positions and texture coordinates, so there it uses the settings of the main hair. This does the same for the other 20:
// when a model was loaded, the piece gets the number of the main hair's settings. Material, texture and vertex format are the same for both, and the files of the game stay as they are.
namespace HairMaterialFix
{
   inline bool enabled = true; // For the models that are loaded from then on

   constexpr uint32_t kSite = 0x00A7849F; // mov [r13+0x88], r15: end of the function that reads the submeshes of a model (0x00A783C0), only if all of them could be read
   constexpr uint32_t kMaxSubmeshes = 4096;
   constexpr uint32_t kTuftVertices = 30, kTuftIndices = 102, kMainVertices = 2206, kMainIndices = 10164; // The same in all 20 models, and nobody else has both

   enum Field : uint32_t { kSettings = 3, kShaderSettings = 5, kMaterial = 6, kVertexCount = 11, kIndexCount = 13 }; // Submesh, in 4 bytes. The first two are the same in all submeshes of all characters

   struct State
   {
      safetyhook::MidHook hook;
      uint32_t tries = 0;
      bool install_done = false;
      const char* status = "Waiting for game code...";
   };
   inline State& Get()
   {
      static State& s = *new State();
      return s;
   }

   inline std::atomic<bool> hook_ok = false, active = false;
   inline std::atomic<uint32_t> active_calls = 0;
   inline std::atomic<uint32_t> models_seen = 0, tufts_fixed = 0;

   // "submeshes" as the game keeps them: pointers to 36 bytes and the ranges behind them. Returns how many were changed
   inline uint32_t Fix(uint32_t* const* submeshes, uint32_t count)
   {
      if (count > kMaxSubmeshes) return 0;
      uint32_t fixed = 0;
      for (uint32_t i = 0; i < count; i++)
      {
         uint32_t* const tuft = submeshes[i];
         if (tuft[8] == 0 || tuft[kVertexCount] != kTuftVertices || tuft[kIndexCount] != kTuftIndices) continue;
         for (uint32_t j = 0; j < count; j++)
         {
            const uint32_t* const main = submeshes[j];
            if (main[8] == 0 || main[kVertexCount] != kMainVertices || main[kIndexCount] != kMainIndices || main[kMaterial] != tuft[kMaterial]) continue;
            if (tuft[kShaderSettings] == main[kShaderSettings]) break;
            tuft[kSettings] = main[kSettings];
            tuft[kShaderSettings] = main[kShaderSettings];
            fixed++;
            break;
         }
      }
      return fixed;
   }

   // On the loader's threads. r15: uint32_t count, then pointers from +8
   inline void OnSubmeshes(safetyhook::Context& ctx)
   {
      active_calls.fetch_add(1, std::memory_order_acquire);
      if (active.load(std::memory_order_relaxed) && ctx.r15 >= 0x10000u)
      {
         models_seen.fetch_add(1, std::memory_order_relaxed);
         if (const uint32_t fixed = Fix(reinterpret_cast<uint32_t* const*>(ctx.r15 + 8u), *reinterpret_cast<const uint32_t*>(ctx.r15)))
            tufts_fixed.fetch_add(fixed, std::memory_order_relaxed);
      }
      active_calls.fetch_sub(1, std::memory_order_release);
   }

   // False if the code isn't the one we know, or isn't unpacked yet
   inline bool InstallAt(uint8_t* site)
   {
      // cmp rsi, rbp / jb / mov [r12], rbx / mov al, 1 / mov [r13+0x88], r15 / mov rdi, [rsp+0x28]
      static constexpr uint8_t kBytes[23] = {
         0x48, 0x3B, 0xF5, 0x72, 0xA7, 0x49, 0x89, 0x1C, 0x24, 0xB0, 0x01,
         0x4D, 0x89, 0xBD, 0x88, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x7C, 0x24, 0x28
      };
      if (!FastLoad::Matches(site - 11, kBytes, sizeof(kBytes))) return false;
      hook_ok.store(FastLoad::Hook(Get().hook, site, OnSubmeshes), std::memory_order_release);
      return true;
   }

   // Call on every Present. The hook goes in on the first one that finds the code unpacked by SteamStub, which is before the first character
   inline void OnPresent()
   {
      active.store(enabled, std::memory_order_relaxed);
      auto& s = Get();
      if (s.install_done) return;
      auto* const exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(L"BLUE_REFLECTION.exe"));
      if (!exe) s.status = "Inactive (non-game host)";
      else if (InstallAt(exe + kSite)) s.status = hook_ok ? "Active" : "Hook failed (disabled safely)";
      else if (++s.tries < FastLoad::kMaxInstallTries) return;
      else s.status = "Signature mismatch (disabled safely)";
      s.install_done = true;
      if (exe) reshade::log::message(hook_ok ? reshade::log::level::info : reshade::log::level::warning, (std::string("Blue Reflection HairMaterialFix: ") + s.status).c_str());
   }

   inline void Shutdown(bool process_terminating = false)
   {
      active.store(false, std::memory_order_release);
      hook_ok.store(false, std::memory_order_release);
      if (process_terminating) return; // The other threads are gone, and maybe were stopped in the middle of something
      auto& s = Get();
      s.install_done = true;
      if (s.hook) (void)s.hook.disable();
      const uint64_t deadline = GetTickCount64() + 50u;
      while (active_calls.load(std::memory_order_acquire) != 0u && GetTickCount64() < deadline) Sleep(0);
      s.hook = {};
      s.status = "Off";
   }
}
