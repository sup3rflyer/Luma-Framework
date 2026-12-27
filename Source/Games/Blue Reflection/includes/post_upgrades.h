#pragma once

#include "constant_watch.h"
#include "shadows.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

// Toggleable shader replacements for:
//  1. Skin screen-space SSS ("s4": 0x3C27882E H, 0xF8E03A4B V) -> depth-aware, skin-mask-aware, clamped-radius SSS (fixes close-up "shell echo").
//  2. Screen-Space Reflections ("rlr": 0x30BF4818 trace, 0x82B7A1AA mip blur; "mrlr": 0x04C34C60 merge) -> jitter-aligned, smooth diffused reflections with artifact guards.
//  3. Water ("objectriver_gb": 0x48DAFA39 GBuffer, "ds-cllrr": 0x9270319C lighting) -> layered ripples, shallow meniscus & crisp Fresnel preserving art direction.
//  4. Always-Animated Water -> keeps swater (0x5A758122), objectriver_gb (0xC11E3F68), and objectriver (0xB623F422) UV scroll offsets continuously animated even on cutscene shots where the game freezes water time.
namespace PostUpgrades
{
   constexpr uint32_t sss_h_hash = 0x3C27882E;
   constexpr uint32_t sss_v_hash = 0xF8E03A4B;
   constexpr uint32_t rlr_trace_hash = 0x30BF4818;
   constexpr uint32_t rlr_mip_hash = 0x82B7A1AA;
   constexpr uint32_t mrlr_merge_hash = 0x04C34C60;
   constexpr uint32_t water_gb_hash = 0x48DAFA39;
   constexpr uint32_t water_light_hash = 0x9270319C;

   // Water vertex shader hashes whose CB0 holds animated UV scroll offsets
   constexpr uint32_t swater_vs_hash = 0x5A758122u;         // cb0[40].zw = swTrs.zw (floats 162, 163)
   constexpr uint32_t river_gb_vs_hash = 0xC11E3F68u;       // cb0[9].xy (36, 37) + cb0[11].xy (44, 45)
   constexpr uint32_t river_fwd_vs_hash = 0xB623F422u;      // cb0[27].xy (108, 109)

   inline bool smooth_skin_sss = true;
   inline bool upgrade_reflections = true;
   inline bool upgrade_water = true;
   inline bool always_animate_water = true;

   inline std::atomic<uint32_t> sss_draws = 0, ssr_draws = 0, water_draws = 0;
   inline std::atomic<uint32_t> water_fwd_river_draws = 0, water_cwater_draws = 0, water_swater_draws = 0;
   inline std::atomic<uint32_t> water_unfrozen_draws = 0;
   inline std::atomic<uint32_t> water_passes_skipped = 0, ssr_mips_skipped = 0, ssr_depth_skipped = 0; // See "SkipDeadPass"

   struct WaterScrollTrack
   {
      bool initialized = false;
      uint64_t last_frame = 0;
      float prev_raw[4] = {};
      float vel[4] = {};
      bool has_vel = false;
      float extra[4] = {};
      uint32_t frozen_frames = 0;
      com_ptr<ID3D11Buffer> patched_cb;
      UINT patched_cb_size = 0;
   };

   // Passes of the game whose result nobody reads, see "SkipDeadPass". Belongs to the thread that records the scene
   struct DeadPasses
   {
      uint64_t frame = 0; // Counts the lighting passes

      // Water. The game draws: skin (vertical), copy of the scene, copy of the depth, [water into the G-buffer], shadow mask of the water, its lighting
      enum class Water : uint8_t { None, Skin, SceneCopy, DepthCopy, MaskSkipped } water = Water::None;
      int water_ref = -1;       // The lighting pass only touches what has this stencil value. Known after it was drawn once
      bool water_lit = false;   // Since the last composite pass
      bool watch_tags = false;  // Only in scenes with these passes
      bool tagged = true;       // Something was drawn that may have left this value, water or not
      com_ptr<ID3D11DepthStencilState> last_depth; // Of the last draw, with what follows from it
      UINT last_ref = 0;

      // Reflections
      bool mips_skipped = false;    // In this frame
      bool depth_skipped = false;   // In this frame
      com_ptr<ID3D11Resource> depth; // The half-size depth that the trace pass read last. Only made for it
      uint64_t trace_frame = 0;
      uint32_t trace_frames = 0;    // How many had it
      bool depth_has_readers = false;
      bool check_readers = false;
      std::unordered_set<uint32_t> checked_readers;
   };

   struct DeviceState
   {
      DeadPasses dead_passes;
      com_ptr<ID3D11Buffer> ssr_cb;
      float last_jitter[4] = { FLT_MAX, FLT_MAX, -1.f, -1.f };
      uint64_t frame_serial = 0;
      float frame_dt = 1.f / 60.f;
      WaterScrollTrack swater_track;
      WaterScrollTrack river_gb_track;
      WaterScrollTrack river_fwd_track;
   };

   inline void OnFrameTick(DeviceState& state, float dt)
   {
      state.frame_serial++;
      state.frame_dt = std::clamp(dt, 0.001f, 0.1f);
   }

   inline void RegisterShaders()
   {
      constexpr auto ps = reshade::api::pipeline_subobject_type::pixel_shader;
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Skin SSS H"), ShaderDefinition{ "Luma_BR_SkinSSS", ps, nullptr, "main", { { "SSS_VERTICAL", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Skin SSS V"), ShaderDefinition{ "Luma_BR_SkinSSS", ps, nullptr, "main", { { "SSS_VERTICAL", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR SSR Trace"), ShaderDefinition{ "Luma_BR_SSR", ps, nullptr, "main", { { "SSR_PASS", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR SSR Mip"), ShaderDefinition{ "Luma_BR_SSR", ps, nullptr, "main", { { "SSR_PASS", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR SSR Merge"), ShaderDefinition{ "Luma_BR_SSR", ps, nullptr, "main", { { "SSR_PASS", "2" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Water GBuffer"), ShaderDefinition{ "Luma_BR_Water", ps, nullptr, "main", { { "WATER_PASS", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Water Lighting"), ShaderDefinition{ "Luma_BR_Water", ps, nullptr, "main", { { "WATER_PASS", "1" } } });
   }

   inline bool PatchWaterScrollCB(
      ID3D11Device* device,
      ID3D11DeviceContext* context,
      DeviceState& state,
      uint32_t vs_hash,
      com_ptr<ID3D11Buffer>& out_original_vs_cb0)
   {
      if (!always_animate_water || !device || !context) return false;

      WaterScrollTrack* track = nullptr;
      uint32_t idx[4] = { 0, 0, 0, 0 };
      uint32_t count = 0;
      float fallback_vel[4] = {};

      if (vs_hash == swater_vs_hash)
      {
         track = &state.swater_track;
         idx[0] = 162u; idx[1] = 163u; count = 2u;
         fallback_vel[0] = 0.018f; fallback_vel[1] = 0.012f;
      }
      else if (vs_hash == river_gb_vs_hash)
      {
         track = &state.river_gb_track;
         idx[0] = 36u; idx[1] = 37u; idx[2] = 44u; idx[3] = 45u; count = 4u;
         fallback_vel[0] = 0.015f; fallback_vel[1] = 0.025f; fallback_vel[2] = -0.010f; fallback_vel[3] = 0.020f;
      }
      else if (vs_hash == river_fwd_vs_hash)
      {
         track = &state.river_fwd_track;
         idx[0] = 108u; idx[1] = 109u; count = 2u;
         fallback_vel[0] = 0.015f; fallback_vel[1] = 0.025f;
      }
      else
      {
         return false;
      }

      com_ptr<ID3D11Buffer> vs_cb0;
      context->VSGetConstantBuffers(0, 1, &vs_cb0);
      if (!vs_cb0) return false;

      D3D11_BUFFER_DESC bdesc = {};
      vs_cb0->GetDesc(&bdesc);
      const UINT max_idx = idx[count - 1u];
      const UINT min_bytes = (max_idx + 1u) * sizeof(float);
      if (bdesc.ByteWidth < min_bytes || bdesc.ByteWidth > ConstantWatch::size) return false;

      alignas(16) std::byte cb_bytes[ConstantWatch::size];
      if (!ConstantWatch::Get(vs_cb0.get(), bdesc.ByteWidth, cb_bytes)) return false;

      auto* const f = reinterpret_cast<float*>(cb_bytes);
      float raw[4] = {};
      for (uint32_t i = 0; i < count; i++)
      {
         raw[i] = f[idx[i]];
         if (!std::isfinite(raw[i])) return false;
      }

      if (!track->initialized)
      {
         std::memcpy(track->prev_raw, raw, sizeof(raw));
         track->last_frame = state.frame_serial;
         track->frozen_frames = 0;
         track->initialized = true;
      }
      else if (track->last_frame != state.frame_serial)
      {
         const float dt = state.frame_dt;
         float max_delta = 0.f;
         for (uint32_t i = 0; i < count; i++)
            max_delta = (std::max)(max_delta, std::fabs(raw[i] - track->prev_raw[i]));

         if (max_delta > 1e-6f)
         {
            // Game is actively scrolling water: track its velocity (ignoring sudden cutscene teleport jumps)
            if (max_delta < 0.25f)
            {
               for (uint32_t i = 0; i < count; i++)
               {
                  const float v = std::clamp((raw[i] - track->prev_raw[i]) / dt, -0.45f, 0.45f);
                  track->vel[i] = track->has_vel ? (track->vel[i] * 0.8f + v * 0.2f) : v;
               }
               track->has_vel = true;
            }
            track->frozen_frames = 0;
            std::memcpy(track->prev_raw, raw, sizeof(raw));
         }
         else
         {
            // Cutscene shot froze water scroll: smoothly continue advancing with last observed (or gentle fallback) velocity
            track->frozen_frames++;
            if (track->frozen_frames >= 2u)
            {
               for (uint32_t i = 0; i < count; i++)
               {
                  const float v = track->has_vel ? track->vel[i] : fallback_vel[i];
                  track->extra[i] += v * dt;
                  if (std::fabs(track->extra[i]) > 64.f)
                     track->extra[i] = std::fmod(track->extra[i], 64.f);
               }
            }
         }
         track->last_frame = state.frame_serial;
      }

      float max_extra = 0.f;
      for (uint32_t i = 0; i < count; i++)
         max_extra = (std::max)(max_extra, std::fabs(track->extra[i]));
      if (max_extra <= 1e-6f) return false;

      for (uint32_t i = 0; i < count; i++)
         f[idx[i]] = raw[i] + track->extra[i];

      const UINT aligned_size = (bdesc.ByteWidth + 15u) & ~15u;
      if (!track->patched_cb || track->patched_cb_size != aligned_size)
      {
         track->patched_cb.reset();
         const CD3D11_BUFFER_DESC pdesc(aligned_size, D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(device->CreateBuffer(&pdesc, nullptr, &track->patched_cb)) || !track->patched_cb)
            return false;
         track->patched_cb_size = aligned_size;
      }

      context->UpdateSubresource(track->patched_cb.get(), 0, nullptr, cb_bytes, 0, 0);
      out_original_vs_cb0 = std::move(vs_cb0);
      ID3D11Buffer* new_cb = track->patched_cb.get();
      context->VSSetConstantBuffers(0, 1, &new_cb);
      water_unfrozen_draws.fetch_add(1, std::memory_order_relaxed);
      return true;
   }

   // The stencil value that a pixel needs for the pass that is bound, and above it the bits that count. -1 if it isn't as simple as that
   inline int GetTestedStencil(ID3D11DeviceContext* context)
   {
      com_ptr<ID3D11DepthStencilState> depth;
      com_ptr<ID3D11DepthStencilView> view;
      UINT ref = 0;
      context->OMGetDepthStencilState(&depth, &ref);
      context->OMGetRenderTargets(0, nullptr, &view);
      if (!depth || !view) return -1;
      D3D11_DEPTH_STENCIL_DESC desc;
      depth->GetDesc(&desc);
      const bool keeps = desc.StencilWriteMask == 0 || desc.FrontFace.StencilFailOp == D3D11_STENCIL_OP_KEEP;
      return desc.StencilEnable && desc.FrontFace.StencilFunc == D3D11_COMPARISON_EQUAL && (ref & desc.StencilReadMask) != 0 && keeps ? int((ref & desc.StencilReadMask) | UINT(desc.StencilReadMask) << 8) : -1;
   }

   // Whether the next draw can leave this stencil value
   inline bool MayWriteStencil(ID3D11DeviceContext* context, DeadPasses& passes, int value)
   {
      com_ptr<ID3D11DepthStencilState> depth;
      UINT ref = 0;
      context->OMGetDepthStencilState(&depth, &ref);
      if (depth == passes.last_depth && ref == passes.last_ref) return false; // Then it was no for the one before
      passes.last_depth = depth;
      passes.last_ref = ref;
      if (!depth) return false;
      D3D11_DEPTH_STENCIL_DESC desc;
      depth->GetDesc(&desc);
      const UINT bits = desc.StencilWriteMask & UINT(value >> 8);
      if (!desc.StencilEnable || bits == 0) return false;
      for (const D3D11_DEPTH_STENCILOP_DESC& face : { desc.FrontFace, desc.BackFace })
         for (const D3D11_STENCIL_OP op : { face.StencilFailOp, face.StencilDepthFailOp, face.StencilPassOp })
         {
            if (op == D3D11_STENCIL_OP_KEEP) continue;
            if (op != D3D11_STENCIL_OP_REPLACE && op != D3D11_STENCIL_OP_ZERO) return true;
            if ((((op == D3D11_STENCIL_OP_REPLACE ? ref : 0) ^ UINT(value)) & bits) == 0) return true;
         }
      return false;
   }

   // At the start of every draw of the game with a pixel shader. True if it has to be left out: nothing reads what it makes.
   //  - Shadow mask and lighting of the water, if nothing was drawn with its stencil value. The two copies before them stay: the game makes them before it draws the water, and that reads them.
   //  - Mips 4 and 5 of the reflections with DXR: "Luma_BR_SSR" then reads up to level 2.75.
   //  - The half-size depth for the game's own tracing of the reflections, if DXR replaces that.
   // "dxr_valid": the reflections of DXR are used by the merge pass. "dxr_replaces": they will also replace the trace pass of this frame
   inline bool SkipDeadPass(ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state, uint32_t shader_hash, bool dxr_valid, bool dxr_replaces)
   {
      constexpr uint32_t scene_copy_hash = 0x987DC89C, depth_copy_hash = 0x5897B918, lighting_hash = 0x130D9397, composite_hash = 0x72486A64, composite_sbg_hash = 0x5548DA00;
      using Water = DeadPasses::Water;
      DeadPasses& passes = state.dead_passes;
      if (shader_hash == lighting_hash)
      {
         passes.frame++;
         passes.mips_skipped = passes.depth_skipped = false;
         passes.checked_readers.clear();
         passes.check_readers = passes.depth && !passes.depth_has_readers && (passes.trace_frames < 16 || passes.frame % 32 == 0);
      }

      if (shader_hash == composite_hash || shader_hash == composite_sbg_hash) // The scene is complete
      {
         passes.watch_tags = std::exchange(passes.water_lit, false);
         passes.tagged = !passes.watch_tags;
         passes.last_depth = nullptr;
      }
      else if (passes.watch_tags && !passes.tagged && shader_hash != water_light_hash) passes.tagged = MayWriteStencil(context, passes, passes.water_ref);

      // Any other draw in between, water or not, ends the sequence
      const Water water = std::exchange(passes.water, Water::None);
      if (shader_hash == sss_v_hash) passes.water = Water::Skin;
      else if (water == Water::Skin && shader_hash == scene_copy_hash) passes.water = Water::SceneCopy;
      else if (water == Water::SceneCopy && shader_hash == depth_copy_hash) passes.water = Water::DepthCopy;
      else if (water == Water::DepthCopy && shader_hash == Shadows::mask_hash && passes.water_ref > 0 && !passes.tagged)
      {
         passes.water = Water::MaskSkipped;
         water_passes_skipped++;
         return true;
      }
      else if (shader_hash == water_light_hash)
      {
         const int ref = GetTestedStencil(context);
         const bool same = ref > 0 && ref == std::exchange(passes.water_ref, ref);
         passes.water_lit = ref > 0;
         if (water == Water::MaskSkipped && same)
         {
            water_passes_skipped++;
            return true;
         }
      }

      if (shader_hash == rlr_trace_hash)
      {
         com_ptr<ID3D11ShaderResourceView> depth;
         com_ptr<ID3D11Resource> resource;
         context->PSGetShaderResources(0, 1, &depth);
         if (depth) depth->GetResource(&resource);
         if (resource != passes.depth)
         {
            passes.depth = resource;
            passes.trace_frames = 0;
         }
         if (passes.trace_frame != passes.frame) passes.trace_frames++;
         passes.trace_frame = passes.frame;
         return false;
      }
      if (shader_hash == rlr_mip_hash && dxr_valid)
      {
         com_ptr<ID3D11RenderTargetView> target;
         context->OMGetRenderTargets(1, &target, nullptr);
         D3D11_RENDER_TARGET_VIEW_DESC desc = {};
         if (target) target->GetDesc(&desc);
         if (desc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || desc.Texture2D.MipSlice < 4 || !FindPixelShader(device_data, CompileTimeStringHash("BR SSR Merge"))) return false;
         passes.mips_skipped = true;
         ssr_mips_skipped++;
         return true;
      }
      if (shader_hash == depth_copy_hash && dxr_replaces && !passes.depth_has_readers && passes.trace_frames >= 16 && passes.trace_frame + 1 == passes.frame)
      {
         com_ptr<ID3D11RenderTargetView> target;
         com_ptr<ID3D11Resource> resource;
         context->OMGetRenderTargets(1, &target, nullptr);
         if (target) target->GetResource(&resource);
         if (!resource || resource != passes.depth) return false;
         D3D11_RENDER_TARGET_VIEW_DESC desc = {};
         target->GetDesc(&desc);
         if (desc.Format != DXGI_FORMAT_R32_FLOAT) return false;
         passes.depth_skipped = true;
         ssr_depth_skipped++;
         return true;
      }
      // Whether anything else reads that depth
      if (passes.check_readers && passes.checked_readers.insert(shader_hash).second)
      {
         uint32_t slots = 0;
         {
            const std::shared_lock lock(Shadows::texture_slots_mutex);
            if (const auto it = Shadows::texture_slots.find(shader_hash); it != Shadows::texture_slots.end()) slots = it->second;
         }
         if (slots == 0) return false;
         com_ptr<ID3D11ShaderResourceView> srvs[32];
         context->PSGetShaderResources(0, 32, &srvs[0]);
         for (UINT i = 0; i < 32; i++)
         {
            if ((slots >> i & 1) == 0 || !srvs[i]) continue;
            com_ptr<ID3D11Resource> resource;
            srvs[i]->GetResource(&resource);
            if (resource != passes.depth) continue;
            passes.depth_has_readers = true;
            reshade::log::message(reshade::log::level::info, std::format("Blue Reflection: the depth for the reflections is kept, shader 0x{:08X} reads it too", shader_hash).c_str());
            break;
         }
      }
      return false;
   }

   struct Scope
   {
      Scope(ID3D11Device* device, ID3D11DeviceContext* new_context, const DeviceData& device_data, DeviceState& state, uint32_t shader_hash, float jitter_x = 0.f, float jitter_y = 0.f, bool dxr_refl_active = false, uint32_t vs_hash = 0u)
      {
         if (vs_hash == swater_vs_hash || vs_hash == river_gb_vs_hash || vs_hash == river_fwd_vs_hash)
         {
            if (PatchWaterScrollCB(device, new_context, state, vs_hash, original_vs_cb0))
            {
               context = new_context;
               bound_vs_cb0 = true;
            }
         }

         if (shader_hash == mrlr_merge_hash && state.dead_passes.mips_skipped) dxr_refl_active = true; // Also if DXR failed in between: mips 4 and 5 are those of an earlier frame
         if (shader_hash == rlr_trace_hash && state.dead_passes.depth_skipped)
         {
            // DXR was going to replace this pass, and then couldn't, like in the first frame of a map: no reflections instead of ones with an old depth. That's also what DXR clears its own to
            context = new_context;
            clear_target = true;
         }
         uint32_t name_hash = 0;
         std::atomic<uint32_t>* counter = nullptr;
         bool needs_jitter = false;
         const bool want_refl_merge = upgrade_reflections || dxr_refl_active;
         if (smooth_skin_sss && shader_hash == sss_h_hash) { name_hash = CompileTimeStringHash("BR Skin SSS H"); counter = &sss_draws; }
         else if (smooth_skin_sss && shader_hash == sss_v_hash) { name_hash = CompileTimeStringHash("BR Skin SSS V"); counter = &sss_draws; }
         else if (upgrade_reflections && shader_hash == rlr_trace_hash) { name_hash = CompileTimeStringHash("BR SSR Trace"); counter = &ssr_draws; needs_jitter = true; }
         else if (want_refl_merge && shader_hash == rlr_mip_hash) { name_hash = CompileTimeStringHash("BR SSR Mip"); counter = &ssr_draws; }
         else if (want_refl_merge && shader_hash == mrlr_merge_hash) { name_hash = CompileTimeStringHash("BR SSR Merge"); counter = &ssr_draws; needs_jitter = true; }
         else if (upgrade_water && shader_hash == water_gb_hash) { name_hash = CompileTimeStringHash("BR Water GBuffer"); counter = &water_draws; }
         else if (upgrade_water && shader_hash == water_light_hash) { name_hash = CompileTimeStringHash("BR Water Lighting"); counter = &water_draws; needs_jitter = true; }
         else
         {
            if (shader_hash == 0xF6737EB5u) water_fwd_river_draws++;
            else if (shader_hash == 0x4781C4DEu) water_swater_draws++;
            else if (shader_hash == 0x59E80DF0u || shader_hash == 0x05B10522u || shader_hash == 0x24D53BABu ||
                     shader_hash == 0x469E85D4u || shader_hash == 0xAC0D3CA9u || shader_hash == 0x642E921Au) water_cwater_draws++;
            return;
         }

         const com_ptr<ID3D11PixelShader> ps = FindPixelShader(device_data, name_hash);
         if (!ps) return;
         if (needs_jitter && !state.ssr_cb)
         {
            const CD3D11_BUFFER_DESC desc(16, D3D11_BIND_CONSTANT_BUFFER);
            if (FAILED(device->CreateBuffer(&desc, nullptr, &state.ssr_cb)) || !state.ssr_cb) return;
         }
         context = new_context;
         context->PSGetShader(&original_ps, nullptr, nullptr);
         context->PSSetShader(ps.get(), nullptr, 0);
         swapped_ps = true;
         if (needs_jitter)
         {
            const float dxr_flag = dxr_refl_active ? 1.f : 0.f;
            const float hdr_refl_ceil = (cb_luma_global_settings.DisplayMode == DisplayModeType::HDR && cb_luma_global_settings.GameSettings.HDRHighlights > 0.f) ? 3.5f : 0.35f;
            if (state.last_jitter[0] != jitter_x || state.last_jitter[1] != jitter_y || state.last_jitter[2] != dxr_flag || state.last_jitter[3] != hdr_refl_ceil)
            {
               const float data[4] = { jitter_x, jitter_y, dxr_flag, hdr_refl_ceil };
               context->UpdateSubresource(state.ssr_cb.get(), 0, nullptr, data, 0, 0);
               state.last_jitter[0] = jitter_x;
               state.last_jitter[1] = jitter_y;
               state.last_jitter[2] = dxr_flag;
               state.last_jitter[3] = hdr_refl_ceil;
            }
            context->PSGetConstantBuffers(1, 1, &original_cb1);
            ID3D11Buffer* cb = state.ssr_cb.get();
            context->PSSetConstantBuffers(1, 1, &cb);
            bound_cb1 = true;
         }
         (*counter)++;
      }
      ~Scope()
      {
         if (!context) return;
         if (swapped_ps)
            context->PSSetShader(original_ps.get(), nullptr, 0);
         if (clear_target)
         {
            com_ptr<ID3D11RenderTargetView> target;
            context->OMGetRenderTargets(1, &target, nullptr);
            const float nothing[4] = {};
            if (target) context->ClearRenderTargetView(target.get(), nothing);
         }
         if (bound_cb1)
         {
            ID3D11Buffer* cb = original_cb1.get();
            context->PSSetConstantBuffers(1, 1, &cb);
         }
         if (bound_vs_cb0)
         {
            ID3D11Buffer* cb = original_vs_cb0.get();
            context->VSSetConstantBuffers(0, 1, &cb);
         }
      }
      Scope(const Scope&) = delete;

      ID3D11DeviceContext* context = nullptr;
      com_ptr<ID3D11PixelShader> original_ps;
      com_ptr<ID3D11Buffer> original_cb1;
      com_ptr<ID3D11Buffer> original_vs_cb0;
      bool swapped_ps = false;
      bool bound_cb1 = false;
      bool clear_target = false;
      bool bound_vs_cb0 = false;
   };
}
