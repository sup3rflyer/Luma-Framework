#pragma once

#include <atomic>
#include <cfloat>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "character_shading.h"
#include "ramp_shader_slots.h"
#include "render_scale.h"

// Selective 16x Anisotropic Filtering + Full Mipmap (MaxLOD = FLT_MAX) material sampler upgrade.
// Fixes:
//  - Grass & terrain GBuffer shaders that bind samplers with MaxLOD = 0 / MIN_MAG_LINEAR_MIP_POINT (severe shimmering at distance).
//  - All 4+/5-MRT GBuffer material draws (except water GBuffer 0x48DAFA39 which uses custom mip-bias normal scrolling).
//  - Forward 3D material draws (hair, decals, forward stage _cll shaders, and outline 0xEDA3AD64 s0).
// Safety guardrails:
//  - Never runs after post_composite_drawn (no UI/HUD).
//  - Never upgrades Comparison filters, Point filters, BORDER+BORDER shadow/projection samplers, deferred/post/LPV/sky/water/ramp passes,
//    s2 on 0xEDA3AD64 (1D outline palette), sRamp slots on forward character shaders, or MaxLOD <= 0 outside GBuffer/grass/terrain draws.
// With "OnDraw" in place, the samplers stay bound from one such draw to the next one, and the game's come back before anything else is drawn.
namespace SamplerUpgrades
{
   constexpr UINT max_material_slots = 7; // s0..s6
   // Instead of FLT_MAX: no texture has that many mips, and the runtime returns the same object for the same description. Like this no sampler of the game can be one of ours,
   // so whatever is ours in a slot was bound here
   constexpr float upgraded_max_lod = 1000.5f;

   inline bool enabled = true;
   inline std::atomic<uint32_t> upgraded_binds = 0;
   inline std::atomic<uint32_t> upgraded_draws = 0;
   inline std::atomic<uint32_t> kept_draws = 0; // Of these, the ones that needed no change of the samplers

   struct CachedSampler
   {
      com_ptr<ID3D11SamplerState> original; // Keeps key pointer alive against address reuse
      com_ptr<ID3D11SamplerState> upgraded; // Null if sampler is not eligible for upgrade
      bool zero_max_lod = false;            // Only safe to apply on grass/terrain/GBuffer material draws
      bool is_mip_point = false;            // Original filter was MIN_MAG_LINEAR_MIP_POINT (0x14)
   };

   // What the draws have in common that decides which samplers are upgraded
   struct Rules
   {
      UINT slot_count = 0;                      // 0: none
      UINT skip_ramp_slot = max_material_slots;
      bool is_gbuffer = false;
      bool known_forward = false;
      bool operator==(const Rules&) const = default;
   };

   // Samplers that stay bound between draws. Used by the thread that records to "context". The cache keeps all samplers here alive
   struct Batch
   {
      std::atomic<ID3D11DeviceContext*> context = nullptr;
      ID3D11SamplerState* ours[max_material_slots] = {};      // Null where the slot was left alone
      ID3D11SamplerState* originals[max_material_slots] = {}; // Where "ours" is set

      // The last lookup
      Rules rules;
      ID3D11SamplerState* inputs[max_material_slots] = {};
      ID3D11SamplerState* outputs[max_material_slots] = {};
      UINT changed = 0;
   };

   // Belongs to the device, see "GameDeviceData"
   struct DeviceState
   {
      std::mutex mutex;
      std::unordered_map<ID3D11SamplerState*, CachedSampler> cache;
      Batch batches[4]; // One for each context that is being recorded
   };

   // Grass & terrain GBuffer shaders known to have broken MaxLOD = 0 / MIN_MAG_LINEAR_MIP_POINT
   constexpr bool IsGrassOrTerrainGBuffer(uint32_t ps_hash)
   {
      switch (ps_hash)
      {
      case 0xD3890EDCu: // objectgrasspbs_gb ps#1
      case 0x6FC591D5u: // terrain/grass GBuffer
      case 0xC2BA3D86u: // terrain/grass GBuffer
      case 0x909CB5F0u: // terrain/grass GBuffer
      case 0xFEFDCE56u: // objectgrasspbs_ngb ps#2
      case 0xCB624E34u: // objectgrasspbs_ngb ps#3
      case 0x36751D24u: // objectgrasspbs_ngb ps#4
      case 0x0D5309BAu: // objectgrasspbs_ngb ps#5
      case 0xB31E0B04u: // objectgrasspbs_ngb ps#6
      case 0xAA1EDF01u: // objectgrasspbs_ngb ps#7
         return true;
      default:
         return false;
      }
   }

   // Fast-path exclusion of deferred lighting, shadows, LPV, SSS, SSR, water, sky, clouds, and post-FX
   constexpr bool IsExcluded(uint32_t ps_hash)
   {
      switch (ps_hash)
      {
      case 0x00000000u: // Null PS (depth-only shadow casters)
      case 0x48DAFA39u: // objectriver_gb (water GBuffer: custom mip-bias normal scrolling)
      // Deferred lighting & character ramp passes
      case 0x130D9397u: // ds-cll
      case 0x9270319Cu: // ds-cllrr (water lighting)
      case 0x6BBA544Au: // dschara-cll (cloth deferred lighting + ramp)
      case 0x7F0FD154u: // dscharas4-cll (skin deferred lighting + ramp)
      case 0x2E6CAA73u: // WID (shadow mask + LPV)
      // HBAO
      case 0x4E06C8C4u:
      case 0xDEA3D80Au:
      case 0x0BB63901u:
      case 0x974E156Du:
      // Skin SSS, SSR, Height Fog
      case 0x3C27882Eu:
      case 0xF8E03A4Bu:
      case 0x30BF4818u:
      case 0x82B7A1AAu:
      case 0x04C34C60u:
      case 0x69027F0Du:
      case 0xE9F72F1Du:
      case 0xC8FEE748u:
      case 0xF6D20502u:
      case 0xFCBACB51u:
      // Clouds & Sky
      case 0x25A4CF48u:
      case 0x27591952u:
      case 0xD4AFD438u:
      case 0x58AD52F1u:
      case 0x46784DDAu:
      case 0x499C859Bu:
      case 0x01FECC2Bu:
      case 0xB7D66D24u:
      case 0x503BB23Eu: // sky stars
      // Forward water
      case 0xF6737EB5u: // objectriver
      case 0x4781C4DEu: // swater
      case 0x59E80DF0u: // cwater
      case 0x05B10522u:
      case 0x24D53BABu:
      case 0x469E85D4u: // cwater2
      case 0xAC0D3CA9u:
      case 0x642E921Au:
      // LPV injection & voxelization
      case 0x50D59F30u:
      case 0xFB41563Au:
      case 0x306948FFu:
      case 0x624E0556u:
      // Shadow & RSM casters
      case 0xB025DB86u:
      case 0xE808D806u:
      case 0xC5461D91u:
      case 0xFB3FCAACu:
      case 0x4EDC2D42u:
      case 0x9B5499B7u:
      case 0xC8442FE5u:
      case 0x65A3AEB9u:
      case 0x5F053A5Eu:
      case 0xE6091799u:
      case 0x897364B3u:
      // Post-processing, DoF, Bloom, Star, Light Shafts, Copies
      case 0x72486A64u:
      case 0xBB055A34u:
      case 0x987DC89Cu:
      case 0x5548DA00u:
      case 0xE4FBA656u:
      case 0x87D8D283u:
      case 0x7894FC68u:
      case 0xA13896DCu:
      case 0xC67CFC05u:
      case 0x3E7C3954u:
      case 0x170B9B40u:
      case 0xA1F79753u:
      case 0xF5B64247u:
      case 0x7734201Cu:
      case 0xBDA46764u:
      case 0x241BA203u:
      case 0xF34F7DCCu:
      case 0xACB3BE64u:
      case 0xF44AE41Bu:
      case 0x3CC880F7u:
      case 0x14C5B4F2u:
      case 0xA8705B8Eu:
      case 0x67096FD1u:
      case 0x99FAAAE2u:
      case 0x732D11CDu:
      case 0xCC650FC9u:
      case 0xCE62097Eu:
      case 0xC968565Cu:
      case 0x4CE2701Cu:
      case 0xE3D0994Bu:
      case 0xFAA4ADF8u:
      case 0x0CBFFC15u:
      case 0x4E37B98Cu:
         return true;
      default:
         return false;
      }
   }

   // Known forward 3D material shaders (eligible for both trilinear 0x15 and mip-point 0x14 with MaxLOD > 0)
   constexpr bool IsKnownForwardMaterial(uint32_t ps_hash)
   {
      if (CharacterShading::IsHair(ps_hash) || ps_hash == CharacterShading::outline_hash) return true;
      switch (ps_hash)
      {
      // Decals
      case 0xD49E3099u: // pbdecal_cdl ps#1
      case 0x2F60EAB2u: // pbdecal_cdl ps#2
      case 0xDEE999B5u: // pbge_decal ps#1
      // Forward grass
      case 0x94BCC18Du: // objectgrass
      case 0x14E59995u: // objectgrasspbs
      case 0x53B5FD65u: // objectgrasspbs_n
      case 0x45DB0C1Au:
      case 0xAA9DC51Cu:
      case 0x75624D9Eu:
      case 0x1323A053u:
      case 0xB4D9C7B8u:
      // Character eyes
      case 0x73967EC7u: // eyet_cll ps#6
      case 0xAE448470u: // eyet_cll ps#7
      // Forward stage _cll shaders
      case 0xECDF6D70u: // pbb_cll
      case 0x4325B955u:
      case 0xB796D725u: // pbb-n_cll
      case 0x1F82F820u:
      case 0x33E583DBu: // pbb-nt0_cll
      case 0xAD021CCEu:
      case 0x5C75206Eu: // pbb-nt0t1tgtn_cll
      case 0xA1664DA1u:
      case 0x5A907D19u: // pbb-nt0tgtn_cll
      case 0x458883D4u:
      case 0xD6A36BE5u: // pbb-em_cll
      case 0xA1E52083u:
      case 0xC6709B98u: // pbb-emn_cll
      case 0xD2575166u:
      case 0x05451FD8u: // pbb-emnt0te_cll
      case 0xD49763BAu:
      case 0xB815E31Au: // pbb-emnt0tetgtn_cll
      case 0x56D3404Bu:
         return true;
      default:
         return false;
      }
   }

   // Lookup or lazily create the 16x AF + MaxLOD=FLT_MAX counterpart for a sampler state (caller holds state.mutex)
   inline const CachedSampler& GetOrCreateLocked(ID3D11Device* device, DeviceState& state, ID3D11SamplerState* orig)
   {
      auto [it, inserted] = state.cache.try_emplace(orig);
      if (inserted)
      {
         CachedSampler& entry = it->second;
         entry.original = orig;
         D3D11_SAMPLER_DESC desc = {};
         orig->GetDesc(&desc);

         const bool is_comparison = (desc.Filter >= D3D11_FILTER_COMPARISON_MIN_MAG_MIP_POINT);
         const bool is_border = (desc.AddressU == D3D11_TEXTURE_ADDRESS_BORDER && desc.AddressV == D3D11_TEXTURE_ADDRESS_BORDER);
         const bool is_trilinear = (desc.Filter == D3D11_FILTER_MIN_MAG_MIP_LINEAR);
         const bool is_mip_point = (desc.Filter == D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT);
         const bool is_aniso = (desc.Filter == D3D11_FILTER_ANISOTROPIC);
         const bool zero_max_lod = (desc.MaxLOD <= 0.f);
         // A smaller scene would use smaller mips, but Super Resolution makes the detail of the full size out of it
         const float mip_bias = RenderScale::IsActive() && RenderScale::output_width != 0 ? std::log2(float(RenderScale::render_width) / float(RenderScale::output_width)) : 0.f;
         const bool already_maxed = is_aniso && desc.MaxAnisotropy >= 16 && desc.MaxLOD >= 1000.f && (mip_bias == 0.f || desc.MipLODBias != 0.f); // Also what is ours

         if (!is_comparison && !is_border && !already_maxed && (is_trilinear || is_mip_point || is_aniso))
         {
            entry.zero_max_lod = zero_max_lod;
            entry.is_mip_point = is_mip_point;
            D3D11_SAMPLER_DESC upgraded_desc = desc;
            upgraded_desc.Filter = D3D11_FILTER_ANISOTROPIC;
            upgraded_desc.MaxAnisotropy = 16;
            upgraded_desc.MaxLOD = upgraded_max_lod;
            upgraded_desc.MipLODBias += mip_bias;
            device->CreateSamplerState(&upgraded_desc, &entry.upgraded);
         }
      }
      return it->second;
   }

   // Before the draw with this shader. The targets decide too: most of what isn't excluded by its shader is no material
   inline Rules GetRules(ID3D11DeviceContext* context, uint32_t ps_hash, bool post_composite_drawn)
   {
      Rules rules;
      if (!enabled || post_composite_drawn || IsExcluded(ps_hash)) return rules;

      rules.is_gbuffer = IsGrassOrTerrainGBuffer(ps_hash);
      if (!rules.is_gbuffer)
      {
         com_array<ID3D11RenderTargetView, 4> rtvs;
         com_ptr<ID3D11DepthStencilView> dsv;
         context->OMGetRenderTargets(4, &rtvs[0], &dsv);
         rules.is_gbuffer = rtvs[3] != nullptr;
         // Forward 3D material draws always bind a single scene RT + depth buffer
         if (!rules.is_gbuffer && (!rtvs[0] || rtvs[1] || !dsv)) return rules;
      }

      // Forward character _cll shaders may bind sRamp on s6 — never touch it
      if (!rules.is_gbuffer)
      {
         rules.known_forward = IsKnownForwardMaterial(ps_hash);
         const auto ramp_it = ramp_shader_slots.find(ps_hash);
         if (ramp_it != ramp_shader_slots.end())
         {
            rules.known_forward = true;
            if (ramp_it->second < max_material_slots) rules.skip_ramp_slot = ramp_it->second;
         }
         if (!rules.known_forward) return rules; // Never upgrade unvetted single-target draws
      }

      // Outline 0xEDA3AD64: ONLY inspect s0 (sStage0 alpha texture) — NEVER touch s2 (sOutlineColor 1D palette lookup)
      rules.slot_count = ps_hash == CharacterShading::outline_hash ? 1u : max_material_slots;
      return rules;
   }

   // Which samplers to draw with, for those of the game. Returns how many are upgraded
   inline UINT Upgrade(ID3D11Device* device, DeviceState& state, const Rules& rules, ID3D11SamplerState* const (&inputs)[max_material_slots], ID3D11SamplerState* (&outputs)[max_material_slots])
   {
      UINT changed = 0;
      const std::lock_guard lock(state.mutex);
      for (UINT i = 0; i < max_material_slots; i++)
      {
         outputs[i] = inputs[i];
         if (!inputs[i] || i >= rules.slot_count || i == rules.skip_ramp_slot) continue;

         const CachedSampler& entry = GetOrCreateLocked(device, state, inputs[i]);
         if (!entry.upgraded) continue;

         // Never upgrade MaxLOD == 0 samplers outside GBuffer/grass/terrain material draws
         if (entry.zero_max_lod && !rules.is_gbuffer) continue;

         // Only upgrade MIN_MAG_LINEAR_MIP_POINT (0x14) on grass/terrain/GBuffer or known forward 3D materials
         if (entry.is_mip_point && !rules.is_gbuffer && !rules.known_forward) continue;

         outputs[i] = entry.upgraded.get();
         changed++;
      }
      return changed;
   }

   inline Batch* FindBatch(ID3D11DeviceContext* context, DeviceState& state)
   {
      for (Batch& batch : state.batches)
         if (batch.context.load(std::memory_order_acquire) == context) return &batch;
      return nullptr;
   }

   // Puts the game's samplers back where ours are still bound. It might have changed them already, or the context was reset
   inline void EndBatch(ID3D11DeviceContext* context, DeviceState& state)
   {
      Batch* const batch = FindBatch(context, state);
      if (!batch) return;
      com_array<ID3D11SamplerState, max_material_slots> bound;
      context->PSGetSamplers(0, max_material_slots, &bound[0]);
      ID3D11SamplerState* restore[max_material_slots];
      bool found = false;
      for (UINT i = 0; i < max_material_slots; i++)
      {
         const bool is_ours = batch->ours[i] && bound[i].get() == batch->ours[i];
         restore[i] = is_ours ? batch->originals[i] : bound[i].get();
         found |= is_ours;
         batch->ours[i] = batch->originals[i] = nullptr;
      }
      if (found) context->PSSetSamplers(0, max_material_slots, restore);
      batch->context.store(nullptr, std::memory_order_release);
   }

   // At the start of "OnDrawOrDispatch", for all draws and dispatches. Before anything else, so that the passes of ours find the samplers of the game.
   // "can_upgrade" is false if this draw isn't going to reach "Scope"
   inline void OnDraw(ID3D11DeviceContext* context, DeviceState& state, uint32_t ps_hash, bool can_upgrade, bool post_composite_drawn)
   {
      if (!can_upgrade || !enabled || post_composite_drawn || IsExcluded(ps_hash)) EndBatch(context, state);
   }

   // Upgrades eligible material samplers (s0..s6) for 3D world/character draws.
   // Restores the originals on exit, or with "keep_bound" leaves that to the next "OnDraw", "Scope" or "EndBatch"
   struct Scope
   {
      Scope(ID3D11Device* device, ID3D11DeviceContext* new_context, DeviceState& new_state, uint32_t ps_hash, bool post_composite_drawn = false, bool keep_bound = false)
      {
         const Rules rules = GetRules(new_context, ps_hash, post_composite_drawn);
         if (rules.slot_count == 0)
         {
            if (keep_bound) EndBatch(new_context, new_state);
            return;
         }

         Batch* batch = FindBatch(new_context, new_state);
         if (!batch)
         {
            for (Batch& candidate : new_state.batches)
            {
               ID3D11DeviceContext* expected = nullptr;
               if (!candidate.context.compare_exchange_strong(expected, new_context, std::memory_order_acq_rel)) continue;
               batch = &candidate;
               break;
            }
            if (!batch) return; // More contexts at once than the game has threads
         }

         com_array<ID3D11SamplerState, max_material_slots> bound;
         new_context->PSGetSamplers(0, max_material_slots, &bound[0]);
         ID3D11SamplerState* inputs[max_material_slots]; // Those of the game
         for (UINT i = 0; i < max_material_slots; i++)
            inputs[i] = batch->ours[i] && bound[i].get() == batch->ours[i] ? batch->originals[i] : bound[i].get();

         if (!(rules == batch->rules) || std::memcmp(inputs, batch->inputs, sizeof(inputs)) != 0)
         {
            batch->changed = Upgrade(device, new_state, rules, inputs, batch->outputs);
            batch->rules = rules;
            std::memcpy(batch->inputs, inputs, sizeof(inputs));
         }

         bool differs = false;
         for (UINT i = 0; i < max_material_slots; i++)
         {
            differs |= batch->outputs[i] != bound[i].get();
            const bool is_ours = batch->outputs[i] != inputs[i];
            batch->ours[i] = is_ours ? batch->outputs[i] : nullptr;
            batch->originals[i] = is_ours ? inputs[i] : nullptr;
         }
         if (differs) new_context->PSSetSamplers(0, max_material_slots, batch->outputs);
         if (batch->changed == 0)
         {
            batch->context.store(nullptr, std::memory_order_release); // Nothing of ours is bound any more
            return;
         }
         context = new_context;
         if (!keep_bound) state = &new_state;
         upgraded_binds.fetch_add(batch->changed, std::memory_order_relaxed);
         upgraded_draws.fetch_add(1, std::memory_order_relaxed);
         if (!differs) kept_draws.fetch_add(1, std::memory_order_relaxed);
      }

      ~Scope()
      {
         if (state) EndBatch(context, *state);
      }

      Scope(const Scope&) = delete;

      ID3D11DeviceContext* context = nullptr; // Null if no sampler is upgraded
      DeviceState* state = nullptr;           // Only if this has to restore the samplers
   };
}
