#pragma once

#include "character_patches.h"
#include "shadows.h"

// Finishing touches on characters. The drawing stays the artists': each of these only acts where the original breaks at the size of a pixel, or jumps from one color to another.
//  - Soft skin edges: the first steps of the skin's shading ramp jump from grey to red, so every soft shadow edge has a hard line of color in it. The jump is spread out on the skin, see "Luma_BR_CharacterRamp".
//  - Smooth toon edges: the same ramps are averaged over the area of a pixel. Highlights on cloth that are narrower than the turn of the surface within a pixel are widened to it, and dimmer in return, instead of sparkling.
//  - Hair glints: a soft limit for hair that reflects light many times as bright as the hair around it.
//  - Steady outlines: lines thinner than a pixel get as wide as a pixel, and fade by what they gained. So they get lighter with the distance instead of breaking into dashes that crawl.
//    The game draws lines before eyes and hair. A faded line needs what is behind it, so these pixels wait in a picture of their own until the characters are finished ("Luma_BR_OutlineBlend").
// The game's shaders are patched when it creates them ("character_patches.h"), the copies are only used while their switch is on.
namespace CharacterShading
{
   constexpr uint32_t cloth_hash = 0x6BBA544A, skin_hash = 0x7F0FD154, outline_hash = 0xEDA3AD64;
   constexpr uint32_t heightfog_a_hash = 0xF6D20502, heightfog_b_hash = 0xFCBACB51;
   constexpr float outline_fog_blend = 0.50f; // 50% scene height-fog & atmospheric scattering on distant cel outlines
   constexpr uint32_t faded_outline_key = 0x00000001; // The second version of "outline_hash"
   constexpr uint32_t cloth_rim_key = 0x00000002, skin_rim_key = 0x00000003; // RampByPixel + TameBacklitRim variants of cloth_hash / skin_hash
   constexpr uint32_t cloth_ramp_slot = 0, skin_ramp_slot = 4;
   constexpr UINT cloth_normal_slot = 4; // And gloss. Skin has none
   constexpr UINT coordinate_slot = 22, ramp_settings_slot = 2, outline_settings_slot = 11; // Free in the game's shaders
   constexpr uint32_t outline_vertex_hashes[] = { 0x0C042DC4, 0xE5A8EABF, 0x6D2B2625, 0xFA36D602, 0x056C45BE, 0xDF3EE1A9, 0x7BAE4B77, 0x8627491C, 0x7D405DA8, 0xA7028042, 0xAE89D774, 0xA12CC8E6 };
   // Every pixel shader with "sHairHighlight" (packages "pbs-*hh2*_cll")
   constexpr uint32_t hair_hashes[] = { 0x036CD0FA, 0x133E320E, 0x1811E676, 0x2D749794, 0x3018BE87, 0x494286AB, 0x4DC37802, 0x55DACE86, 0x57516B23, 0x576906D7, 0x5B441BC3, 0x60450132, 0x728B295E, 0x7677A4D3, 0x8441E9F8, 0xA00A6024, 0xA3F838A9, 0xB1E5E157, 0xCDC42972, 0xD536886E, 0xDF284BF8, 0xE4E7FB30, 0xEC6F5752, 0xF0E538B3 };

   inline bool soft_skin_edges = true;
   inline bool smooth_toon_edges = true;
   inline bool limit_hair_glints = true;
   inline bool tame_character_rim = true;
   inline bool continuous_outlines = true;
   inline bool steady_outlines = true;
   inline bool outline_fog_blend_enabled = true;

   constexpr float skin_radius = 0.8f;              // World units, about a centimeter
   constexpr float hair_knee = 1.6f, hair_top = 2.6f; // Scene brightness. The brightest ordinary streaks are around 1.5
   constexpr float hair_alpha_threshold = 0.65f;      // Alpha split cutoff so wispy hair strands don't write depth and punch sharp holes into far DoF
   constexpr float hair_near_alpha_threshold = 0.15f; // Lower cutoff in near-blurred foreground so foreground wispy hair writes depth and blurs cleanly
   constexpr UINT hair_near_cb_slot = 9u;
   constexpr float outline_width = 0.90f;           // Thinnest line in pixels before widening/fading (keeps close/medium >=1 px lines 100% opaque ink)
   constexpr float outline_widening = 5.f;          // Lines thinner than 1/5 of that fade out gently with distance

   inline std::atomic<uint32_t> patched_shaders = 0, failed_shaders = 0;
   inline std::atomic<uint32_t> light_draws = 0, hair_draws = 0, hair_splits = 0, outline_draws = 0, line_blends = 0;
   inline std::atomic<uint32_t> outline_gs_draws = 0; // Always 0: outlines have no geometry shader anymore. Still shown by "main.cpp"

   struct HairSplitCode
   {
      std::vector<uint8_t> opaque, sheer, opaque_shadow, sheer_shadow;
      std::vector<uint8_t> raw_opaque, raw_sheer, raw_opaque_shadow, raw_sheer_shadow; // Without HairLimit (when limit_hair_glints is OFF)
   };
   // By variant: the sum of these
   constexpr uint32_t split_sheer = 1, split_shadow = 2, split_raw = 4;
   constexpr std::vector<uint8_t> HairSplitCode::* hair_split_variants[] = {
      &HairSplitCode::opaque, &HairSplitCode::sheer, &HairSplitCode::opaque_shadow, &HairSplitCode::sheer_shadow,
      &HairSplitCode::raw_opaque, &HairSplitCode::raw_sheer, &HairSplitCode::raw_opaque_shadow, &HairSplitCode::raw_sheer_shadow
   };

   // Entries of these are never changed or removed
   inline std::shared_mutex code_mutex;
   inline std::unordered_map<uint32_t, std::vector<uint8_t>> patched_code;
   inline std::unordered_map<uint32_t, std::vector<uint8_t>> rim_tamed_code;   // Deferred character _dsgb ALR+RampRim & standalone cloth/skin backlit rim
   inline std::unordered_map<uint32_t, std::vector<uint8_t>> hair_shadow_code; // Hair shaders with BOTH HairLimit AND 4K ForwardShadow redirect + CharaGI + BacklitRim
   inline std::unordered_map<uint32_t, HairSplitCode> hair_split_code;          // Hair shaders split into opaque (depth-write) & sheer (read-only depth) for DoF

   // Patched, but not created on the device yet, see "WarmupPendingShaders()". The lowest key goes first: those that the current settings need, then by kind and hash
   enum class PendingKind : uint32_t { Pixel, Vertex, HairShadow, RimTamed, HairSplit /* + variant */ };
   inline std::mutex pending_mutex;
   inline std::set<uint64_t> pending_shaders;
   inline std::atomic<uint32_t> frame_shaders_created = 0;

   constexpr uint64_t PendingKey(PendingKind kind, uint32_t shader_hash, bool needed, uint32_t variant = 0)
   {
      return (uint64_t(needed ? 0 : 1) << 40) | (uint64_t(uint32_t(kind) + variant) << 32) | shader_hash;
   }

   // Shaders created on the device since the last call, by draws and by the warmup
   inline uint32_t TakeFrameShadersCreated()
   {
      return frame_shaders_created.exchange(0, std::memory_order_relaxed);
   }

   template <size_t N>
   constexpr bool Contains(const uint32_t (&hashes)[N], uint32_t hash)
   {
      for (const uint32_t entry : hashes)
         if (entry == hash) return true;
      return false;
   }

   constexpr bool IsHair(uint32_t hash)
   {
      return Contains(hair_hashes, hash);
   }

   // Character forward passes drawn into state.scene right after EDA3AD64 (eyes, eyelashes, hair, sheer reflector cloth, eye glow).
   // Non-character transparent stage passes (frosted glass 0xB796D725, windows 0x5A907D19/0x5C75206E, water, railings) are NOT in this set,
   // so BlendLines flushes faded outlines BEFORE frosted glass draws — preventing character outlines from bleeding through glass!
   constexpr uint32_t char_post_outline_hashes[] = { outline_hash, 0x73967EC7u, 0x2ABDFFF0u, 0x8706CDC6u, 0xB7F38D03u, 0x06AA313Eu, 0x76FAB128u };

   constexpr bool IsCharacterPostOutline(uint32_t hash)
   {
      return Contains(char_post_outline_hashes, hash) || IsHair(hash);
   }

   // Belongs to the device, see "GameDeviceData"
   struct DeviceState
   {
      // The thread that records the draws and the one that presents both use these. Null if the driver rejected it. Entries are never replaced or removed, so the shaders can be used without the lock
      std::shared_mutex shader_mutex;
      std::unordered_map<uint64_t, com_ptr<ID3D11PixelShader>> pixel_shaders;
      std::unordered_map<uint64_t, com_ptr<ID3D11PixelShader>> rim_tamed_shaders;
      std::unordered_map<uint64_t, com_ptr<ID3D11PixelShader>> hair_shadow_shaders;
      std::unordered_map<uint64_t, com_ptr<ID3D11PixelShader>> hair_split_shaders; // Variant in the upper half of the key
      std::unordered_map<uint64_t, com_ptr<ID3D11VertexShader>> vertex_shaders;
      std::map<ID3D11DepthStencilState*, std::pair<com_ptr<ID3D11DepthStencilState>, com_ptr<ID3D11DepthStencilState>>> read_only_depth_states;
      struct Target
      {
         com_ptr<ID3D11Texture2D> texture;
         com_ptr<ID3D11RenderTargetView> rtv;
         com_ptr<ID3D11ShaderResourceView> srv;
      } coordinates, color, normals, lines;
      com_ptr<ID3D11Buffer> ramp_settings, outline_settings, outline_fog_cb;
      float outline_size[2] = {};
      float outline_cb_cache[8] = {};
      bool outline_cb_valid = false;
      float fog_cb_data[86 * 4] = {};
      float last_fog_w = 0.f, last_fog_h = 0.f, last_fog_jx = 0.f, last_fog_jy = 0.f, last_fog_blend = -1.f;
      bool has_p2w = false, has_fog = false, fog_dirty = false;
      com_ptr<ID3D11Texture2D> line_depth;
      com_ptr<ID3D11DepthStencilView> line_depth_dsv;
      com_ptr<ID3D11ShaderResourceView> line_depth_srv;
      com_ptr<ID3D11ShaderResourceView> line_stencil_srv;
      DXGI_FORMAT line_depth_format = DXGI_FORMAT_UNKNOWN;
      bool line_depth_has_stencil = false;
      com_ptr<ID3D11BlendState> line_blend;
      com_ptr<ID3D11DepthStencilState> line_depth_state;
      com_ptr<ID3D11DepthStencilState> line_near_depth_state;
      com_ptr<ID3D11DepthStencilState> line_write_depth_state;
      com_ptr<ID3D11Buffer> line_blend_cb, hair_near_cb;
      float last_hair_near_z = -1.f;
      // Main scene depth & RT captured at ds-cll (0x130D9397) so DrawHairSplit skips pre-rlr reflection copies
      com_ptr<ID3D11Resource> main_depth_res, main_scene_res;
      // Where the waiting lines belong. Null: there are none
      com_ptr<ID3D11RenderTargetView> scene;
      com_ptr<ID3D11DepthStencilView> scene_depth;
      // Per-frame cached native outline shader lookups (cleared in ResetFrameOnRecordThread so live reload works)
      com_ptr<ID3D11PixelShader> cached_fog_opaque, cached_fog_faded;
      bool cached_outline_checked = false, cached_outline_blend_ready = false;
      bool lines_blended_this_frame = false;
   };

   struct BlendedLines
   {
      ID3D11ShaderResourceView* depth = nullptr;
      ID3D11ShaderResourceView* stencil = nullptr;
      ID3D11ShaderResourceView* color = nullptr;
      UINT width = 0;
      UINT height = 0;
      bool has_stencil = false;
   };

   inline BlendedLines GetBlendedLines(const DeviceState& state)
   {
      if (!state.lines_blended_this_frame || !state.line_depth_srv || !state.lines.srv) return {};
      return {
         state.line_depth_srv.get(),
         state.line_depth_has_stencil ? state.line_stencil_srv.get() : nullptr,
         state.lines.srv.get(),
         UINT(state.outline_size[0] + 0.5f),
         UINT(state.outline_size[1] + 0.5f),
         state.line_depth_has_stencil && state.line_stencil_srv != nullptr
      };
   }

   inline void RegisterShaders()
   {
      constexpr auto type = reshade::api::pipeline_subobject_type::pixel_shader;
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Cloth Light Amount"), ShaderDefinition{ "Luma_BR_CharacterRamp", type, nullptr, "main", { { "SKIN", "0" }, { "COORDINATE", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Cloth Light Color"), ShaderDefinition{ "Luma_BR_CharacterRamp", type, nullptr, "main", { { "SKIN", "0" }, { "COORDINATE", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Cloth Gloss"), ShaderDefinition{ "Luma_BR_CharacterRamp", type, nullptr, "main", { { "SKIN", "0" }, { "COORDINATE", "2" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Skin Light Amount"), ShaderDefinition{ "Luma_BR_CharacterRamp", type, nullptr, "main", { { "SKIN", "1" }, { "COORDINATE", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Skin Light Color"), ShaderDefinition{ "Luma_BR_CharacterRamp", type, nullptr, "main", { { "SKIN", "1" }, { "COORDINATE", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Outline Blend"), ShaderDefinition{ "Luma_BR_OutlineBlend", type });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Outline Opaque"), ShaderDefinition{ "Luma_BR_Outline", type, nullptr, "main", { { "OUTLINE_FADED", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Outline Faded"), ShaderDefinition{ "Luma_BR_Outline", type, nullptr, "main", { { "OUTLINE_FADED", "1" } } });
   }

   // Called for every shader that the game creates
   inline void OnShader(uint32_t shader_hash, reshade::api::pipeline_subobject_type type, const std::byte* code, size_t size, const std::byte* shader_object, size_t shader_object_size)
   {
      if (!code || !shader_object || size % sizeof(uint32_t) != 0) return;
      const uint32_t* const tokens = reinterpret_cast<const uint32_t*>(code);
      const size_t count = size / sizeof(uint32_t);
      CharacterPatches::Tokens patched;
      CharacterPatches::RdefInfo rdef;
      const bool has_rdef = (type == reshade::api::pipeline_subobject_type::pixel_shader) && CharacterPatches::ParseRdef(shader_object, shader_object_size, rdef);
      const auto build = [&](const CharacterPatches::Tokens& program) { return program.empty() ? std::vector<uint8_t>() : Patch::BuildPatchedContainer(shader_object, shader_object_size, size_t(code - shader_object), program.data(), program.size() * sizeof(uint32_t)); };
      if (type == reshade::api::pipeline_subobject_type::vertex_shader && Contains(outline_vertex_hashes, shader_hash)) patched = CharacterPatches::OutlineVertex(tokens, count);
      else if (type != reshade::api::pipeline_subobject_type::pixel_shader) return;
      else if (shader_hash == cloth_hash) patched = CharacterPatches::RampByPixel(tokens, count, cloth_ramp_slot);
      else if (shader_hash == skin_hash) patched = CharacterPatches::RampByPixel(tokens, count, skin_ramp_slot);
      else if (shader_hash == outline_hash) patched = CharacterPatches::OutlinePixel(tokens, count, false);
      else if (Contains(hair_hashes, shader_hash))
      {
         patched = CharacterPatches::HairLimit(tokens, count, hair_knee, hair_top);
      }
      else
      {
         // Deferred character _dsgb shaders (ALR + RampRim colored-oil rim taming, toggled via PS swap)
         if (has_rdef && rdef.vsmof_reg < 0 && !Shadows::IsStageGBuffer(shader_hash, shader_object, shader_object_size)
             && (rdef.alr_reg >= 0 || (rdef.ramp_rim_reg >= 0 && rdef.ramp_rim_thres_reg >= 0)))
         {
            const auto rim_tok = CharacterPatches::TameAlrAndRampRim(tokens, count, rdef.alr_reg, rdef.ramp_rim_reg, rdef.ramp_rim_thres_reg, rdef.ramp_rim_thres_comp);
            std::vector<uint8_t> rim_obj = build(rim_tok);
            if (!rim_obj.empty())
            {
               {
                  const std::unique_lock lock(code_mutex);
                  if (rim_tamed_code.emplace(shader_hash, std::move(rim_obj)).second) patched_shaders++;
               }
               const std::lock_guard lock(pending_mutex);
               pending_shaders.insert(PendingKey(PendingKind::RimTamed, shader_hash, tame_character_rim));
            }
         }
         return;
      }
      std::vector<uint8_t> object = build(patched), faded, hair_with_shadows, ramp_with_rim, standalone_rim;
      if ((shader_hash == cloth_hash || shader_hash == skin_hash) && has_rdef && rdef.crim_reg >= 0)
      {
         if (!patched.empty()) ramp_with_rim = build(CharacterPatches::TameBacklitRim(patched.data(), patched.size(), rdef.crim_reg));
         standalone_rim = build(CharacterPatches::TameBacklitRim(tokens, count, rdef.crim_reg));
      }
      HairSplitCode hair_split;
      if (shader_hash == outline_hash) faded = build(CharacterPatches::OutlinePixel(tokens, count, true));
      if (Contains(hair_hashes, shader_hash))
      {
         if (!patched.empty())
         {
            const auto op_tok = CharacterPatches::AlphaSplit(patched.data(), patched.size(), hair_alpha_threshold, true, hair_near_alpha_threshold, hair_near_cb_slot);
            const auto sh_tok = CharacterPatches::AlphaSplit(patched.data(), patched.size(), hair_alpha_threshold, false, hair_near_alpha_threshold, hair_near_cb_slot);
            hair_split.opaque = build(op_tok);
            hair_split.sheer = build(sh_tok);
         }
         hair_split.raw_opaque = build(CharacterPatches::AlphaSplit(tokens, count, hair_alpha_threshold, true, hair_near_alpha_threshold, hair_near_cb_slot));
         hair_split.raw_sheer = build(CharacterPatches::AlphaSplit(tokens, count, hair_alpha_threshold, false, hair_near_alpha_threshold, hair_near_cb_slot));
         uint32_t vsmof = 0, scsmd = 0, scsm2d = 0;
         uint8_t fs = 2, cc = 4;
         if (Shadows::ReflectForwardShadow(shader_object, shader_object_size, vsmof, scsmd, scsm2d, fs, cc))
         {
            auto chain_hair_extras = [&](CharacterPatches::Tokens& prog) {
               if (prog.empty() || !has_rdef) return;
               if (rdef.amb_lit_reg >= 0 && rdef.amb_dif_slot >= 0)
               {
                  auto gi_tok = CharacterPatches::InjectForwardCharaGI(prog.data(), prog.size(), rdef.amb_lit_reg, rdef.amb_dif_slot, Shadows::forward_cb_slot, Shadows::chara_gi_tex_slot, Shadows::chara_dir_tex_slot);
                  if (!gi_tok.empty()) prog = std::move(gi_tok);
               }
               if (rdef.crim_reg >= 0)
               {
                  auto rim_tok = CharacterPatches::TameBacklitRim(prog.data(), prog.size(), rdef.crim_reg, Shadows::forward_cb_slot, 20u, 3u);
                  if (!rim_tok.empty()) prog = std::move(rim_tok);
               }
               if (rdef.vamb_param_reg >= 0 && rdef.vamb_spc_wgt_reg >= 0 && rdef.vamb_spc_scl_reg >= 0)
               {
                  auto hair_tok = CharacterPatches::RefineHairSpecular(prog.data(), prog.size(), rdef.vamb_param_reg, rdef.vamb_spc_wgt_reg, rdef.vamb_spc_scl_reg, Shadows::forward_cb_slot, 20u, 3u);
                  if (!hair_tok.empty()) prog = std::move(hair_tok);
               }
            };
            if (!patched.empty())
            {
               auto combined = CharacterPatches::RedirectForwardShadows(patched.data(), patched.size(), vsmof, scsmd, scsm2d, Shadows::forward_cb_slot);
               chain_hair_extras(combined);
               if (!combined.empty())
               {
                  hair_with_shadows = build(combined);
                  hair_split.opaque_shadow = build(CharacterPatches::AlphaSplit(combined.data(), combined.size(), hair_alpha_threshold, true, hair_near_alpha_threshold, hair_near_cb_slot));
                  hair_split.sheer_shadow = build(CharacterPatches::AlphaSplit(combined.data(), combined.size(), hair_alpha_threshold, false, hair_near_alpha_threshold, hair_near_cb_slot));
               }
            }
            auto raw_combined = CharacterPatches::RedirectForwardShadows(tokens, count, vsmof, scsmd, scsm2d, Shadows::forward_cb_slot);
            chain_hair_extras(raw_combined);
            if (!raw_combined.empty())
            {
               hair_split.raw_opaque_shadow = build(CharacterPatches::AlphaSplit(raw_combined.data(), raw_combined.size(), hair_alpha_threshold, true, hair_near_alpha_threshold, hair_near_cb_slot));
               hair_split.raw_sheer_shadow = build(CharacterPatches::AlphaSplit(raw_combined.data(), raw_combined.size(), hair_alpha_threshold, false, hair_near_alpha_threshold, hair_near_cb_slot));
            }
         }
      }
      if (object.empty() || (shader_hash == outline_hash && faded.empty()))
      {
         failed_shaders++;
         reshade::log::message(reshade::log::level::error, std::format("Blue Reflection: character shader 0x{:08X} could NOT be patched", shader_hash).c_str());
         return;
      }
      const bool is_hair = IsHair(shader_hash), has_split = (!hair_split.opaque.empty() && !hair_split.sheer.empty()) || (!hair_split.raw_opaque.empty() && !hair_split.raw_sheer.empty());
      std::vector<uint64_t> pending;
      if (type == reshade::api::pipeline_subobject_type::vertex_shader) pending.push_back(PendingKey(PendingKind::Vertex, shader_hash, true));
      else if (shader_hash != outline_hash && (!is_hair || limit_hair_glints)) pending.push_back(PendingKey(PendingKind::Pixel, shader_hash, true)); // Fallback outline PS and alternate-setting variants compile on demand
      if (!ramp_with_rim.empty()) pending.push_back(PendingKey(PendingKind::Pixel, shader_hash == skin_hash ? skin_rim_key : cloth_rim_key, tame_character_rim));
      if (!standalone_rim.empty()) pending.push_back(PendingKey(PendingKind::RimTamed, shader_hash, false));
      if (!hair_with_shadows.empty() && limit_hair_glints) pending.push_back(PendingKey(PendingKind::HairShadow, shader_hash, true));
      if (has_split)
         for (uint32_t variant = 0; variant < std::size(hair_split_variants); variant++)
            if (!(hair_split.*hair_split_variants[variant]).empty() && limit_hair_glints == ((variant & split_raw) == 0))
               pending.push_back(PendingKey(PendingKind::HairSplit, shader_hash, true, variant));
      {
         const std::unique_lock lock(code_mutex);
         if (patched_code.emplace(shader_hash, std::move(object)).second) patched_shaders++;
         if (!faded.empty()) patched_code.emplace(faded_outline_key, std::move(faded));
         if (!ramp_with_rim.empty()) patched_code.emplace(shader_hash == skin_hash ? skin_rim_key : cloth_rim_key, std::move(ramp_with_rim));
         if (!standalone_rim.empty()) rim_tamed_code.emplace(shader_hash, std::move(standalone_rim));
         if (!hair_with_shadows.empty()) hair_shadow_code.emplace(shader_hash, std::move(hair_with_shadows));
         if (has_split) hair_split_code.emplace(shader_hash, std::move(hair_split));
      }
      const std::lock_guard lock(pending_mutex); // Also if the code was known already: this can be a new device
      pending_shaders.insert(pending.begin(), pending.end());
   }

   // Called by the thread that records the draws and by the one that presents. No lock of ours is held during a call of D3D11: the other thread could own D3D11's internal lock and wait for ours.
   // If both make the same one, the first stays. "created" is set if this call went to the driver.
   template <typename T, typename Find, typename Create>
   inline T* GetPatched(DeviceState& state, std::unordered_map<uint64_t, com_ptr<T>>& shaders, uint64_t key, const Find& find_code, const Create& create, bool* created)
   {
      {
         const std::shared_lock lock(state.shader_mutex);
         const auto entry = shaders.find(key);
         if (entry != shaders.end()) return entry->second.get();
      }
      const std::vector<uint8_t>* code;
      {
         const std::shared_lock lock(code_mutex);
         code = find_code();
      }
      if (!code || code->empty()) return nullptr; // Not created by the game yet, or there is no such version
      com_ptr<T> shader;
      if (FAILED(create(*code, &shader)))
         reshade::log::message(reshade::log::level::error, std::format("Blue Reflection: the patched copy of character shader 0x{:08X} was rejected", uint32_t(key)).c_str());
      frame_shaders_created.fetch_add(1, std::memory_order_relaxed);
      if (created) *created = true;
      const std::unique_lock lock(state.shader_mutex);
      return shaders.try_emplace(key, std::move(shader)).first->second.get();
   }
   inline const std::vector<uint8_t>* FindCode(const std::unordered_map<uint32_t, std::vector<uint8_t>>& codes, uint32_t shader_hash)
   {
      const auto code = codes.find(shader_hash);
      return code != codes.end() ? &code->second : nullptr;
   }
   inline ID3D11PixelShader* GetPixelShader(ID3D11Device* device, DeviceState& state, uint32_t shader_hash, bool* created = nullptr)
   {
      return GetPatched(state, state.pixel_shaders, shader_hash, [&] { return FindCode(patched_code, shader_hash); },
         [&](const std::vector<uint8_t>& code, ID3D11PixelShader** shader) { return device->CreatePixelShader(code.data(), code.size(), nullptr, shader); }, created);
   }
   inline ID3D11PixelShader* GetRimTamedPixelShader(ID3D11Device* device, DeviceState& state, uint32_t shader_hash, bool* created = nullptr)
   {
      return GetPatched(state, state.rim_tamed_shaders, shader_hash, [&] { return FindCode(rim_tamed_code, shader_hash); },
         [&](const std::vector<uint8_t>& code, ID3D11PixelShader** shader) { return device->CreatePixelShader(code.data(), code.size(), nullptr, shader); }, created);
   }
   inline ID3D11PixelShader* GetHairShadowPixelShader(ID3D11Device* device, DeviceState& state, uint32_t shader_hash, bool* created = nullptr)
   {
      return GetPatched(state, state.hair_shadow_shaders, shader_hash, [&] { return FindCode(hair_shadow_code, shader_hash); },
         [&](const std::vector<uint8_t>& code, ID3D11PixelShader** shader) { return device->CreatePixelShader(code.data(), code.size(), nullptr, shader); }, created);
   }
   inline ID3D11PixelShader* GetHairSplitPixelShader(ID3D11Device* device, DeviceState& state, uint32_t shader_hash, uint32_t variant, bool* created = nullptr)
   {
      const auto find_code = [&]() -> const std::vector<uint8_t>*
      {
         const auto split = hair_split_code.find(shader_hash);
         return split != hair_split_code.end() ? &(split->second.*hair_split_variants[variant]) : nullptr;
      };
      return GetPatched(state, state.hair_split_shaders, (uint64_t(variant) << 32) | shader_hash, find_code,
         [&](const std::vector<uint8_t>& code, ID3D11PixelShader** shader) { return device->CreatePixelShader(code.data(), code.size(), nullptr, shader); }, created);
   }
   inline ID3D11VertexShader* GetVertexShader(ID3D11Device* device, DeviceState& state, uint32_t shader_hash, bool* created = nullptr)
   {
      return GetPatched(state, state.vertex_shaders, shader_hash, [&] { return FindCode(patched_code, shader_hash); },
         [&](const std::vector<uint8_t>& code, ID3D11VertexShader** shader) { return device->CreateVertexShader(code.data(), code.size(), nullptr, shader); }, created);
   }

   // Call once per present. Creates shaders that the game loaded, before their first draw needs them. Those that a draw already created don't count.
   // Returns how many were created. Without this, the functions above create them at the first draw.
   inline uint32_t WarmupPendingShaders(ID3D11Device* device, DeviceState& state, uint32_t max_per_call = 4)
   {
      uint32_t count = 0;
      while (device && count < max_per_call)
      {
         uint64_t key;
         {
            const std::lock_guard lock(pending_mutex);
            if (pending_shaders.empty()) break;
            key = *pending_shaders.begin();
            pending_shaders.erase(pending_shaders.begin());
         }
         const uint32_t shader_hash = uint32_t(key), kind = uint32_t(key >> 32) & 0xFF;
         bool created = false;
         if (kind == uint32_t(PendingKind::Pixel)) GetPixelShader(device, state, shader_hash, &created);
         else if (kind == uint32_t(PendingKind::Vertex)) GetVertexShader(device, state, shader_hash, &created);
         else if (kind == uint32_t(PendingKind::HairShadow)) GetHairShadowPixelShader(device, state, shader_hash, &created);
         else if (kind == uint32_t(PendingKind::RimTamed)) GetRimTamedPixelShader(device, state, shader_hash, &created);
         else GetHairSplitPixelShader(device, state, shader_hash, kind - uint32_t(PendingKind::HairSplit), &created);
         if (created) count++;
      }
      return count;
   }

   inline bool CreateTarget(ID3D11Device* device, DeviceState::Target& target, UINT width, UINT height, DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT)
   {
      D3D11_TEXTURE2D_DESC desc = {};
      if (target.texture) target.texture->GetDesc(&desc);
      if (target.srv && desc.Width == width && desc.Height == height) return true;
      target = {};
      const CD3D11_TEXTURE2D_DESC new_desc(format, width, height, 1, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
      return SUCCEEDED(device->CreateTexture2D(&new_desc, nullptr, &target.texture)) && SUCCEEDED(device->CreateRenderTargetView(target.texture.get(), nullptr, &target.rtv)) && SUCCEEDED(device->CreateShaderResourceView(target.texture.get(), nullptr, &target.srv));
   }

   inline bool CreateBuffer(ID3D11Device* device, com_ptr<ID3D11Buffer>& buffer, UINT bytes = 16)
   {
      const CD3D11_BUFFER_DESC desc(bytes, D3D11_BIND_CONSTANT_BUFFER);
      return buffer || SUCCEEDED(device->CreateBuffer(&desc, nullptr, &buffer));
   }

   inline bool CreateLineTargets(ID3D11Device* device, DeviceState& state, UINT width, UINT height, const D3D11_TEXTURE2D_DESC* scene_depth_desc = nullptr)
   {
      const bool ready = state.lines.srv && state.line_depth_srv && (!state.line_depth_has_stencil || state.line_stencil_srv);
      if (!CreateTarget(device, state.lines, width, height)) return false;
      const bool match_24 = scene_depth_desc && scene_depth_desc->Format == DXGI_FORMAT_R24G8_TYPELESS
         && scene_depth_desc->Width == width && scene_depth_desc->Height == height
         && scene_depth_desc->MipLevels == 1 && scene_depth_desc->ArraySize == 1 && scene_depth_desc->SampleDesc.Count == 1;
      const bool match_32 = scene_depth_desc && scene_depth_desc->Format == DXGI_FORMAT_R32G8X24_TYPELESS
         && scene_depth_desc->Width == width && scene_depth_desc->Height == height
         && scene_depth_desc->MipLevels == 1 && scene_depth_desc->ArraySize == 1 && scene_depth_desc->SampleDesc.Count == 1;
      const DXGI_FORMAT wanted_fmt = match_32 ? DXGI_FORMAT_R32G8X24_TYPELESS
                                   : match_24 ? DXGI_FORMAT_R24G8_TYPELESS
                                              : DXGI_FORMAT_R32_TYPELESS;
      D3D11_TEXTURE2D_DESC desc = {};
      if (state.line_depth) state.line_depth->GetDesc(&desc);
      if (!ready || desc.Width != width || desc.Height != height || state.line_depth_format != wanted_fmt)
      {
         state.line_depth = nullptr;
         state.line_depth_dsv = nullptr;
         state.line_depth_srv = nullptr;
         state.line_stencil_srv = nullptr;
         state.line_depth_format = DXGI_FORMAT_UNKNOWN;
         state.line_depth_has_stencil = false;
         if (match_24 || match_32)
         {
            const CD3D11_TEXTURE2D_DESC depth_desc(wanted_fmt, width, height, 1, 1, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
            const CD3D11_DEPTH_STENCIL_VIEW_DESC dsv_desc(D3D11_DSV_DIMENSION_TEXTURE2D, match_32 ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D24_UNORM_S8_UINT);
            const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, match_32 ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R24_UNORM_X8_TYPELESS, 0, 1);
            const CD3D11_SHADER_RESOURCE_VIEW_DESC stencil_desc(D3D11_SRV_DIMENSION_TEXTURE2D, match_32 ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : DXGI_FORMAT_X24_TYPELESS_G8_UINT, 0, 1);
            if (FAILED(device->CreateTexture2D(&depth_desc, nullptr, &state.line_depth))
                || FAILED(device->CreateDepthStencilView(state.line_depth.get(), &dsv_desc, &state.line_depth_dsv))
                || FAILED(device->CreateShaderResourceView(state.line_depth.get(), &srv_desc, &state.line_depth_srv))
                || FAILED(device->CreateShaderResourceView(state.line_depth.get(), &stencil_desc, &state.line_stencil_srv)))
               return false;
            state.line_depth_has_stencil = true;
         }
         else
         {
            const CD3D11_TEXTURE2D_DESC depth_desc(DXGI_FORMAT_R32_TYPELESS, width, height, 1, 1, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
            const CD3D11_DEPTH_STENCIL_VIEW_DESC dsv_desc(D3D11_DSV_DIMENSION_TEXTURE2D, DXGI_FORMAT_D32_FLOAT);
            const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R32_FLOAT, 0, 1);
            if (FAILED(device->CreateTexture2D(&depth_desc, nullptr, &state.line_depth)) || FAILED(device->CreateDepthStencilView(state.line_depth.get(), &dsv_desc, &state.line_depth_dsv)) || FAILED(device->CreateShaderResourceView(state.line_depth.get(), &srv_desc, &state.line_depth_srv))) return false;
         }
         state.line_depth_format = wanted_fmt;
      }
      if (!state.line_blend)
      {
         CD3D11_BLEND_DESC blend{ CD3D11_DEFAULT() };
         blend.RenderTarget[0] = { TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL };
         if (FAILED(device->CreateBlendState(&blend, &state.line_blend))) return false;
      }
      if (!state.line_depth_state)
      {
         CD3D11_DEPTH_STENCIL_DESC depth{ CD3D11_DEFAULT() };
         depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
         depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO; // Keep occlusion test without letting semi-transparent faded outlines overwrite scene_depth for DLAA/DoF
         if (FAILED(device->CreateDepthStencilState(&depth, &state.line_depth_state))) return false;
      }
      if (!state.line_near_depth_state)
      {
         CD3D11_DEPTH_STENCIL_DESC depth{ CD3D11_DEFAULT() };
         depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
         depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; // Foreground near-blurred faded outlines write depth so DoF blurs them cleanly
         if (FAILED(device->CreateDepthStencilState(&depth, &state.line_near_depth_state))) return false;
      }
      if (!CreateBuffer(device, state.line_blend_cb, 16)) return false;
      if (!state.line_write_depth_state)
      {
         CD3D11_DEPTH_STENCIL_DESC depth{ CD3D11_DEFAULT() };
         depth.DepthEnable = TRUE;
         depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
         depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
         depth.StencilEnable = TRUE;
         depth.StencilReadMask = 0xFF;
         depth.StencilWriteMask = 0xFF;
         depth.FrontFace = { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS };
         depth.BackFace = { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS };
         if (FAILED(device->CreateDepthStencilState(&depth, &state.line_write_depth_state))) return false;
      }
      return true;
   }

   // Splits alpha-blended hair draws that write depth into:
   //   1) Solid hair core (alpha >= 0.65, or alpha >= 0.15 in near-blurred foreground) with normal depth write,
   //   2) Wispy hair tips with read-only LESS depth (Early-Z rejects solid core; prevents in-focus wispy strands from punching sharp holes into far DoF).
   inline bool DrawHairSplit(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state, uint32_t shader_hash, bool use_shadow_hair, std::function<void()>* original_draw, float near_blur_z = 0.f)
   {
      if (!IsHair(shader_hash) || !original_draw) return false;
      // Skip splitting pre-rlr reflection-copy hair draws (they render to a separate reflection RT/depth, not the main DoF scene)
      if (state.main_depth_res || state.main_scene_res)
      {
         com_ptr<ID3D11RenderTargetView> rtv;
         com_ptr<ID3D11DepthStencilView> dsv;
         context->OMGetRenderTargets(1, &rtv, &dsv);
         if (state.main_depth_res)
         {
            com_ptr<ID3D11Resource> depth_res;
            if (dsv) dsv->GetResource(&depth_res);
            if (depth_res.get() != state.main_depth_res.get()) return false;
         }
         if (state.main_scene_res)
         {
            com_ptr<ID3D11Resource> rtv_res;
            if (rtv) rtv->GetResource(&rtv_res);
            if (rtv_res.get() != state.main_scene_res.get()) return false;
         }
      }
      com_ptr<ID3D11BlendState> blend;
      FLOAT factor[4];
      UINT sample_mask;
      context->OMGetBlendState(&blend, factor, &sample_mask);
      if (!blend) return false;
      D3D11_BLEND_DESC bdesc = {};
      blend->GetDesc(&bdesc);
      if (!bdesc.RenderTarget[0].BlendEnable) return false;

      com_ptr<ID3D11DepthStencilState> dss;
      UINT stencil_ref = 0;
      context->OMGetDepthStencilState(&dss, &stencil_ref);
      D3D11_DEPTH_STENCIL_DESC ddesc = CD3D11_DEPTH_STENCIL_DESC(CD3D11_DEFAULT());
      if (dss) dss->GetDesc(&ddesc);
      if (!ddesc.DepthEnable || ddesc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO) return false;

      // Never fall back from shadow-redirected to unredirected when ForwardScope bound redirected 4K shadow sheets
      const uint32_t variant = (use_shadow_hair ? split_shadow : 0) | (limit_hair_glints ? 0 : split_raw);
      ID3D11PixelShader* const op_ps = GetHairSplitPixelShader(device, state, shader_hash, variant);
      ID3D11PixelShader* const sh_ps = op_ps ? GetHairSplitPixelShader(device, state, shader_hash, variant | split_sheer) : nullptr;
      if (!op_ps || !sh_ps) return false;

      const auto [entry, added] = state.read_only_depth_states.try_emplace(dss.get());
      if (added)
      {
         entry->second.first = dss;
         ddesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
         if (ddesc.DepthFunc == D3D11_COMPARISON_LESS_EQUAL) ddesc.DepthFunc = D3D11_COMPARISON_LESS;
         device->CreateDepthStencilState(&ddesc, &entry->second.second);
      }
      if (!entry->second.second) return false;

      if (!CreateBuffer(device, state.hair_near_cb, 16)) return false;
      if (state.last_hair_near_z != near_blur_z)
      {
         const float cb_data[4] = { near_blur_z, 0.f, 0.f, 0.f };
         context->UpdateSubresource(state.hair_near_cb.get(), 0, nullptr, cb_data, 0, 0);
         state.last_hair_near_z = near_blur_z;
      }

      com_ptr<ID3D11PixelShader> orig_ps;
      context->PSGetShader(&orig_ps, nullptr, nullptr);
      com_ptr<ID3D11Buffer> orig_cb;
      context->PSGetConstantBuffers(hair_near_cb_slot, 1, &orig_cb);
      ID3D11Buffer* const near_cb = state.hair_near_cb.get();
      context->PSSetConstantBuffers(hair_near_cb_slot, 1, &near_cb);

      context->PSSetShader(op_ps, nullptr, 0);
      (*original_draw)();

      context->OMSetDepthStencilState(entry->second.second.get(), stencil_ref);
      context->PSSetShader(sh_ps, nullptr, 0);
      (*original_draw)();

      context->OMSetDepthStencilState(dss.get(), stencil_ref);
      context->PSSetShader(orig_ps.get(), nullptr, 0);
      ID3D11Buffer* const restore_cb = orig_cb.get();
      context->PSSetConstantBuffers(hair_near_cb_slot, 1, &restore_cb);
      hair_splits++;
      return true;
   }

   // Call before every draw and dispatch, first of all. Puts the waiting lines into the scene as soon as the game is done with the characters
   // (either the target changes, or a non-character stage transparent pass like frosted glass 0xB796D725 is about to draw over them).
   // Everything that reads the finished scene or draws glass/effects over characters has to come after this.
   inline void BlendLines(ID3D11DeviceContext* context, DeviceData& device_data, DeviceState& state, uint32_t shader_hash, bool compute, float near_blur_z = 0.f)
   {
      if (!state.scene) return;
      if (!compute && IsCharacterPostOutline(shader_hash))
      {
         com_ptr<ID3D11RenderTargetView> target;
         com_ptr<ID3D11DepthStencilView> depth;
         context->OMGetRenderTargets(1, &target, &depth);
         if (target.get() == state.scene.get() && depth.get() == state.scene_depth.get()) return;
      }
      const com_ptr<ID3D11RenderTargetView> scene = state.scene;
      const com_ptr<ID3D11DepthStencilView> scene_depth = state.scene_depth;
      state.scene = nullptr;
      state.scene_depth = nullptr;
      const com_ptr<ID3D11PixelShader> blend = FindPixelShader(device_data, CompileTimeStringHash("BR Outline Blend"));
      const com_ptr<ID3D11VertexShader> vertex = FindVertexShader(device_data, CompileTimeStringHash("Copy VS"));
      if (!blend || !vertex || !state.line_blend_cb) return;

      // All of it: the draw that comes next may read the scene, and that is unbound as soon as it's a target again
      DrawStateStack<DrawStateStackType::FullGraphics> original;
      DrawStateStack<DrawStateStackType::Compute> original_compute;
      original.Cache(context, device_data.uav_max_count);
      if (compute) original_compute.Cache(context, device_data.uav_max_count);
      com_ptr<ID3D11GeometryShader> orig_gs;
      context->GSGetShader(&orig_gs, nullptr, nullptr);
      if (orig_gs) context->GSSetShader(nullptr, nullptr, 0);
      ID3D11ShaderResourceView* const nothing[3] = {};
      context->PSSetShaderResources(0, 3, nothing);
      ID3D11RenderTargetView* const rtv = scene.get();
      context->OMSetRenderTargets(1, &rtv, scene_depth.get());
      context->OMSetBlendState(state.line_blend.get(), nullptr, 0xFFFFFFFF);
      context->RSSetState(nullptr);
      const D3D11_VIEWPORT viewport = { 0.f, 0.f, state.outline_size[0], state.outline_size[1], 0.f, 1.f };
      context->RSSetViewports(1, &viewport);
      context->IASetInputLayout(nullptr);
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      context->VSSetShader(vertex.get(), nullptr, 0);
      context->PSSetShader(blend.get(), nullptr, 0);
      ID3D11Buffer* const cb = state.line_blend_cb.get();
      context->PSSetConstantBuffers(0, 1, &cb);
      ID3D11ShaderResourceView* const srvs[3] = { state.lines.srv.get(), state.line_depth_srv.get(), state.line_stencil_srv.get() };
      context->PSSetShaderResources(0, 3, srvs);
      if (near_blur_z > 0.f && state.line_near_depth_state)
      {
         const float near_cb[4] = { near_blur_z, 1.f, 0.f, 0.f };
         context->UpdateSubresource(cb, 0, nullptr, near_cb, 0, 0);
         context->OMSetDepthStencilState(state.line_near_depth_state.get(), 0);
         context->Draw(4, 0);
      }
      const float main_cb[4] = { near_blur_z, 0.f, 0.f, 0.f };
      context->UpdateSubresource(cb, 0, nullptr, main_cb, 0, 0);
      context->OMSetDepthStencilState(state.line_depth_state.get(), 0);
      context->Draw(4, 0);
      context->PSSetShaderResources(0, 3, nothing);
      if (orig_gs) context->GSSetShader(orig_gs.get(), nullptr, 0);
      original.Restore(context);
      if (compute) original_compute.Restore(context);
      state.lines_blended_this_frame = true;
      line_blends++;
   }

   inline void CaptureProjection(ID3D11DeviceContext* context, DeviceState& state)
   {
      if (!context) return;
      // Capture main scene depth (sDepth on t4) and main scene RT (RTV0) from ds-cll (0x130D9397)
      // so DrawHairSplit only splits hair draws writing to the main DoF scene, skipping pre-rlr reflection copies.
      {
         com_ptr<ID3D11ShaderResourceView> depth_srv;
         context->PSGetShaderResources(4, 1, &depth_srv);
         state.main_depth_res = nullptr;
         if (depth_srv) depth_srv->GetResource(&state.main_depth_res);

         com_ptr<ID3D11RenderTargetView> scene_rtv;
         context->OMGetRenderTargets(1, &scene_rtv, nullptr);
         state.main_scene_res = nullptr;
         if (scene_rtv) scene_rtv->GetResource(&state.main_scene_res);
      }
      if (!steady_outlines && !outline_fog_blend_enabled) return;
      com_ptr<ID3D11Buffer> cb0;
      context->PSGetConstantBuffers(0, 1, &cb0);
      if (!cb0) return;
      float buf[68] = {};
      if (!ConstantWatch::Get(cb0.get(), sizeof(buf), buf)) return;
      // ds-cll (0x130D9397): mP2W starts at offset 208 (float index 52, 16 floats)
      std::memcpy(&state.fog_cb_data[82 * 4], &buf[52], 64);
      state.has_p2w = true;
      state.fog_dirty = true;
   }

   inline void CaptureHeightFog(ID3D11DeviceContext* context, DeviceState& state, bool variant_b)
   {
      if ((!steady_outlines && !outline_fog_blend_enabled) || !context) return;
      com_ptr<ID3D11Buffer> cb0;
      context->PSGetConstantBuffers(0, 1, &cb0);
      if (!cb0) return;
      float buf[82 * 4] = {};
      if (!ConstantWatch::Get(cb0.get(), sizeof(buf), buf)) return;
      // Copy c0..c81 directly (matches 0xF6D20502); for 0xFCBACB51 swap Scat[4] (c72..c75) and fog (c76)
      std::memcpy(state.fog_cb_data, buf, sizeof(buf));
      if (variant_b)
      {
         std::memcpy(&state.fog_cb_data[72 * 4], &buf[76 * 4], 16);
         std::memcpy(&state.fog_cb_data[73 * 4], &buf[72 * 4], 64);
      }
      state.fog_cb_data[1 * 4 + 3] = variant_b ? 2.f : 1.f;
      state.has_fog = true;
      state.fog_dirty = true;
   }

   inline void ResetFrameOnRecordThread(DeviceState& state)
   {
      state.scene = nullptr;
      state.scene_depth = nullptr;
      state.main_depth_res = nullptr;
      state.main_scene_res = nullptr;
      state.has_p2w = false;
      state.has_fog = false;
      state.fog_dirty = true; // Ensure outline_fog_cb is refreshed next frame even if heightfog does not run
      state.outline_cb_valid = false; // Never rely on cached outline CB contents across frames / discarded command lists
      state.last_hair_near_z = -1.f;
      state.cached_fog_opaque = nullptr;
      state.cached_fog_faded = nullptr;
      state.cached_outline_checked = false;
      state.cached_outline_blend_ready = false;
      state.lines_blended_this_frame = false;
   }

   inline void OnPresent(DeviceState& state)
   {
      ResetFrameOnRecordThread(state); // Only called by main.cpp in immediate-context mode
   }

   // Changes the state of a draw as long as it exists
   struct Scope
   {
      Scope(ID3D11Device* device, ID3D11DeviceContext* new_context, const DeviceData& device_data, DeviceState& state, const ShaderHashesList<OneShaderPerPipeline>& hashes, std::function<void()>* original_draw, bool use_shadow_hair = false, float jitter_x = 0.f, float jitter_y = 0.f, bool allow_steady = true)
      {
         const uint32_t shader_hash = uint32_t(hashes.pixel_shaders[0]);
         if (shader_hash == cloth_hash || shader_hash == skin_hash)
         {
            const bool skin = shader_hash == skin_hash;
            if (smooth_toon_edges || (skin && soft_skin_edges)) BlendLight(device, new_context, device_data, state, skin, original_draw);
            else if (tame_character_rim)
            {
               if (ID3D11PixelShader* const shader = GetRimTamedPixelShader(device, state, shader_hash))
               {
                  Begin(new_context);
                  context->PSSetShader(shader, nullptr, 0);
               }
            }
         }
         else if (shader_hash == outline_hash)
         {
            if (continuous_outlines || steady_outlines || outline_fog_blend_enabled)
               KeepOutline(device, new_context, device_data, state, uint32_t(hashes.vertex_shaders[0]), original_draw, jitter_x, jitter_y, allow_steady);
         }
         else if (limit_hair_glints && Contains(hair_hashes, shader_hash))
         {
            ID3D11PixelShader* const shader = use_shadow_hair ? GetHairShadowPixelShader(device, state, shader_hash) : GetPixelShader(device, state, shader_hash);
            if (!shader) return;
            Begin(new_context);
            context->PSSetShader(shader, nullptr, 0);
            hair_draws++;
         }
         else if (tame_character_rim)
         {
            if (ID3D11PixelShader* const shader = GetRimTamedPixelShader(device, state, shader_hash))
            {
               Begin(new_context);
               context->PSSetShader(shader, nullptr, 0);
            }
         }
      }
      ~Scope()
      {
         if (!context) return;
         context->PSSetShader(pixel_shader.get(), nullptr, 0);
         if (vertex_shader)
         {
            context->VSSetShader(vertex_shader.get(), nullptr, 0);
            ID3D11Buffer* const buffer = vertex_buffer.get();
            context->VSSetConstantBuffers(outline_settings_slot, 1, &buffer);
            if (outline_fog_bound)
            {
               ID3D11Buffer* const ps_buf = outline_ps_buffer.get();
               context->PSSetConstantBuffers(outline_settings_slot, 1, &ps_buf);
            }
         }
         if (ramp)
         {
            ID3D11ShaderResourceView* srv = ramp.get();
            context->PSSetShaderResources(ramp_slot, 1, &srv);
            srv = coordinate.get();
            context->PSSetShaderResources(coordinate_slot, 1, &srv);
            srv = normal.get();
            if (srv) context->PSSetShaderResources(cloth_normal_slot, 1, &srv);
            ID3D11Buffer* const buffer = pixel_buffer.get();
            context->PSSetConstantBuffers(ramp_settings_slot, 1, &buffer);
         }
      }
      Scope(const Scope&) = delete;

      ID3D11DeviceContext* context = nullptr; // Null if the draw doesn't change

   private:
      void Begin(ID3D11DeviceContext* new_context)
      {
         context = new_context;
         context->PSGetShader(&pixel_shader, nullptr, nullptr);
      }

      void KeepOutline(ID3D11Device* device, ID3D11DeviceContext* new_context, const DeviceData& device_data, DeviceState& state, uint32_t vertex_hash, std::function<void()>* original_draw, float jitter_x, float jitter_y, bool allow_steady = true)
      {
         if (!Contains(outline_vertex_hashes, vertex_hash)) return;
         ID3D11VertexShader* const vertex = GetVertexShader(device, state, vertex_hash);
         if (!vertex) return;
         if (!state.cached_outline_checked)
         {
            state.cached_fog_opaque = FindPixelShader(device_data, CompileTimeStringHash("BR Outline Opaque"));
            state.cached_fog_faded = FindPixelShader(device_data, CompileTimeStringHash("BR Outline Faded"));
            state.cached_outline_blend_ready = FindPixelShader(device_data, CompileTimeStringHash("BR Outline Blend")) && FindVertexShader(device_data, CompileTimeStringHash("Copy VS"));
            state.cached_outline_checked = true;
         }
         const bool want_steady = allow_steady && steady_outlines && state.cached_outline_blend_ready;
         const bool use_fog_hlsl = state.cached_fog_opaque && (!want_steady || state.cached_fog_faded);
         ID3D11PixelShader* const opaque = use_fog_hlsl ? state.cached_fog_opaque.get() : GetPixelShader(device, state, outline_hash);
         ID3D11PixelShader* const faded = want_steady ? (use_fog_hlsl ? state.cached_fog_faded.get() : GetPixelShader(device, state, faded_outline_key)) : nullptr;
         if (!opaque || (want_steady && !faded)) return;
         com_array<ID3D11RenderTargetView, 2> targets;
         com_ptr<ID3D11DepthStencilView> depth;
         new_context->OMGetRenderTargets(2, &targets[0], &depth);
         UINT count = 1;
         D3D11_VIEWPORT viewport = {};
         new_context->RSGetViewports(&count, &viewport);
         const bool same_scene = state.scene && targets[0].get() == state.scene.get() && !targets[1] && depth.get() == state.scene_depth.get()
            && count > 0 && std::abs(viewport.TopLeftX) < 1.f && std::abs(viewport.TopLeftY) < 1.f
            && viewport.Width == state.outline_size[0] && viewport.Height == state.outline_size[1]
            && (!want_steady || (state.lines.rtv && state.line_depth_dsv)) && state.outline_settings;
         com_ptr<ID3D11Texture2D> depth_tex;
         D3D11_TEXTURE2D_DESC depth_desc = {};
         if (!same_scene)
         {
            D3D11_TEXTURE2D_DESC desc;
            if (!targets[0] || targets[1] || !depth || count == 0 || !GetSize(targets[0].get(), desc)) return;
            if (std::abs(viewport.TopLeftX) >= 1.f || std::abs(viewport.TopLeftY) >= 1.f || /* DLAA moves it by less than a pixel */ viewport.Width != float(desc.Width) || viewport.Height != float(desc.Height) || desc.SampleDesc.Count != 1) return;
            if (want_steady)
            {
               com_ptr<ID3D11Resource> depth_res;
               depth->GetResource(&depth_res);
               if (depth_res && SUCCEEDED(depth_res->QueryInterface(&depth_tex))) depth_tex->GetDesc(&depth_desc);
               if (!CreateLineTargets(device, state, desc.Width, desc.Height, depth_tex ? &depth_desc : nullptr)) return;
            }
            if (!CreateBuffer(device, state.outline_settings, 32)) return;
            state.outline_size[0] = viewport.Width;
            state.outline_size[1] = viewport.Height;
         }

         // All outline extrusion and smooth crease-termination tapering run in OutlineVertex (no GS geometry/depth mismatch),
         // so DLAA Stream-Out captures 100% exact per-vertex motion vectors for every outline pixel.
         const float values[8] = {
            viewport.Width * 0.5f,
            viewport.Height * 0.5f,
            want_steady ? outline_width : 0.f,
            want_steady ? outline_widening : 1.f,
            continuous_outlines ? 1.f : 0.f,
            viewport.Width / (std::max)(viewport.Height, 1.f),
            0.f,
            0.f
         };
         if (!state.outline_cb_valid || std::memcmp(state.outline_cb_cache, values, sizeof(values)) != 0)
         {
            new_context->UpdateSubresource(state.outline_settings.get(), 0, nullptr, values, 0, 0);
            std::memcpy(state.outline_cb_cache, values, sizeof(values));
            state.outline_cb_valid = true;
         }

         Begin(new_context);
         context->VSGetShader(&vertex_shader, nullptr, nullptr);
         context->VSGetConstantBuffers(outline_settings_slot, 1, &vertex_buffer);
         ID3D11Buffer* const buffer = state.outline_settings.get();
         context->VSSetConstantBuffers(outline_settings_slot, 1, &buffer);
         context->VSSetShader(vertex, nullptr, 0);

         if (use_fog_hlsl)
         {
            if (!state.outline_fog_cb)
            {
               const CD3D11_BUFFER_DESC fdesc(sizeof(state.fog_cb_data), D3D11_BIND_CONSTANT_BUFFER);
               device->CreateBuffer(&fdesc, nullptr, &state.outline_fog_cb);
            }
            if (state.outline_fog_cb)
            {
               const float cur_fog_blend = outline_fog_blend_enabled ? outline_fog_blend : 0.f;
               const bool dims_changed = state.last_fog_w != viewport.Width || state.last_fog_h != viewport.Height || state.last_fog_jx != jitter_x || state.last_fog_jy != jitter_y || state.last_fog_blend != cur_fog_blend;
               if (state.fog_dirty || dims_changed)
               {
                  state.fog_cb_data[1 * 4 + 0] = 1.f / (std::max)(viewport.Width, 1.f);
                  state.fog_cb_data[1 * 4 + 1] = 1.f / (std::max)(viewport.Height, 1.f);
                  state.fog_cb_data[1 * 4 + 2] = cur_fog_blend;
                  if (!(state.has_fog && state.has_p2w)) state.fog_cb_data[1 * 4 + 3] = 0.f;
                  state.fog_cb_data[77 * 4 + 0] = jitter_x;
                  state.fog_cb_data[77 * 4 + 1] = jitter_y;
                  state.fog_cb_data[77 * 4 + 2] = 0.f;
                  state.fog_cb_data[77 * 4 + 3] = 0.f;
                  context->UpdateSubresource(state.outline_fog_cb.get(), 0, nullptr, state.fog_cb_data, 0, 0);
                  state.last_fog_w = viewport.Width;
                  state.last_fog_h = viewport.Height;
                  state.last_fog_jx = jitter_x;
                  state.last_fog_jy = jitter_y;
                  state.last_fog_blend = cur_fog_blend;
                  state.fog_dirty = false;
               }
               context->PSGetConstantBuffers(outline_settings_slot, 1, &outline_ps_buffer);
               ID3D11Buffer* const fcb = state.outline_fog_cb.get();
               context->PSSetConstantBuffers(outline_settings_slot, 1, &fcb);
               outline_fog_bound = true;
            }
         }

         if (want_steady)
         {
            // The thin ones, into their own picture. "BlendLines()" made sure that it has no lines of another scene
            if (!state.scene)
            {
               state.scene = targets[0];
               state.scene_depth = depth;
               if (state.line_depth_has_stencil && depth_tex)
               {
                  // Seed line_depth from scene_depth so Pass 1 gets Early-Z rejection against all opaque character/scene geometry;
                  // clear stencil to 0 so BlendLines only touches pixels where a faded outline actually passed depth test and wrote stencil=1.
                  context->CopyResource(state.line_depth.get(), depth_tex.get());
                  context->ClearDepthStencilView(state.line_depth_dsv.get(), D3D11_CLEAR_STENCIL, 1.f, 0);
               }
               else
               {
                  context->ClearDepthStencilView(state.line_depth_dsv.get(), D3D11_CLEAR_DEPTH, 1.f, 0);
               }
            }
            com_ptr<ID3D11BlendState> blend;
            float blend_factor[4];
            UINT sample_mask;
            context->OMGetBlendState(&blend, blend_factor, &sample_mask);
            const bool restore_blend = (blend != nullptr) || (sample_mask != 0xFFFFFFFFu);
            if (restore_blend) context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
            com_ptr<ID3D11DepthStencilState> orig_dss;
            UINT orig_stencil_ref = 0;
            const bool use_stencil_dss = state.line_depth_has_stencil && state.line_write_depth_state;
            if (use_stencil_dss)
            {
               context->OMGetDepthStencilState(&orig_dss, &orig_stencil_ref);
               context->OMSetDepthStencilState(state.line_write_depth_state.get(), 1u);
            }
            ID3D11RenderTargetView* rtv = state.lines.rtv.get();
            context->OMSetRenderTargets(1, &rtv, state.line_depth_dsv.get());
            context->PSSetShader(faded, nullptr, 0);
            (*original_draw)();

            rtv = targets[0].get();
            context->OMSetRenderTargets(1, &rtv, depth.get());
            if (use_stencil_dss) context->OMSetDepthStencilState(orig_dss.get(), orig_stencil_ref);
            if (restore_blend) context->OMSetBlendState(blend.get(), blend_factor, sample_mask);
         }
         context->PSSetShader(opaque, nullptr, 0);
         outline_draws++;
      }

      static bool GetSize(ID3D11RenderTargetView* view, D3D11_TEXTURE2D_DESC& desc)
      {
         com_ptr<ID3D11Resource> resource;
         com_ptr<ID3D11Texture2D> texture;
         view->GetResource(&resource);
         if (FAILED(resource->QueryInterface(&texture))) return false;
         texture->GetDesc(&desc);
         return true;
      }

      void BlendLight(ID3D11Device* device, ID3D11DeviceContext* new_context, const DeviceData& device_data, DeviceState& state, bool skin, std::function<void()>* original_draw)
      {
         const com_ptr<ID3D11PixelShader> amount = FindPixelShader(device_data, skin ? CompileTimeStringHash("BR Skin Light Amount") : CompileTimeStringHash("BR Cloth Light Amount"));
         const com_ptr<ID3D11PixelShader> color = FindPixelShader(device_data, skin ? CompileTimeStringHash("BR Skin Light Color") : CompileTimeStringHash("BR Cloth Light Color"));
         ID3D11PixelShader* patched = tame_character_rim ? GetPixelShader(device, state, skin ? skin_rim_key : cloth_rim_key) : nullptr;
         if (!patched) patched = GetPixelShader(device, state, skin ? skin_hash : cloth_hash);
         const com_ptr<ID3D11PixelShader> gloss = skin ? com_ptr<ID3D11PixelShader>() : FindPixelShader(device_data, CompileTimeStringHash("BR Cloth Gloss"));
         if (!amount || !color || !patched || (!skin && !gloss)) return;
         com_array<ID3D11RenderTargetView, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets;
         com_ptr<ID3D11DepthStencilView> depth;
         new_context->OMGetRenderTargets(UINT(std::size(targets)), &targets[0], &depth);
         if (!targets[0] || !depth) return;
         D3D11_TEXTURE2D_DESC desc;
         if (!GetSize(targets[0].get(), desc)) return;
         ramp_slot = skin ? skin_ramp_slot : cloth_ramp_slot;
         new_context->PSGetShaderResources(ramp_slot, 1, &ramp);
         if (!ramp || desc.SampleDesc.Count != 1 || !CreateTarget(device, state.coordinates, desc.Width, desc.Height) || !CreateTarget(device, state.color, desc.Width, desc.Height) || (gloss && !CreateTarget(device, state.normals, desc.Width, desc.Height, DXGI_FORMAT_R16G16B16A16_UNORM)) || !CreateBuffer(device, state.ramp_settings))
         {
            ramp = nullptr;
            return;
         }

         Begin(new_context);
         context->PSGetShaderResources(coordinate_slot, 1, &coordinate);
         context->PSGetConstantBuffers(ramp_settings_slot, 1, &pixel_buffer);
         com_ptr<ID3D11BlendState> blend;
         float blend_factor[4];
         UINT sample_mask;
         context->OMGetBlendState(&blend, blend_factor, &sample_mask);

         const float values[4] = { skin && soft_skin_edges ? skin_radius : 0.f, smooth_toon_edges ? 1.f : 0.f, 1.f / desc.Width, 1.f / desc.Height };
         context->UpdateSubresource(state.ramp_settings.get(), 0, nullptr, values, 0, 0);
         ID3D11Buffer* const buffer = state.ramp_settings.get();
         context->PSSetConstantBuffers(ramp_settings_slot, 1, &buffer);
         ID3D11ShaderResourceView* srv = nullptr;
         context->PSSetShaderResources(coordinate_slot, 1, &srv);
         context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
         // All passes are the game's own draw, so they cover the same pixels: it selects skin and cloth by stencil
         const float zeros[4] = {};
         ID3D11RenderTargetView* rtv = nullptr;
         if (gloss)
         {
            context->PSGetShaderResources(cloth_normal_slot, 1, &normal);
            rtv = state.normals.rtv.get();
            context->OMSetRenderTargets(1, &rtv, depth.get());
            context->PSSetShader(gloss.get(), nullptr, 0);
            (*original_draw)();
         }
         rtv = state.coordinates.rtv.get();
         context->ClearRenderTargetView(rtv, zeros);
         context->OMSetRenderTargets(1, &rtv, depth.get());
         if (normal) // From here on, also for the game's shader
         {
            srv = state.normals.srv.get();
            context->PSSetShaderResources(cloth_normal_slot, 1, &srv);
         }
         context->PSSetShader(amount.get(), nullptr, 0);
         (*original_draw)();
         rtv = state.color.rtv.get();
         context->OMSetRenderTargets(1, &rtv, depth.get());
         srv = state.coordinates.srv.get();
         context->PSSetShaderResources(coordinate_slot, 1, &srv);
         context->PSSetShader(color.get(), nullptr, 0);
         (*original_draw)();

         ID3D11RenderTargetView* original_targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
         for (size_t i = 0; i < std::size(targets); i++) original_targets[i] = targets[i].get();
         context->OMSetRenderTargets(UINT(std::size(targets)), original_targets, depth.get());
         context->OMSetBlendState(blend.get(), blend_factor, sample_mask);
         srv = state.color.srv.get();
         context->PSSetShaderResources(ramp_slot, 1, &srv);
         context->PSSetShader(patched, nullptr, 0);
         light_draws++;
      }

      com_ptr<ID3D11PixelShader> pixel_shader;
      com_ptr<ID3D11VertexShader> vertex_shader;
      com_ptr<ID3D11Buffer> vertex_buffer, pixel_buffer, outline_ps_buffer;
      com_ptr<ID3D11ShaderResourceView> ramp, coordinate, normal;
      UINT ramp_slot = 0;
      bool outline_fog_bound = false;
   };
}
