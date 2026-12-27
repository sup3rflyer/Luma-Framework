#pragma once
#include <string_view>

#include "constant_watch.h"
#include "shadow_window.h"
#include "character_patches.h"

// Shadows of the main light, from the same casters that the game draws into its four shadow maps.
//  - Every shader that reads a shadow map reads it one texel off ("vSMOf" is added to a position that is already in the middle of a texel). Drawing the maps one texel over lines all of them up, without touching any of the readers.
//  - The shadow mask of the whole screen (package "wid") is made by our shader instead, see "Luma_BR_ShadowMask". The same pass also writes the ambient light, which stays the game's.
//  - Our mask reads its own set of maps: every caster is drawn a second time, into a map with four times the texels that stay on the same spot of the world, see "shadow_window.h".
//  - Changing the render target for every draw is what costs time on the graphics card (10 ms and more per frame), not the drawing. So all versions of a map are drawn into one large texture, the sheet.
//  - Every other shader that reads the maps is redirected to the sheet too ("OnShader", "ForwardScope"). That includes the light that shines through skin, which finds the maps under other names ("sSSSTransmitMap"). So the game's own maps stay empty: nothing is drawn into them, or copied. As soon as something needs them they are filled again, see "need_legacy_shadow_copy".
//  - The game only draws the maps that have casters. The others keep what was drawn into them last, until they are cleared. The sheets do the same, see "IsSharp" and "OnClear".
//  - In the Heartscape the first map reaches 1600 to 3200 units far, so one texel covers up to 9 pixels in front of the camera. There, its casters are drawn a third time: the part of the map that is close to the camera, 2 to 4 times as large.
namespace Shadows
{
   constexpr uint32_t mask_hash = 0x2E6CAA73;
   constexpr UINT map_count = 4, sharp_size = 4096;
   constexpr UINT game_left = sharp_size, game_size_max = 2048; // Columns of the sheet: our map, the game's, the enlarged part. The last two are missing where they aren't needed
   constexpr UINT depth_slot = 5, stencil_slot = 9, near_slot = 10, caster_constants_slot = 2; // Of the shadow mask pass. Our settings follow after the constants of the maps
   constexpr UINT forward_cb_slot = 6; // Free in forward _cll shaders (holds vSMOf[4], scSMD[4], scSM2D[4])
   constexpr uint32_t skin_hash = 0x7F0FD154; // "dscharas4-cll", the light on skin. It measures in the shadow maps how much skin the light has to pass
   constexpr UINT skin_slot = 5, skin_constants_size = 73 * 16, skin_offsets = 57 * 16; // "sSSSTransmitMap1" to 4, and "vCOffset[4]" in its constants: position in a map * xy + zw
   constexpr UINT gbuf_fade_cb_slot = 7; // Free in 4-MRT GBuffer shaders (holds universal near-lens fade sphere params)

   inline bool enabled = true, distance_blur = true, close_up = true, camera_fade_sphere = true;
   inline float softness = 1.f;
   inline std::atomic<uint32_t> caster_draws = 0, masks = 0, kept_masks = 0, forward_draws = 0, forward_patched = 0, fade_sphere_patched = 0, gbuf_fade_patched = 0;
   inline std::atomic<uint32_t> sharp_maps = 0, loose_maps = 0, game_maps = 0, near_maps = 0; // Maps that a mask read: ours, ours but not in the same place as before, the game's, enlarged ones
   inline std::atomic<int> diag_near_zoom = 0;
   inline std::atomic<float> diag_c0_texel = 0.f;
   inline std::atomic<float> diag_focus_dist = 0.f;

   inline std::atomic<uint32_t> skipped_game_draws = 0; // Draws into the game's own maps that weren't needed
   inline std::atomic<bool> game_maps_filled = false;   // In this frame
   inline bool keep_game_maps = false;                  // For snapshots whose shadow maps are read by the offline tests

   // Pixel shaders that read the game's shadow maps, but couldn't be redirected. In none of the 299 that the game has, and none of the 25 with "sSSSTransmitMap"
   inline std::atomic<uint32_t> unredirected_readers = 0;
   // The texture slots of all other pixel shaders. Now and then it is checked whether one of them has a shadow map in there, see "FindHiddenReader"
   inline std::shared_mutex texture_slots_mutex;
   inline std::unordered_map<uint32_t, uint32_t> texture_slots;

   // Shadow maps that the game might clear without drawing anything into them. "OnClear" runs on the thread that also draws them
   struct Watch
   {
      std::atomic<ID3D11Resource*> resource = nullptr;
      std::atomic<bool> cleared = false;
   };
   constexpr int watch_count = 12;
   inline Watch watches[watch_count];
   inline void (*next_on_clear)(ID3D11Device*, ID3D11DeviceContext*, ID3D11Resource*) = nullptr;

   inline void OnClear(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Resource* resource)
   {
      for (Watch& watch : watches)
      {
         if (watch.resource.load(std::memory_order_relaxed) == resource) watch.cleared.store(true, std::memory_order_relaxed);
      }
      if (next_on_clear) next_on_clear(device, context, resource);
   }

   struct ForwardShaderInfo
   {
      uint8_t first_slot = 2;
      uint8_t cascade_count = 4;
      bool has_spc_scl = false;
      bool has_fade_sphere = false;
      bool has_chara_gi = false;
      bool is_hair = false;
      bool has_rim_tame = false;
      int8_t transmit_slot = -1; // "sSSSTransmitMap", only in "pbb-*snsss_cll"
      uint32_t other_slots = 0;  // The 2D textures that aren't redirected, see "FindHiddenReader"
      std::vector<uint8_t> code;
   };
   inline std::shared_mutex forward_code_mutex;
   inline std::unordered_map<uint32_t, ForwardShaderInfo> forward_patched_code;
   inline std::shared_mutex gbuf_fade_code_mutex;
   inline std::unordered_map<uint32_t, std::vector<uint8_t>> gbuf_fade_patched_code;
   inline std::shared_mutex skinned_vs_mutex;
   inline std::unordered_set<uint32_t> skinned_caster_vs_overflow;
   inline std::atomic<uint32_t> skinned_vs_overflow_count = 0;
   constexpr uint32_t kSkinnedVsTableMask = 2047u; // 2048-slot lock-free open-addressed hash table (game has < 200 skinned VS hashes)
   inline std::atomic<uint32_t> skinned_vs_table[kSkinnedVsTableMask + 1u] = {};

   // Tracks skinned character vertex shaders (those declaring BLENDINDICES in DXBC ISGN) so character shadow casters
   // draw double-sided (CULL_NONE) into our sharp/near shadow maps, sealing single-sided face/hair/collar shadow holes
   // without ever affecting static indoor ceilings/walls.
   inline void OnVertexShader(uint32_t shader_hash, const std::byte* shader_object, size_t shader_object_size)
   {
      if (shader_hash == 0 || !shader_object || shader_object_size < 32) return;
      static constexpr char needle[] = "BLENDINDICES";
      const char* const bytes = reinterpret_cast<const char*>(shader_object);
      if (std::search(bytes, bytes + shader_object_size, needle, needle + sizeof(needle) - 1) == bytes + shader_object_size) return;
      uint32_t slot = (shader_hash * 2654435761u) & kSkinnedVsTableMask;
      for (uint32_t probe = 0; probe < 64u; probe++, slot = (slot + 1u) & kSkinnedVsTableMask)
      {
         uint32_t cur = skinned_vs_table[slot].load(std::memory_order_acquire);
         if (cur == shader_hash) return;
         if (cur == 0u && skinned_vs_table[slot].compare_exchange_strong(cur, shader_hash, std::memory_order_acq_rel, std::memory_order_acquire))
            return;
         if (cur == shader_hash) return;
      }
      const std::unique_lock lock(skinned_vs_mutex);
      if (skinned_caster_vs_overflow.insert(shader_hash).second)
         skinned_vs_overflow_count.fetch_add(1u, std::memory_order_release);
   }

   inline bool IsSkinnedCasterVS(uint32_t vs_hash)
   {
      if (vs_hash == 0) return false;
      uint32_t slot = (vs_hash * 2654435761u) & kSkinnedVsTableMask;
      for (uint32_t probe = 0; probe < 64u; probe++, slot = (slot + 1u) & kSkinnedVsTableMask)
      {
         const uint32_t cur = skinned_vs_table[slot].load(std::memory_order_acquire);
         if (cur == vs_hash) return true;
         if (cur == 0u) break;
      }
      if (skinned_vs_overflow_count.load(std::memory_order_acquire) == 0u) return false;
      const std::shared_lock lock(skinned_vs_mutex);
      return skinned_caster_vs_overflow.contains(vs_hash);
   }

   struct ForwardSettings // Bound to cb6 in patched forward shaders (0..11 = cascades 0..3, 12..15 = Cascade 0 near_window, 16 = mrlr vAmbSpcScl, 17 = per-pixel Camera Fade-Sphere, 18 = "sSSSTransmitMap", 19..20 = forward CharaGI + rim tame)
   {
      float vSMOf[map_count][4];
      float scSMD[map_count][4];
      float scSM2D[map_count][4];
      float near_vSMOf[4];
      float near_scSMD[4];
      float near_scSM2D[4];
      float near_window[4]; // xy = near width/height in texels, zw = near left/top (0 when inactive)
      float amb_spc_scl[4]; // rgb = mrlr vAmbSpcScl so stage camera-fade props match deferred twilight/indoor reflections
      float fade_sphere[4]; // x = R_inner (cm), y = 1 / (R_outer - R_inner), z = enabled (0/1), w = 0. Always off, see "ForwardScope"
      float transmit[4];    // Position in the game's map * xy + zw is the one in the sheet
      float chara_gi_scale[4]; // xy = (480 / targetW, 270 / targetH), z = giStrength, w = aoStrength (0 when inactive)
      float chara_gi_clamp[4]; // xy = (479, 269), z = isHair (0/1), w = rimTameEnable (0/1)
   };
   constexpr UINT chara_gi_tex_slot = 22u, chara_dir_tex_slot = 23u;

   struct GBufferFadeSettings // Bound to cb7 in patched 4-MRT GBuffer shaders of the stage for the near-lens fade sphere
   {
      float proj_params[4]; // (2.0 / width, -2.0 / height, tanHalfFovX, tanHalfFovY)
      float fade_params[4]; // (inner radius, 1 / width of the fade, both in near planes; enableFlag, temporalPhase)
   };

   // Belongs to the device, see "GameDeviceData". The game only draws on its immediate context
   struct DeviceState
   {
      struct Map
      {
         com_ptr<ID3D11Resource> texture; // Keeps the key's address from being reused
         com_ptr<ID3D11Buffer> constants; // Copy of what the first caster was drawn with
         UINT constants_size = 0;
         int bias_register = 0;
         bool moved = false;
         UINT size = 0;
         uint64_t last_frame = 0; // That it was drawn in
         uint64_t last_used = 0;  // That something read it in
         int watch = -1;          // In "watches"
         bool skipped = false;    // The sheet has what the game drew last, its own map doesn't

         // Our own, sharper one
         com_ptr<ID3D11ShaderResourceView> sheet_srv;
         com_ptr<ID3D11RenderTargetView> sheet_rtv;
         bool wide = false;   // Has room for the enlarged part
         bool legacy = false; // Has room for the game's map
         UINT width = 0, near_left = 0; // Of the sheet, and where the enlarged part starts
         ShadowWindow::Map window;
         uint64_t sharp_frame = 0; // Holds everything that the game drew in this frame

         // The part close to the camera, only for the first of the four maps
         bool is_first = false; // As of the last mask
         ShadowWindow::Viewport near_window;
         int near_zoom = 0;
         uint64_t near_frame = 0; // As above
      };
      struct DepthViews
      {
         com_ptr<ID3D11Resource> texture;
         com_ptr<ID3D11ShaderResourceView> stencil;
         com_ptr<ID3D11DepthStencilView> read_only;
         uint64_t last_frame = 0;
      };
      std::unordered_map<ID3D11Resource*, Map> maps;
      std::unordered_map<ID3D11Resource*, DepthViews> depths;
      std::unordered_map<ID3D11DepthStencilState*, std::pair<com_ptr<ID3D11DepthStencilState>, com_ptr<ID3D11DepthStencilState>>> depth_states; // The game's, then the same without writing
      std::unordered_map<ID3D11RasterizerState*, std::pair<com_ptr<ID3D11RasterizerState>, com_ptr<ID3D11RasterizerState>>> scissor_states; // The game's, then the same with scissors
      std::unordered_map<ID3D11RasterizerState*, std::pair<com_ptr<ID3D11RasterizerState>, com_ptr<ID3D11RasterizerState>>> scissor_cull_none_states; // Same with scissors + CULL_NONE for skinned character casters
      ID3D11RasterizerState* last_scissor_key[2] = {};
      ID3D11RasterizerState* last_scissor_val[2] = {};
      struct ForwardShaderCache
      {
         com_ptr<ID3D11PixelShader> ps;
         uint8_t first_slot = 0, cascade_count = 0;
         int8_t transmit_slot = -1;
         bool has_spc_scl = false, has_chara_gi = false, is_hair = false, has_rim_tame = false;
         bool known_present = false;
      };
      com_ptr<ID3D11DepthStencilView> sheet_depth[2][2]; // Without and with the game's map, narrow and wide. Shared, the game draws one map after the other
      // The map that is being drawn. Its sheet stays bound in place of the game's map, until the first draw that isn't a caster of it
      Map* open = nullptr;
      Map* depth_owner = nullptr; // The last one that was open. The depth in the sheet is still its
      com_ptr<ID3D11RenderTargetView> open_rtv; // The game's
      com_ptr<ID3D11DepthStencilView> open_dsv;
      ShadowWindow::View view; // Of the last mask
      uint64_t view_frame = 0;
      float focus_dist = 0.f; // Telephoto cutscene camera->subject distance for centering the zoomed near shadow tile
      com_ptr<ID3D11BlendState> only_alpha, no_alpha;
      com_ptr<ID3D11Buffer> settings, forward_settings, gbuf_fade_cb;
      com_ptr<ID3D11Buffer> skin_constants, skin_work, skin_places; // The game's constants of "skin_hash" with other "vCOffset", what they are put together in, and those
      UINT skin_size = 0;
      std::unordered_map<uint32_t, ForwardShaderCache> forward_shaders;
      std::unordered_map<uint32_t, com_ptr<ID3D11PixelShader>> gbuf_fade_shaders;
      uint32_t last_gbuf_fade_hash = 0;
      ID3D11PixelShader* last_gbuf_fade_ps = nullptr;
      uint64_t gbuf_vp_frame = 0;
      float last_gbuf_vfov = -1.f;
      ID3D11Resource* last_mask_maps[map_count] = {};
      ForwardSettings last_forward_settings = {};
      bool has_forward_settings = false;
      GBufferFadeSettings last_gbuf_fade = {};
      bool has_gbuf_fade = false;
      uint64_t gbuf_fade_frame = 0;
      float last_vp_w = 0.f, last_vp_h = 0.f;
      float amb_spc_scl[4] = { 1.f, 1.f, 1.f, 1.f };
      float camera_pitch_down = 0.2f; // mV2W[2].y: <= 0 looking up/horizon, > 0.25 looking down/close
      bool has_camera_pitch = false;
      struct VolumetricShadowData
      {
         float mW2S[map_count][16] = {};
         float window[map_count][4] = {};        // (w, h, left, top) in texels
         float texture_scale[map_count][4] = {}; // (1/texW, 1/texH, 0, 0)
         float map_size[map_count] = {};
         com_ptr<ID3D11ShaderResourceView> maps[map_count];
         uint64_t frame = 0;
         bool valid = false;
      };
      VolumetricShadowData vol_shadow;
      uint64_t frame = 1;
      bool active = false; // Only changes between frames: all maps of a frame have to be drawn the same way
      // The game's own maps are drawn and filled as well. Only changes between frames
      bool need_legacy_shadow_copy = true;
      bool legacy_latched = false; // Something reads them that couldn't be redirected: for good
      uint64_t legacy_until = 0;   // Frame. Moves on while the game's mask is drawn instead of ours, or while a map is drawn without having been cleared ("IsSharp" relies on "OnClear")
      bool has_mask = false;       // Ours was drawn before
      std::unordered_set<uint32_t> checked_readers; // In this frame

      ~DeviceState()
      {
         for (auto& entry : maps) Unwatch(entry.second);
      }
      static void Unwatch(Map& map)
      {
         if (map.watch >= 0) watches[map.watch].resource.store(nullptr, std::memory_order_relaxed);
         map.watch = -1;
      }
   };

   // Whether the sheet has everything that the game's map would have. That of an earlier frame too if the game didn't draw it again: it keeps such maps and still reads them
   inline bool IsSharp(const DeviceState& state, DeviceState::Map& map)
   {
      if (map.last_frame != state.frame && map.watch >= 0 && watches[map.watch].cleared.load(std::memory_order_relaxed)) map.sharp_frame = map.near_frame = 0; // The game's map is empty now, which is right
      map.last_used = state.frame;
      return map.sheet_srv && map.sharp_frame != 0 && (map.sharp_frame == state.frame || (map.skipped && map.sharp_frame == map.last_frame));
   }

   inline void LatchLegacy(DeviceState& state, const char* reason, uint32_t shader_hash)
   {
      if (state.legacy_latched) return;
      state.legacy_latched = true;
      reshade::log::message(reshade::log::level::warning, std::format("Blue Reflection: the game's own shadow maps are drawn as well from now on, because {} (shader 0x{:08X})", reason, shader_hash).c_str());
   }

   // For readers that aren't known from their constants: compares the textures of each shader with the shadow maps. Once per shader, in one of 32 frames
   inline void FindHiddenReader(ID3D11DeviceContext* context, DeviceState& state, uint32_t shader_hash)
   {
      if (!state.checked_readers.insert(shader_hash).second) return;
      uint32_t slots = 0;
      {
         const std::shared_lock lock(texture_slots_mutex);
         if (const auto it = texture_slots.find(shader_hash); it != texture_slots.end()) slots = it->second;
      }
      if (shader_hash == skin_hash) slots &= ~(15u << skin_slot); // "ForwardScope" takes care of these
      else if (slots == 0)
      {
         const std::shared_lock lock(forward_code_mutex);
         if (const auto it = forward_patched_code.find(shader_hash); it != forward_patched_code.end()) slots = it->second.other_slots;
      }
      if (slots == 0) return;
      com_ptr<ID3D11ShaderResourceView> srvs[32];
      context->PSGetShaderResources(0, 32, &srvs[0]);
      for (UINT i = 0; i < 32; i++)
      {
         if ((slots >> i & 1) == 0 || !srvs[i]) continue; // Others are left over from an earlier pass, as the four maps in that of the lights
         com_ptr<ID3D11Resource> resource;
         srvs[i]->GetResource(&resource);
         if (const auto it = state.maps.find(resource.get()); it != state.maps.end() && it->second.skipped) return LatchLegacy(state, "an unknown shader reads them", shader_hash);
      }
   }

   struct Settings // Same as in the shader
   {
      float window[map_count][4];
      float map_size[map_count];
      int bias_register[map_count];
      float distance_blur;
      float softness;
      float jitter[2];
      float near_window[4];
      float texture_scale[map_count][4]; // 1 / size of each texture
      float near_texture[4]; // The same, then where the enlarged part starts
   };

   inline void RegisterShaders()
   {
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Shadow Mask"), ShaderDefinition{ "Luma_BR_ShadowMask", reshade::api::pipeline_subobject_type::pixel_shader });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR WID Ambient"), ShaderDefinition{ "Luma_BR_WID_Ambient", reshade::api::pipeline_subobject_type::pixel_shader });
      next_on_clear = OpaqueAlpha::on_clear_rtv; // Both are only used while "OpaqueAlpha" is on
      OpaqueAlpha::on_clear_rtv = &OnClear;
   }

   inline bool ReflectForwardShadow(const std::byte* shader_object, size_t shader_object_size, uint32_t& vsmof_reg, uint32_t& scsmd_reg, uint32_t& scsm2d_reg, uint8_t& first_slot, uint8_t& cascade_count, int* vamb_param_out = nullptr, int* veye_out = nullptr, int* atcolor_out = nullptr)
   {
      CharacterPatches::RdefInfo rdef;
      if (!CharacterPatches::ParseRdef(shader_object, shader_object_size, rdef)) return false;
      if (rdef.vsmof_reg < 0 || rdef.shadow_slots[0] < 0) return false;
      // "pbb-*nsnsss_cll" (skin) and "objectriver" only have the first one, their filters don't depend on the size of the map
      const bool has_texels = rdef.scsmd_reg >= 0 && rdef.scsm2d_reg >= 0;
      if (!has_texels && (rdef.scsmd_reg >= 0 || rdef.scsm2d_reg >= 0)) return false;
      vsmof_reg = uint32_t(rdef.vsmof_reg);
      scsmd_reg = has_texels ? uint32_t(rdef.scsmd_reg) : UINT32_MAX; // Matches no register
      scsm2d_reg = has_texels ? uint32_t(rdef.scsm2d_reg) : UINT32_MAX;
      uint8_t cnt = 1;
      while (cnt < 4 && rdef.shadow_slots[cnt] == rdef.shadow_slots[0] + cnt) cnt++;
      first_slot = uint8_t(rdef.shadow_slots[0]);
      cascade_count = cnt;
      // Non-character stage forward shaders (no rampIndex, no vAmbSpcScl) that sample sAmbSpc0 via vAmbParam/vAmbSpcWgt
      const bool is_stage_fwd = has_texels && (rdef.ramp_index_reg < 0 && rdef.vamb_spc_scl_reg < 0 && rdef.vamb_param_reg >= 0 && rdef.vamb_spc_wgt_reg >= 0);
      if (vamb_param_out) *vamb_param_out = is_stage_fwd ? rdef.vamb_param_reg : -1;
      if (veye_out) *veye_out = is_stage_fwd ? rdef.veye_reg : -1;
      if (atcolor_out) *atcolor_out = is_stage_fwd ? rdef.atcolor_reg : -1;
      return true;
   }

   // Whether a pixel shader has any of the four shadow maps
   inline bool ReadsShadowMaps(const std::byte* shader_object, size_t shader_object_size)
   {
      CharacterPatches::RdefInfo rdef;
      return CharacterPatches::ParseRdef(shader_object, shader_object_size, rdef) && std::any_of(std::begin(rdef.shadow_slots), std::end(rdef.shadow_slots), [](int slot) { return slot >= 0; });
   }

   // The 2D textures that a shader declares, one bit per slot
   inline uint32_t GetTextureSlots(const uint32_t* tokens, size_t count)
   {
      constexpr uint32_t op_dcl_resource = 88, texture_2d = 3;
      std::vector<CharacterPatches::Instruction> code;
      uint32_t slots = 0;
      if (!CharacterPatches::Parse(tokens, count, code)) return slots;
      for (const auto& i : code)
      {
         const uint32_t* const t = tokens + i.start;
         if (i.opcode == op_dcl_resource && i.length >= 4 && (t[0] >> 11 & 31) == texture_2d && t[2] < 32) slots |= 1u << t[2];
      }
      return slots;
   }

   // The slot of a texture with this name, or -1
   inline int FindTexture(const std::byte* shader_object, size_t shader_object_size, std::string_view name)
   {
      const auto read = [&](size_t offset)
      {
         uint32_t value = 0;
         if (offset + 4 <= shader_object_size) std::memcpy(&value, shader_object + offset, 4);
         return value;
      };
      const std::string_view object(reinterpret_cast<const char*>(shader_object), shader_object_size);
      const uint32_t chunks = (std::min)(read(28), 32u);
      for (uint32_t i = 0; i < chunks; i++)
      {
         const size_t chunk = read(32 + i * 4), body = chunk + 8;
         if (read(chunk) != 0x46454452u) continue; // "RDEF"
         const uint32_t count = (std::min)(read(body + 8), 256u);
         for (uint32_t j = 0; j < count; j++)
         {
            const size_t binding = body + read(body + 12) + size_t(j) * 32, text = body + read(binding);
            if (read(binding + 4) == 2u && text + name.size() < object.size() && object.substr(text, name.size()) == name && object[text + name.size()] == 0) return int(read(binding + 20)); // 2: texture
         }
      }
      return -1;
   }

   // "pbb-*snsss_cll" (skin in the forward pass) has a single "sample" of "sSSSTransmitMap". Moves its position to the sheet. Only after "RedirectForwardShadows"
   inline CharacterPatches::Tokens RedirectTransmit(const CharacterPatches::Tokens& source, uint32_t slot)
   {
      using namespace CharacterPatches;
      std::vector<Instruction> code;
      if (!Parse(source.data(), source.size(), code)) return {};
      std::vector<Edit> edits;
      uint32_t position = 0;
      bool has_buffer = false, has_sample = false;
      for (const Instruction& i : code)
      {
         const uint32_t* const t = source.data() + i.start;
         if (i.opcode == op_dcl_constant_buffer && i.length == 4 && t[2] == forward_cb_slot)
         {
            edits.push_back({ i.start + 3, 1, { uint32_t(sizeof(ForwardSettings) / 16) } });
            has_buffer = true;
         }
         if (i.opcode != op_sample) continue;
         size_t operand = 1; // Then: result, position, texture, sampler. Two tokens each
         while (operand < i.length && (t[operand - 1] >> 31) != 0) operand++;
         if (operand + 8 != i.length || (t[operand + 4] & 0x000FF000u) != 0x00007000u || t[operand + 5] != slot) continue;
         if (has_sample || !IsTemp(t + operand + 2)) return {};
         has_sample = true;
         if (!AddTemp(source.data(), code, edits, position)) return {};
         Tokens move;
         Add(move, op_mad, { Write(temp, position, mask_xy), Read(temp, t[operand + 3], (t[operand + 2] >> 4) & 0xFFu), Buffer(forward_cb_slot, 18u, xyxx), Buffer(forward_cb_slot, 18u, zwzz) });
         edits.push_back({ i.start, 0, std::move(move) });
         edits.push_back({ i.start + operand + 2, 2, Read(temp, position, xyxx) });
      }
      if (!has_buffer || !has_sample) return {};
      std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.start < b.start; });
      return Apply(source.data(), source.size(), edits);
   }

   inline bool PatchIsgnSvPositionMask(std::vector<uint8_t>& container, uint8_t add_mask)
   {
      if (container.size() < 36) return false;
      auto read_u32 = [&](size_t off) -> uint32_t {
         uint32_t v = 0;
         if (off + 4 <= container.size()) std::memcpy(&v, container.data() + off, 4);
         return v;
      };
      const uint32_t chunk_count = read_u32(28);
      if (32 + size_t(chunk_count) * 4 > container.size()) return false;
      bool patched = false;
      for (uint32_t i = 0; i < chunk_count; i++)
      {
         const size_t off = read_u32(32 + size_t(i) * 4);
         if (off + 8 > container.size()) continue;
         const uint32_t tag = read_u32(off);
         if (tag != 0x4E475349u && tag != 0x31475349u) continue; // "ISGN" or "ISG1"
         const uint32_t chunk_sz = read_u32(off + 4);
         if (off + 8 + chunk_sz > container.size() || chunk_sz < 8) continue;
         const size_t body = off + 8;
         const uint32_t elem_count = read_u32(body);
         const uint32_t elem_off = read_u32(body + 4);
         const size_t stride = (tag == 0x31475349u) ? 32u : 24u;
         for (uint32_t e = 0; e < elem_count; e++)
         {
            const size_t eo = body + elem_off + size_t(e) * stride;
            if (eo + stride > body + chunk_sz) break;
            const size_t field_base = (tag == 0x31475349u) ? (eo + 4) : eo;
            const uint32_t sys_val = read_u32(field_base + 8);
            const uint32_t reg = read_u32(field_base + 16);
            if (sys_val == 1u && reg == 0u) // D3D_NAME_POSITION on v0
            {
               container[field_base + 20] |= add_mask;
               container[field_base + 21] |= add_mask;
               patched = true;
            }
         }
      }
      if (!patched) return false;
      Hash::MD5::Digest md5_digest = Shader::CalcDXBCHash(container.data(), container.size());
      auto* hdr = reinterpret_cast<Shader::DXBCHeader*>(container.data());
      std::memcpy(hdr->hash, &md5_digest.data, Shader::DXBCHeader::hash_size);
      return true;
   }

   // Only the stage gets the near-lens fade: in close-ups Hinako is as near as 50 to 80 cm, and it would eat her face. The constants tell them
   // apart: "vDifScl" is in all of "pbb*_gb" and "vDiffSrc" in all of "objectgrasspbs_ngb", neither is in any character shader ("*_dsgb").
   // D3890EDC is "objectgrasspbs_gb". "objectriver_gb" is left out, its draws are replaced.
   inline bool IsStageGBuffer(uint32_t shader_hash, const std::byte* shader_object, size_t shader_object_size)
   {
      const std::string_view object(reinterpret_cast<const char*>(shader_object), shader_object_size);
      return shader_hash == 0xD3890EDCu || object.find(std::string_view("vDifScl\0", 8)) != object.npos || object.find(std::string_view("vDiffSrc\0", 9)) != object.npos;
   }

   // "CharacterPatches::InjectGBufferNearFade" for the shaders of the game. It needs two things from here:
   //  - None of the 4-MRT shaders declares SV_Position in its code (it is only in the input signature, as v0), and without the
   //    declaration nothing is injected. It is added here. The caller has to mark v0 as read in the signature too.
   //  - Its distance is in cm, from 1 / v0.w. The near plane of the field camera is at 50 cm (10 cm in some other views), so a sphere in cm
   //    is either never visible or too large. 1 - v0.z is near / view depth (far is much larger than near), so with that in place of v0.w
   //    the distance comes out in units of the near plane of the very camera that draws, also in the first frame after a cut.
   inline CharacterPatches::Tokens InjectNearLensFade(const uint32_t* tokens, size_t count)
   {
      using namespace CharacterPatches;
      std::vector<Instruction> code;
      if (!Parse(tokens, count, code)) return {};
      size_t insert = SIZE_MAX;
      bool declared = false;
      for (const Instruction& i : code)
      {
         const uint32_t* const t = tokens + i.start;
         const bool is_input = i.opcode >= op_dcl_input && i.opcode <= op_dcl_input_ps_siv;
         if (is_input && i.length >= 3 && t[2] == 0u)
         {
            if (i.opcode != op_dcl_input_ps_siv || i.length != 4 || t[3] != 1u) return {}; // v0 is something else
            declared = true;
         }
         if (insert == SIZE_MAX && (is_input || i.opcode == op_dcl_output)) insert = i.start;
      }
      if (insert == SIZE_MAX) return {};
      Tokens source(tokens, tokens + count);
      if (!declared)
         source = Apply(tokens, count, { Edit{ insert, 0, { 0x04002064u, 0x001010F2u, 0u, 1u } } }); // dcl_input_ps_siv linear noperspective v0.xyzw, position
      Tokens out = InjectGBufferNearFade(source.data(), source.size(), gbuf_fade_cb_slot);
      if (out.empty() || !Parse(out.data(), out.size(), (code.clear(), code))) return {};
      // max rN.z, v0.w, 1e-6 -> add rN.z, -v0.z, 1.000001
      const Tokens from_w = ReadOne(input, 0, 3), epsilon = Number(1e-6f);
      for (const Instruction& i : code)
      {
         const uint32_t* const t = out.data() + i.start;
         if (i.opcode != op_max || i.length != 7 || !std::equal(from_w.begin(), from_w.end(), t + 3) || !std::equal(epsilon.begin(), epsilon.end(), t + 5)) continue;
         Tokens added;
         Add(added, op_add, { Write(temp, t[2], mask_z), ReadOneNegate(input, 0, 2), Number(1.000001f) });
         return Apply(out.data(), out.size(), { Edit{ i.start, i.length, std::move(added) } });
      }
      return {}; // The injected code has changed: no fade rather than one with the wrong distance
   }

   // Called for every pixel shader on creation (PatchShaderBytecodeSync). Upgrades all forward shadow readers
   // (frosted glass, stage camera-fade props 0xB796D725, blouses 0x76FAB128, reflector cloth 0x8706CDC6, hair, etc.)
   // to read our 4096 sheet and (for stage fade props) apply mrlr's vAmbSpcScl + per-pixel Camera Fade-Sphere,
   // and injects the near-lens fade sphere into the 4-MRT GBuffer shaders of the stage (cb7).
   // Returns false for a shader that isn't redirected
   inline bool RedirectShader(uint32_t shader_hash, const std::byte* code, size_t size, const std::byte* shader_object, size_t shader_object_size)
   {
      uint32_t vsmof = 0, scsmd = 0, scsm2d = 0;
      uint8_t first_slot = 2, cascade_count = 4;
      int vamb_param_reg = -1, veye_reg = -1, atcolor_reg = -1;
      if (!ReflectForwardShadow(shader_object, shader_object_size, vsmof, scsmd, scsm2d, first_slot, cascade_count, &vamb_param_reg, &veye_reg, &atcolor_reg))
      {
         if (!IsStageGBuffer(shader_hash, shader_object, shader_object_size)) return false;
         const CharacterPatches::Tokens gbuf_patched = InjectNearLensFade(reinterpret_cast<const uint32_t*>(code), size / sizeof(uint32_t));
         if (gbuf_patched.empty()) return false;
         std::vector<uint8_t> gbuf_container = Patch::BuildPatchedContainer(shader_object, shader_object_size, size_t(code - shader_object), gbuf_patched.data(), gbuf_patched.size() * sizeof(uint32_t));
         if (gbuf_container.empty()) return false;
         if (!PatchIsgnSvPositionMask(gbuf_container, 0x0Fu)) return false;
         const std::unique_lock lock(gbuf_fade_code_mutex);
         if (gbuf_fade_patched_code.emplace(shader_hash, std::move(gbuf_container)).second)
            gbuf_fade_patched++;
         return false;
      }
      bool fade_patched = false;
      CharacterPatches::Tokens patched = CharacterPatches::RedirectForwardShadows(reinterpret_cast<const uint32_t*>(code), size / sizeof(uint32_t), vsmof, scsmd, scsm2d, forward_cb_slot, vamb_param_reg, veye_reg, atcolor_reg, &fade_patched);
      const int transmit_slot = FindTexture(shader_object, shader_object_size, "sSSSTransmitMap");
      if (transmit_slot >= 0 && !patched.empty()) patched = RedirectTransmit(patched, uint32_t(transmit_slot));
      if (patched.empty()) return false;
      // Forward character shaders (blouses 0x76FAB128, Reflector outfits 0x8706CDC6, trim, sheer, accessories, hair):
      // chain character-only dilated RTGI/ambient blending (t22/t23 + cb6[19..20]) and toggleable rim taming (cb6[20].w).
      bool has_chara_gi = false, is_hair = false, has_rim_tame = false;
      CharacterPatches::RdefInfo rdef;
      if (CharacterPatches::ParseRdef(shader_object, shader_object_size, rdef) &&
          (rdef.ramp_index_reg >= 0 || rdef.rm_index_reg >= 0 || rdef.has_hair_highlight))
      {
         is_hair = rdef.has_hair_highlight;
         if (rdef.amb_lit_reg >= 0 && rdef.amb_dif_slot >= 0)
         {
            CharacterPatches::Tokens with_gi = CharacterPatches::InjectForwardCharaGI(patched.data(), patched.size(), rdef.amb_lit_reg, rdef.amb_dif_slot, forward_cb_slot, chara_gi_tex_slot, chara_dir_tex_slot);
            if (!with_gi.empty()) { patched = std::move(with_gi); has_chara_gi = true; }
         }
         if (rdef.alr_reg >= 0 || (rdef.ramp_rim_reg >= 0 && rdef.ramp_rim_thres_reg >= 0))
         {
            CharacterPatches::Tokens with_rim = CharacterPatches::TameAlrAndRampRim(patched.data(), patched.size(), rdef.alr_reg, rdef.ramp_rim_reg, rdef.ramp_rim_thres_reg, rdef.ramp_rim_thres_comp, forward_cb_slot, 20u, 3u);
            if (!with_rim.empty()) { patched = std::move(with_rim); has_rim_tame = true; }
         }
         if (rdef.crim_reg >= 0)
         {
            CharacterPatches::Tokens with_crim = CharacterPatches::TameBacklitRim(patched.data(), patched.size(), rdef.crim_reg, forward_cb_slot, 20u, 3u);
            if (!with_crim.empty()) { patched = std::move(with_crim); has_rim_tame = true; }
         }
         if (is_hair && rdef.vamb_param_reg >= 0 && rdef.vamb_spc_wgt_reg >= 0 && rdef.vamb_spc_scl_reg >= 0)
         {
            CharacterPatches::Tokens with_hair = CharacterPatches::RefineHairSpecular(patched.data(), patched.size(), rdef.vamb_param_reg, rdef.vamb_spc_wgt_reg, rdef.vamb_spc_scl_reg, forward_cb_slot, 20u, 3u);
            if (!with_hair.empty()) { patched = std::move(with_hair); has_rim_tame = true; }
         }
      }
      std::vector<uint8_t> container = Patch::BuildPatchedContainer(shader_object, shader_object_size, size_t(code - shader_object), patched.data(), patched.size() * sizeof(uint32_t));
      if (container.empty()) return false;
      uint32_t other_slots = GetTextureSlots(reinterpret_cast<const uint32_t*>(code), size / sizeof(uint32_t)) & ~(((1u << cascade_count) - 1u) << first_slot);
      if (transmit_slot >= 0) other_slots &= ~(1u << transmit_slot);
      const std::unique_lock lock(forward_code_mutex);
      if (forward_patched_code.emplace(shader_hash, ForwardShaderInfo{ first_slot, cascade_count, vamb_param_reg >= 0, fade_patched, has_chara_gi, is_hair, has_rim_tame, int8_t(transmit_slot), other_slots, std::move(container) }).second)
      {
         forward_patched++;
         if (fade_patched) fade_sphere_patched++;
      }
      return true;
   }

   inline void OnShader(uint32_t shader_hash, const std::byte* code, size_t size, const std::byte* shader_object, size_t shader_object_size)
   {
      if (shader_hash == mask_hash || !code || !shader_object || size % sizeof(uint32_t) != 0) return;
      if (RedirectShader(shader_hash, code, size, shader_object, shader_object_size)) return;
      if (ReadsShadowMaps(shader_object, shader_object_size))
      {
         if (unredirected_readers++ == 0) reshade::log::message(reshade::log::level::warning, std::format("Blue Reflection: shader 0x{:08X} reads the game's own shadow maps", shader_hash).c_str());
         return;
      }
      if (const uint32_t slots = GetTextureSlots(reinterpret_cast<const uint32_t*>(code), size / sizeof(uint32_t)))
      {
         const std::unique_lock lock(texture_slots_mutex);
         texture_slots.emplace(shader_hash, slots);
      }
   }

   // Called on mrlr (0x04C34C60): captures vAmbSpcScl (cb0[90]) for stage camera-fade props and mV2W[2].y camera pitch for adaptive DoF.
   inline void CaptureMrlr(ID3D11DeviceContext* context, DeviceState& state)
   {
      com_ptr<ID3D11Buffer> cb;
      context->PSGetConstantBuffers(0, 1, &cb);
      if (!cb) return;
      float buf[94 * 4];
      if (!ConstantWatch::Get(cb.get(), sizeof(buf), buf)) return;
      // cb0[90] = vAmbSpcScl (floats 360..363), cb0[83] = mV2W row 2 (float 333 = mV2W[2].y)
      bool valid_scl = true;
      for (int i = 0; i < 3; i++)
         if (!std::isfinite(buf[90 * 4 + i]) || buf[90 * 4 + i] < 0.f || buf[90 * 4 + i] > 16.f) valid_scl = false;
      if (valid_scl)
      {
         state.amb_spc_scl[0] = buf[90 * 4 + 0];
         state.amb_spc_scl[1] = buf[90 * 4 + 1];
         state.amb_spc_scl[2] = buf[90 * 4 + 2];
         state.amb_spc_scl[3] = 1.f;
      }
      const float py = buf[83 * 4 + 1];
      if (std::isfinite(py) && std::fabs(py) <= 1.05f)
      {
         state.camera_pitch_down = py;
         state.has_camera_pitch = true;
      }
   }

   inline bool IsCaster(uint32_t shader_hash)
   {
      return shader_hash == 0xC5461D91 || shader_hash == 0xFB3FCAAC || shader_hash == 0xE808D806 || shader_hash == 0x4EDC2D42 || shader_hash == 0xB025DB86; // The last one is for terrain, in none of the saved frames
   }

   inline void CopyConstants(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState::Map& map)
   {
      com_ptr<ID3D11Buffer> source;
      context->PSGetConstantBuffers(0, 1, &source);
      D3D11_BUFFER_DESC desc = {};
      if (source) source->GetDesc(&desc);
      if (!source || map.constants_size != desc.ByteWidth)
      {
         map.constants = nullptr;
         map.constants_size = 0;
         if (!source) return;
         const CD3D11_BUFFER_DESC copy_desc(desc.ByteWidth, D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(device->CreateBuffer(&copy_desc, nullptr, &map.constants))) return;
         map.constants_size = desc.ByteWidth;
      }
      context->CopyResource(map.constants.get(), source.get());
   }

   inline bool CreateSheet(ID3D11Device* device, DeviceState& state, DeviceState::Map& map, bool wide)
   {
      wide |= map.wide;
      const bool legacy = state.need_legacy_shadow_copy;
      const UINT near_left = legacy ? game_left + game_size_max : game_left, width = wide ? near_left + sharp_size : near_left;
      com_ptr<ID3D11DepthStencilView>& depth = state.sheet_depth[legacy][wide];
      if (!depth)
      {
         com_ptr<ID3D11Texture2D> texture;
         const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_D32_FLOAT, width, sharp_size, 1, 1, D3D11_BIND_DEPTH_STENCIL);
         if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture)) || FAILED(device->CreateDepthStencilView(texture.get(), nullptr, &depth))) return false;
      }
      if (map.sheet_srv && map.wide == wide && map.legacy == legacy) return true;
      com_ptr<ID3D11Texture2D> texture;
      const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R32_FLOAT, width, sharp_size, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
      map.sheet_rtv = nullptr;
      map.sheet_srv = nullptr;
      map.wide = wide;
      map.legacy = legacy;
      map.width = width;
      map.near_left = near_left;
      return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &texture)) && SUCCEEDED(device->CreateRenderTargetView(texture.get(), nullptr, &map.sheet_rtv)) && SUCCEEDED(device->CreateShaderResourceView(texture.get(), nullptr, &map.sheet_srv));
   }

   inline D3D11_VIEWPORT ToD3D(const ShadowWindow::Viewport& window, const D3D11_VIEWPORT& depth_range)
   {
      return { float(window.left), float(window.top), float(window.width), float(window.height), depth_range.MinDepth, depth_range.MaxDepth };
   }

   // Puts the finished map where the game expects it, if anything needs it there. Before anything else draws, whatever it is
   inline void Close(ID3D11DeviceContext* context, DeviceState& state)
   {
      if (!state.open) return;
      DeviceState::Map& map = *state.open;
      state.open = nullptr;
      com_ptr<ID3D11RenderTargetView> bound;
      context->OMGetRenderTargets(1, &bound, nullptr);
      if (bound == map.sheet_rtv)
      {
         ID3D11RenderTargetView* const target = state.open_rtv.get();
         context->OMSetRenderTargets(1, &target, state.open_dsv.get());
      }
      if (!map.skipped)
      {
         com_ptr<ID3D11Resource> sheet;
         map.sheet_rtv->GetResource(&sheet);
         const D3D11_BOX box = { game_left, 0, 0, game_left + map.size, map.size, 1 };
         context->CopySubresourceRegion(map.texture.get(), 0, 0, 0, 0, sheet.get(), 0, &box);
      }
      state.open_rtv = nullptr;
      state.open_dsv = nullptr;
   }

   // At the start of every draw and dispatch of the game
   inline void OnDraw(ID3D11DeviceContext* context, DeviceState& state, uint32_t shader_hash, bool compute)
   {
      const bool caster = !compute && IsCaster(shader_hash);
      if (state.open && !caster) Close(context, state);
      if (state.frame % 32 == 0 && state.active && !state.need_legacy_shadow_copy && !state.legacy_latched && !compute && !caster && shader_hash != mask_hash) FindHiddenReader(context, state, shader_hash);
   }

   // Around every draw into a shadow map: draws the same caster into our own maps. If the game's is needed too it leaves everything ready for that. If not, "replaced" is true.
   // Then the draw is finished, and the caller has to skip the game's. Drawing it anyway changes nothing: it is the last one of ours once more
   struct CasterScope
   {
      CasterScope(ID3D11Device* device, ID3D11DeviceContext* new_context, DeviceState& state, uint32_t shader_hash, uint32_t vs_hash, std::function<void()>* original_draw)
      {
         if (!IsCaster(shader_hash)) return;
         com_array<ID3D11RenderTargetView, 2> rtvs;
         com_ptr<ID3D11DepthStencilView> dsv;
         new_context->OMGetRenderTargets(2, &rtvs[0], &dsv);
         DeviceState::Map* map = state.open;
         bool first = false, bind = false;
         if (!map || rtvs[0] != map->sheet_rtv) // The game changed the target
         {
            com_ptr<ID3D11Resource> resource;
            if (rtvs[0]) rtvs[0]->GetResource(&resource);
            bind = true;
            if (!map || resource != map->texture || rtvs[1])
            {
               Close(new_context, state);
               if (!rtvs[0] || rtvs[1]) return;
               map = &state.maps[resource.get()];
               first = map->last_frame != state.frame;
               if (first) Start(device, new_context, state, *map, resource.get(), shader_hash);
            }
         }
         if (!map->moved) return;
         viewport_count = UINT(std::size(viewports));
         new_context->RSGetViewports(&viewport_count, viewports);
         if (viewport_count == 0 || viewport_count > std::size(viewports)) return;
         context = new_context;
         context->RSGetState(&raster);
         scissor_count = UINT(std::size(scissors));
         context->RSGetScissorRects(&scissor_count, scissors);
         caster_draws++;

         const D3D11_VIEWPORT& game = viewports[0];
         const float size = float(map->size);
         if (first && dsv && map->size <= game_size_max && game.TopLeftX == 0.f && game.TopLeftY == 0.f && game.Width == size && game.Height == size) Open(device, state, *map, rtvs[0].get(), dsv.get());
         D3D11_VIEWPORT moved[std::size(viewports)];
         for (UINT i = 0; i < viewport_count; i++)
         {
            moved[i] = viewports[i];
            moved[i].TopLeftX += 1.f;
            moved[i].TopLeftY += 1.f;
         }
         if (!first && !state.open && state.depth_owner == map && map->sharp_frame == state.frame) // Something else was drawn in between. In none of the saved frames
         {
            state.open = map;
            state.open_rtv = rtvs[0];
            state.open_dsv = dsv;
         }
         if (state.open != map) // Only the game's map, lined up
         {
            if (!map->skipped) map->sharp_frame = map->near_frame = 0;
            else LatchLegacy(state, "one was drawn in several parts", shader_hash); // The sheet stays without this caster in this frame, the game's map is without all others
            context->RSSetViewports(viewport_count, moved);
            return;
         }

         const bool double_sided_char = IsSkinnedCasterVS(vs_hash);
         ID3D11RasterizerState* const with_scissors = WithScissors(device, state, false);
         ID3D11RasterizerState* const our_raster = double_sided_char ? WithScissors(device, state, true) : with_scissors;
         if (our_raster != raster.get())
         {
            context->RSSetState(our_raster);
            changed_raster = true;
         }
         if (bind)
         {
            ID3D11RenderTargetView* const target = map->sheet_rtv.get();
            context->OMSetRenderTargets(1, &target, state.sheet_depth[map->legacy][map->wide].get());
         }
         if (first) Place(*map, state, true);
         Draw(map->window.viewport, 0, original_draw);
         if (map->near_frame == state.frame) Draw(map->near_window, map->near_left, original_draw);
         if (map->skipped)
         {
            replaced = true;
            skipped_game_draws++;
            return;
         }

         // The game's own, which the caller draws (keep original culling for exact game-map parity)
         if (our_raster != with_scissors)
         {
            context->RSSetState(with_scissors);
            changed_raster = (with_scissors != raster.get());
         }
         for (UINT i = 0; i < viewport_count; i++) moved[i].TopLeftX += float(game_left);
         context->RSSetViewports(viewport_count, moved);
         D3D11_RECT area = { LONG(game_left), 0, LONG(game_left + map->size), LONG(map->size) };
         if (with_scissors == raster.get() && scissor_count > 0) area = { area.left + (std::max)(scissors[0].left, 0L), (std::max)(scissors[0].top, 0L), (std::min)(area.left + scissors[0].right, area.right), (std::min)(scissors[0].bottom, area.bottom) };
         context->RSSetScissorRects(1, &area);
      }
      ~CasterScope()
      {
         if (!context) return;
         context->RSSetViewports(viewport_count, viewports);
         context->RSSetScissorRects(scissor_count, scissors);
         if (changed_raster) context->RSSetState(raster.get());
      }
      CasterScope(const CasterScope&) = delete;

      ID3D11DeviceContext* context = nullptr; // Null if the draw doesn't change
      bool replaced = false;
      bool changed_raster = false;

   private:
      // First draw of this frame into this map
      static void Start(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state, DeviceState::Map& map, ID3D11Resource* resource, uint32_t shader_hash)
      {
         com_ptr<ID3D11Texture2D> texture;
         D3D11_TEXTURE2D_DESC desc = {};
         if (SUCCEEDED(resource->QueryInterface(&texture))) texture->GetDesc(&desc);
         map.texture = resource;
         map.last_frame = map.last_used = state.frame;
         map.skipped = false;
         if (map.watch < 0) WatchMap(state, map, resource);
         else if (!watches[map.watch].cleared.load(std::memory_order_relaxed)) state.legacy_until = state.frame + 600;
         if (map.watch >= 0) watches[map.watch].cleared.store(false, std::memory_order_relaxed);
         map.size = desc.Width;
         map.moved = state.active && desc.Width == desc.Height && (desc.Format == DXGI_FORMAT_R32_FLOAT || desc.Format == DXGI_FORMAT_R32_TYPELESS);
         map.bias_register = shader_hash == 0xFB3FCAAC ? 1 : 0;
         map.sharp_frame = map.near_frame = 0;
         if (map.moved) CopyConstants(device, context, map);
      }

      static void WatchMap(DeviceState& state, DeviceState::Map& map, ID3D11Resource* resource)
      {
         int slot = -1;
         for (int i = 0; i < watch_count && slot < 0; i++)
         {
            if (!watches[i].resource.load(std::memory_order_relaxed)) slot = i;
         }
         if (slot < 0) // The one that wasn't used for the longest time. Its sheet goes with it, see "ResetFrameOnRecordThread"
         {
            DeviceState::Map* oldest = nullptr;
            for (auto& entry : state.maps)
            {
               if (entry.second.watch >= 0 && entry.second.last_used + 600 < state.frame && (!oldest || entry.second.last_used < oldest->last_used)) oldest = &entry.second;
            }
            if (oldest) slot = std::exchange(oldest->watch, -1);
         }
         if (slot < 0)
         {
            state.legacy_until = state.frame + 600;
            return;
         }
         map.watch = slot;
         watches[slot].cleared.store(false, std::memory_order_relaxed);
         watches[slot].resource.store(resource, std::memory_order_relaxed);
      }

      void Open(ID3D11Device* device, DeviceState& state, DeviceState::Map& map, ID3D11RenderTargetView* rtv, ID3D11DepthStencilView* dsv)
      {
         const ShadowWindow::View* const view = (state.view_frame + 1 == state.frame) ? &state.view : nullptr;
         if (!CreateSheet(device, state, map, close_up && map.is_first && ShadowWindow::Zoom(map.window, map.near_zoom, view) > 1)) return;
         constexpr FLOAT empty[4] = { 1.f, 1.f, 1.f, 1.f };
         context->ClearRenderTargetView(map.sheet_rtv.get(), empty);
         context->ClearDepthStencilView(state.sheet_depth[map.legacy][map.wide].get(), D3D11_CLEAR_DEPTH, 1.f, 0);
         map.sharp_frame = state.frame;
         map.skipped = !state.need_legacy_shadow_copy;
         state.open = state.depth_owner = &map;
         state.open_rtv = rtv;
         state.open_dsv = dsv;
      }

      // Decides where the map lies in the sheet (called once per map pass on first == true so mid-pass casters never shift the viewport)
      void Place(DeviceState::Map& map, DeviceState& state, bool first)
      {
         com_ptr<ID3D11Buffer> constants;
         context->VSGetConstantBuffers(0, 1, &constants);
         float matrix[16];
         ShadowWindow::Projection caster;
         const bool known = ConstantWatch::Get(constants.get(), sizeof(matrix), matrix) && ShadowWindow::Read(matrix, true, caster);
         ShadowWindow::OnCaster(map.window, known ? &caster : nullptr, first, sharp_size);
         if (first && map.is_first)
            diag_c0_texel.store(float((std::max)(map.window.texel[0], map.window.texel[1])), std::memory_order_relaxed);
         // The camera is the one of the last frame: whatever it shows more of by now still has the whole map
         if (first && known && map.wide && close_up && map.is_first && map.window.has_last && state.view_frame + 1 == state.frame && (map.near_zoom = ShadowWindow::Zoom(map.window, map.near_zoom, &state.view)) > 1)
         {
            map.near_window = ShadowWindow::Enlarge(map.window, state.view, map.near_zoom, sharp_size, double(state.focus_dist));
            map.near_frame = state.frame;
            diag_near_zoom.store(map.near_zoom, std::memory_order_relaxed);
            diag_focus_dist.store(state.focus_dist, std::memory_order_relaxed);
         }
         else if (first && map.is_first)
         {
            diag_near_zoom.store(1, std::memory_order_relaxed);
            diag_focus_dist.store(0.f, std::memory_order_relaxed);
         }
      }

      ID3D11RasterizerState* WithScissors(ID3D11Device* device, DeviceState& state, bool cull_none)
      {
         const int idx = cull_none ? 1 : 0;
         if (raster.get() == state.last_scissor_key[idx] && state.last_scissor_val[idx])
            return state.last_scissor_val[idx];
         auto& table = cull_none ? state.scissor_cull_none_states : state.scissor_states;
         const auto [entry, added] = table.try_emplace(raster.get());
         if (added)
         {
            D3D11_RASTERIZER_DESC desc = CD3D11_RASTERIZER_DESC(CD3D11_DEFAULT());
            if (raster) raster->GetDesc(&desc);
            entry->second.first = raster;
            if (raster && desc.ScissorEnable && (!cull_none || desc.CullMode == D3D11_CULL_NONE)) entry->second.second = raster;
            else
            {
               desc.ScissorEnable = TRUE;
               if (cull_none) desc.CullMode = D3D11_CULL_NONE;
               device->CreateRasterizerState(&desc, &entry->second.second);
            }
         }
         ID3D11RasterizerState* const out = entry->second.second.get();
         state.last_scissor_key[idx] = raster.get();
         state.last_scissor_val[idx] = out;
         return out;
      }

      void Draw(const ShadowWindow::Viewport& window, UINT left, std::function<void()>* original_draw)
      {
         D3D11_VIEWPORT viewport = ToD3D(window, viewports[0]);
         viewport.TopLeftX += float(left);
         const D3D11_RECT area = { LONG(left), 0, LONG(left + sharp_size), LONG(sharp_size) };
         context->RSSetViewports(1, &viewport);
         context->RSSetScissorRects(1, &area);
         (*original_draw)();
      }

      D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
      D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
      UINT viewport_count = 0, scissor_count = 0;
      com_ptr<ID3D11RasterizerState> raster;
   };

   // Views of a depth buffer with stencil, whatever the game made itself. Null if that isn't possible
   inline DeviceState::DepthViews* GetDepthViews(ID3D11Device* device, DeviceState& state, ID3D11Resource* resource)
   {
      const auto [entry, added] = state.depths.try_emplace(resource);
      DeviceState::DepthViews& views = entry->second;
      views.last_frame = state.frame;
      if (added)
      {
         views.texture = resource;
         com_ptr<ID3D11Texture2D> texture;
         D3D11_TEXTURE2D_DESC desc = {};
         if (SUCCEEDED(resource->QueryInterface(&texture))) texture->GetDesc(&desc);
         const bool wide = desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS;
         if ((wide || desc.Format == DXGI_FORMAT_R24G8_TYPELESS) && desc.SampleDesc.Count == 1 && desc.ArraySize == 1 && (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0)
         {
            const CD3D11_SHADER_RESOURCE_VIEW_DESC stencil(D3D11_SRV_DIMENSION_TEXTURE2D, wide ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : DXGI_FORMAT_X24_TYPELESS_G8_UINT, 0, 1);
            device->CreateShaderResourceView(resource, &stencil, &views.stencil);
            if ((desc.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0)
            {
               const CD3D11_DEPTH_STENCIL_VIEW_DESC read_only(D3D11_DSV_DIMENSION_TEXTURE2D, wide ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D24_UNORM_S8_UINT, 0, 0, 0, D3D11_DSV_READ_ONLY_DEPTH | D3D11_DSV_READ_ONLY_STENCIL);
               device->CreateDepthStencilView(resource, &read_only, &views.read_only);
            }
         }
      }
      return views.stencil ? &views : nullptr;
   }

   inline bool CreateStates(ID3D11Device* device, DeviceState& state)
   {
      if (state.settings) return true;
      CD3D11_BLEND_DESC blend{ CD3D11_DEFAULT() };
      state.only_alpha = state.no_alpha = nullptr;
      blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALPHA;
      if (FAILED(device->CreateBlendState(&blend, &state.only_alpha))) return false;
      blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL & ~D3D11_COLOR_WRITE_ENABLE_ALPHA;
      if (FAILED(device->CreateBlendState(&blend, &state.no_alpha))) return false;
      const CD3D11_BUFFER_DESC settings(sizeof(Settings), D3D11_BIND_CONSTANT_BUFFER);
      return SUCCEEDED(device->CreateBuffer(&settings, nullptr, &state.settings));
   }

   inline void CaptureVolumetricShadows(ID3D11DeviceContext* context, DeviceState& state, bool use_sharp_sheets)
   {
      if (!context || (state.vol_shadow.valid && state.vol_shadow.frame == state.frame)) return;
      com_ptr<ID3D11ShaderResourceView> srvs[map_count];
      context->PSGetShaderResources(0, map_count, &srvs[0]);
      com_ptr<ID3D11Buffer> mask_constants;
      context->PSGetConstantBuffers(0, 1, &mask_constants);
      float matrices[1232 / sizeof(float)];
      if (!mask_constants || !ConstantWatch::Get(mask_constants.get(), sizeof(matrices), matrices)) return;

      DeviceState::VolumetricShadowData out = {};
      out.frame = state.frame;
      for (UINT i = 0; i < map_count; i++)
      {
         if (!srvs[i]) return;
         com_ptr<ID3D11Resource> resource;
         srvs[i]->GetResource(&resource);
         com_ptr<ID3D11Texture2D> texture;
         if (!resource || FAILED(resource->QueryInterface(&texture))) return;
         D3D11_TEXTURE2D_DESC desc = {};
         texture->GetDesc(&desc);
         if (desc.Width == 0) return;

         std::memcpy(out.mW2S[i], matrices + 4 + i * 16, 16 * sizeof(float));
         out.maps[i] = srvs[i];
         out.map_size[i] = out.window[i][0] = out.window[i][1] = float(desc.Width);
         out.texture_scale[i][0] = out.texture_scale[i][1] = 1.f / float(desc.Width);

         const auto entry = state.maps.find(resource.get());
         DeviceState::Map* const map = entry != state.maps.end() ? &entry->second : nullptr;
         if (map)
         {
            out.window[i][2] = out.window[i][3] = map->moved ? 1.f : 0.f;
            if (use_sharp_sheets && IsSharp(state, *map))
            {
               const ShadowWindow::Viewport& window = map->window.viewport;
               out.maps[i] = map->sheet_srv;
               out.map_size[i] = float(sharp_size);
               out.texture_scale[i][0] = 1.f / float(map->width);
               out.texture_scale[i][1] = 1.f / float(sharp_size);
               out.window[i][0] = float(window.width);
               out.window[i][1] = float(window.height);
               out.window[i][2] = float(window.left);
               out.window[i][3] = float(window.top);
            }
         }
      }
      out.valid = true;
      state.vol_shadow = std::move(out);
   }

   // The shadow mask pass: our shadows into alpha, then the game's own pass without alpha. In this order, because the game's might change the stencil that limits both.
   // Returns false without drawing anything if one of the conditions isn't met, then the game's mask stays (with its maps lined up)
   inline bool DrawMask(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state, std::function<void()>* original_draw, float jitter_x = 0.f, float jitter_y = 0.f)
   {
      const uint64_t legacy_until = std::exchange(state.legacy_until, state.frame + 600); // Unless this gets to the end. The game's own mask needs the game's maps
      CaptureVolumetricShadows(context, state, state.active);
      if (!original_draw || !state.active || !CreateStates(device, state)) return false;
      const com_ptr<ID3D11PixelShader> ours = FindPixelShader(device_data, CompileTimeStringHash("BR Shadow Mask"));
      if (!ours) return false;
      com_ptr<ID3D11RenderTargetView> rtvs[2];
      com_ptr<ID3D11DepthStencilView> dsv;
      context->OMGetRenderTargets(2, &rtvs[0], &dsv);
      if (!rtvs[0] || rtvs[1]) return false;
      com_ptr<ID3D11BlendState> blend;
      FLOAT factor[4];
      UINT sample_mask;
      context->OMGetBlendState(&blend, factor, &sample_mask);
      if (blend)
      {
         D3D11_BLEND_DESC desc;
         blend->GetDesc(&desc);
         if (desc.RenderTarget[0].BlendEnable || desc.RenderTarget[0].RenderTargetWriteMask != D3D11_COLOR_WRITE_ENABLE_ALL) return false;
      }

      com_ptr<ID3D11ShaderResourceView> srvs[near_slot + 1];
      context->PSGetShaderResources(0, near_slot + 1, &srvs[0]);
      com_ptr<ID3D11Buffer> mask_constants;
      context->PSGetConstantBuffers(0, 1, &mask_constants);
      float matrices[1232 / sizeof(float)]; // All that the pass has. See the shader: "mW2S" after another vector, "mV2W" and "mP2W" at the end
      const bool has_matrices = ConstantWatch::Get(mask_constants.get(), sizeof(matrices), matrices);
      if (has_matrices)
      {
         if (ShadowWindow::ReadView(matrices + 276, matrices + 292, state.view)) state.view_frame = state.frame;
         const float py = matrices[276 + 8 + 1]; // mV2W[2].y
         if (std::isfinite(py) && std::fabs(py) <= 1.05f)
         {
            state.camera_pitch_down = py;
            state.has_camera_pitch = true;
         }
      }
      Settings settings = {};
      settings.distance_blur = distance_blur ? 1.f : 0.f;
      settings.softness = softness;
      settings.jitter[0] = jitter_x;
      settings.jitter[1] = jitter_y;
      ID3D11Buffer* buffers[map_count + 1] = {};
      ID3D11ShaderResourceView* maps[map_count] = {};
      ID3D11ShaderResourceView* near_map = nullptr;
      for (UINT i = 0; i < map_count; i++)
      {
         if (!srvs[i]) return false;
         com_ptr<ID3D11Resource> resource;
         srvs[i]->GetResource(&resource);
         com_ptr<ID3D11Texture2D> texture;
         if (FAILED(resource->QueryInterface(&texture))) return false;
         D3D11_TEXTURE2D_DESC desc;
         texture->GetDesc(&desc);
         const auto entry = state.maps.find(resource.get());
         DeviceState::Map* const map = entry != state.maps.end() ? &entry->second : nullptr; // Null if nothing was drawn into it for a long time
         state.last_mask_maps[i] = resource.get();
         maps[i] = srvs[i].get();
         settings.map_size[i] = settings.window[i][0] = settings.window[i][1] = float(desc.Width);
         settings.texture_scale[i][0] = settings.texture_scale[i][1] = 1.f / desc.Width;
         if (!map) continue;
         settings.window[i][2] = settings.window[i][3] = map->moved ? 1.f : 0.f;
         settings.bias_register[i] = map->bias_register;
         buffers[i] = map->constants.get();
         ShadowWindow::Projection world;
         const bool has_world = has_matrices && ShadowWindow::Read(matrices + 4 + i * 16, false, world);
         map->is_first = i == 0;
         if (IsSharp(state, *map))
         {
            const ShadowWindow::Viewport& window = map->window.viewport;
            maps[i] = map->sheet_srv.get();
            settings.map_size[i] = float(sharp_size);
            settings.texture_scale[i][0] = 1.f / map->width;
            settings.texture_scale[i][1] = 1.f / sharp_size;
            settings.window[i][0] = float(window.width);
            settings.window[i][1] = float(window.height);
            settings.window[i][2] = float(window.left);
            settings.window[i][3] = float(window.top);
            (has_world && ShadowWindow::Error(map->window, world) < 0.05 ? sharp_maps : loose_maps)++;
            if (i == 0 && map->near_frame == map->sharp_frame)
            {
               near_map = map->sheet_srv.get();
               std::memcpy(settings.near_texture, settings.texture_scale[i], 2 * sizeof(float));
               settings.near_texture[2] = float(map->near_left);
               const D3D11_VIEWPORT near_viewport = ToD3D(map->near_window, {});
               std::memcpy(settings.near_window, std::array{ near_viewport.Width, near_viewport.Height, near_viewport.TopLeftX, near_viewport.TopLeftY }.data(), sizeof(settings.near_window));
               near_maps++;
            }
         }
         else if (map->last_frame == state.frame) game_maps++;
         if (has_world) ShadowWindow::OnUsed(map->window, world);
      }
      if (!srvs[depth_slot]) return false;

      // The stencil says what is a character. The depth buffer that is bound has it, or else the one that the pass reads
      com_ptr<ID3D11Resource> depth_resource;
      if (dsv) dsv->GetResource(&depth_resource);
      else srvs[depth_slot]->GetResource(&depth_resource);
      const DeviceState::DepthViews* const views = GetDepthViews(device, state, depth_resource.get());
      if (!views || (dsv && !views->read_only)) return false;
      com_ptr<ID3D11DepthStencilState> depth;
      UINT stencil_ref;
      context->OMGetDepthStencilState(&depth, &stencil_ref);
      const auto [read_only, added] = state.depth_states.try_emplace(depth.get());
      if (added)
      {
         D3D11_DEPTH_STENCIL_DESC desc = CD3D11_DEPTH_STENCIL_DESC(CD3D11_DEFAULT());
         if (depth) depth->GetDesc(&desc);
         desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
         desc.StencilWriteMask = 0;
         read_only->second.first = depth;
         device->CreateDepthStencilState(&desc, &read_only->second.second);
      }
      if (!read_only->second.second) return false;

      context->UpdateSubresource(state.settings.get(), 0, nullptr, &settings, 0, 0);
      buffers[map_count] = state.settings.get();
      com_ptr<ID3D11Buffer> original_buffers[map_count + 1];
      context->PSGetConstantBuffers(caster_constants_slot, map_count + 1, &original_buffers[0]);
      com_ptr<ID3D11PixelShader> original;
      context->PSGetShader(&original, nullptr, nullptr);

      ID3D11RenderTargetView* const target = rtvs[0].get();
      ID3D11ShaderResourceView* stencil = views->stencil.get();
      context->OMSetRenderTargets(1, &target, dsv ? views->read_only.get() : nullptr);
      context->OMSetDepthStencilState(read_only->second.second.get(), stencil_ref);
      context->OMSetBlendState(state.only_alpha.get(), nullptr, sample_mask);
      context->PSSetShaderResources(stencil_slot, 1, &stencil);
      context->PSSetShaderResources(near_slot, 1, &near_map);
      context->PSSetShaderResources(0, map_count, maps);
      context->PSSetConstantBuffers(caster_constants_slot, map_count + 1, buffers);
      context->PSSetShader(ours.get(), nullptr, 0);
      (*original_draw)();

      const com_ptr<ID3D11PixelShader> ambient = FindPixelShader(device_data, CompileTimeStringHash("BR WID Ambient"));
      context->PSSetShader(ambient ? ambient.get() : original.get(), nullptr, 0);
      for (UINT i = 0; i < map_count; i++) maps[i] = srvs[i].get();
      context->PSSetShaderResources(0, map_count, maps);
      for (UINT i = 0; i <= map_count; i++) buffers[i] = original_buffers[i].get();
      context->PSSetConstantBuffers(caster_constants_slot, map_count + 1, buffers);
      stencil = srvs[stencil_slot].get();
      context->PSSetShaderResources(stencil_slot, 1, &stencil);
      near_map = srvs[near_slot].get();
      context->PSSetShaderResources(near_slot, 1, &near_map);
      context->OMSetDepthStencilState(depth.get(), stencil_ref);
      context->OMSetRenderTargets(1, &target, dsv.get());
      context->OMSetBlendState(state.no_alpha.get(), nullptr, sample_mask);
      (*original_draw)();
      if (ambient)
      {
         context->PSSetShader(original.get(), nullptr, 0);
         state.legacy_until = legacy_until;
         state.has_mask = true;
      }
      context->OMSetBlendState(blend.get(), factor, sample_mask);
      return true;
   }

   // Where a position in the game's map (0 to 1) is in the sheet: * xy + zw. The upper end belongs to the last texel of the map, not to whatever is next to it in the sheet
   inline void GetPlace(const DeviceState::Map& map, float place[4])
   {
      const ShadowWindow::Viewport& window = map.window.viewport;
      constexpr double inside = 1. / 256.; // Texels
      place[0] = float((double(window.width) - inside) / map.width);
      place[1] = float((double(window.height) - inside) / sharp_size);
      place[2] = float(double(window.left) / map.width);
      place[3] = float(double(window.top) / sharp_size);
   }

   // Redirects forward shadow-receiving shaders (glass, forward cloth, hair, stage camera-fade props) via cb6.
   // The skin of the deferred pass ("skin_hash") too, by its own constants: so it doesn't matter whether the game's shader draws it or the one of "CharacterShading".
   struct ForwardScope
   {
      ForwardScope(ID3D11Device* device, ID3D11DeviceContext* new_context, DeviceState& state, uint32_t shader_hash, bool skip_shader_swap = false, float cam_dist = 320.f, ID3D11ShaderResourceView* chara_gi_srv = nullptr, ID3D11ShaderResourceView* chara_dir_srv = nullptr, float chara_gi_str = 0.f, float chara_ao_str = 0.f, bool tame_rim = false)
      {
         if (shader_hash == skin_hash)
         {
            if (state.active) RedirectSkin(device, new_context, state);
            return;
         }
         if (!state.active && !camera_fade_sphere && !chara_gi_srv && !tame_rim) return;
         // Per-device record-thread cache avoids taking forward_code_mutex on every draw (0 locks in steady state)
         const auto [cache_it, cache_added] = state.forward_shaders.try_emplace(shader_hash);
         DeviceState::ForwardShaderCache& fc = cache_it->second;
         if (cache_added)
         {
            const std::shared_lock lock(forward_code_mutex);
            const auto it = forward_patched_code.find(shader_hash);
            if (it != forward_patched_code.end())
            {
               fc.known_present = true;
               fc.first_slot = it->second.first_slot;
               fc.cascade_count = it->second.cascade_count;
               fc.has_spc_scl = it->second.has_spc_scl;
               fc.has_chara_gi = it->second.has_chara_gi;
               fc.is_hair = it->second.is_hair;
               fc.has_rim_tame = it->second.has_rim_tame;
               fc.transmit_slot = it->second.transmit_slot;
               device->CreatePixelShader(it->second.code.data(), it->second.code.size(), nullptr, &fc.ps);
            }
         }
         if (!fc.known_present) return;
         const uint8_t first_slot = fc.first_slot;
         const uint8_t cascade_count = fc.cascade_count;
         const bool has_spc_scl = fc.has_spc_scl;
         const bool has_chara_gi = fc.has_chara_gi;
         const bool is_hair = fc.is_hair;
         const bool has_rim_tame = fc.has_rim_tame;
         const int transmit_slot = skip_shader_swap ? -1 : fc.transmit_slot;
         ID3D11PixelShader* const patched_ps = skip_shader_swap ? nullptr : fc.ps.get();
         if (!skip_shader_swap && !patched_ps)
         {
            if (state.active) LatchLegacy(state, "one of our shaders can't be created", shader_hash);
            return;
         }

         com_array<ID3D11ShaderResourceView, map_count> srvs;
         new_context->PSGetShaderResources(first_slot, cascade_count, &srvs[0]);
         ID3D11ShaderResourceView* bound[map_count] = {};
         bool any_sharp = false;
         ForwardSettings fs = {};
         std::memcpy(fs.amb_spc_scl, state.amb_spc_scl, sizeof(fs.amb_spc_scl));
         // "fade_sphere" stays 0, which leaves the opacity to the game. The sphere made everything outside of it opaque, but this pass
         // neither writes depth nor culls back faces: a tree at half opacity became a solid one with its far side drawn over the near side.
         // It also hid every smooth fade of the game until the opacity reached 0, where the object vanished at once.
         // "CullingFix" keeps objects out of this pass instead, so that "GBufferFadeScope" can cut them out with correct depth.
         (void)cam_dist;
         for (UINT i = 0; i < cascade_count; i++)
         {
            bound[i] = srvs[i].get();
            float sz = 2048.f;
            if (srvs[i])
            {
               com_ptr<ID3D11Resource> res;
               srvs[i]->GetResource(&res);
               const auto it = state.maps.find(res.get());
               if (it != state.maps.end() && IsSharp(state, it->second))
               {
                  const auto& m = it->second;
                  const float sw = float(m.width);
                  const float sh = float(sharp_size);
                  const float ww = float(m.window.viewport.width);
                  const float wh = float(m.window.viewport.height);
                  const float wl = float(m.window.viewport.left);
                  const float wt = float(m.window.viewport.top);
                  // Forward shaders snap to (k + 0.5)/W before multiplying by vSMOf.xy + vSMOf.zw, so wl/sw lands on exact texel centers!
                  fs.vSMOf[i][0] = ww / sw;
                  fs.vSMOf[i][1] = wh / sh;
                  fs.vSMOf[i][2] = wl / sw;
                  fs.vSMOf[i][3] = wt / sh;
                  fs.scSMD[i][0] = 1.f / ww;
                  fs.scSMD[i][1] = 1.f / wh;
                  fs.scSMD[i][2] = ww;
                  fs.scSMD[i][3] = wh;
                  fs.scSM2D[i][0] = -1.5f / ww;
                  fs.scSM2D[i][1] = -1.5f / wh;
                  fs.scSM2D[i][2] = 0.5f / ww;
                  fs.scSM2D[i][3] = 0.5f / wh;
                  if (i == 0 && m.near_frame == m.sharp_frame && m.wide)
                  {
                     const float nw = float(m.near_window.width);
                     const float nh = float(m.near_window.height);
                     const float nl = float(m.near_window.left);
                     const float nt = float(m.near_window.top);
                     const float tile = float(sharp_size);
                     // Map Cascade 0 UV u in [0,1] into normalized [0,1] UV of the 4096x4096 near tile at [near_left .. near_left + 4096]
                     fs.near_vSMOf[0] = tile / sw;
                     fs.near_vSMOf[1] = tile / sh;
                     fs.near_vSMOf[2] = float(m.near_left) / sw;
                     fs.near_vSMOf[3] = 0.f;
                     fs.near_scSMD[0] = 1.f / tile;
                     fs.near_scSMD[1] = 1.f / tile;
                     fs.near_scSMD[2] = tile;
                     fs.near_scSMD[3] = tile;
                     fs.near_scSM2D[0] = -1.5f / tile;
                     fs.near_scSM2D[1] = -1.5f / tile;
                     fs.near_scSM2D[2] = 0.5f / tile;
                     fs.near_scSM2D[3] = 0.5f / tile;
                     fs.near_window[0] = nw / tile;
                     fs.near_window[1] = nh / tile;
                     fs.near_window[2] = nl / tile;
                     fs.near_window[3] = nt / tile;
                  }
                  bound[i] = m.sheet_srv.get();
                  any_sharp = true;
                  continue;
               }
               if (it != state.maps.end() && it->second.size > 0) sz = float(it->second.size);
               else if (res)
               {
                  com_ptr<ID3D11Texture2D> tex;
                  if (SUCCEEDED(res->QueryInterface(&tex)))
                  {
                     D3D11_TEXTURE2D_DESC tdesc = {};
                     tex->GetDesc(&tdesc);
                     if (tdesc.Width > 0) sz = float(tdesc.Width);
                  }
               }
            }
            fs.vSMOf[i][0] = 1.f; fs.vSMOf[i][1] = 1.f; fs.vSMOf[i][2] = 0.5f / sz; fs.vSMOf[i][3] = 0.5f / sz;
            fs.scSMD[i][0] = 1.f / sz; fs.scSMD[i][1] = 1.f / sz; fs.scSMD[i][2] = sz; fs.scSMD[i][3] = sz;
            fs.scSM2D[i][0] = -1.5f / sz; fs.scSM2D[i][1] = -1.5f / sz; fs.scSM2D[i][2] = 0.5f / sz; fs.scSM2D[i][3] = 0.5f / sz;
         }
         com_ptr<ID3D11ShaderResourceView> transmit;
         ID3D11ShaderResourceView* transmit_sheet = nullptr;
         fs.transmit[0] = fs.transmit[1] = 1.f;
         if (transmit_slot >= 0)
         {
            new_context->PSGetShaderResources(transmit_slot, 1, &transmit);
            if (DeviceState::Map* const map = FindSharp(state, transmit.get()))
            {
               GetPlace(*map, fs.transmit);
               // The game's position is half a texel of its map too far, as in "RedirectSkin"
               for (int j = 0; j < 2; j++) fs.transmit[2 + j] -= 0.5f / map->size * fs.transmit[j];
               transmit_sheet = map->sheet_srv.get();
               any_sharp = true;
            }
         }
         const bool custom_spc_scl = has_spc_scl && (std::fabs(fs.amb_spc_scl[0] - 1.f) > 1e-3f || std::fabs(fs.amb_spc_scl[1] - 1.f) > 1e-3f || std::fabs(fs.amb_spc_scl[2] - 1.f) > 1e-3f);
         const bool want_chara_gi = has_chara_gi && chara_gi_srv && chara_dir_srv && (chara_gi_str > 0.f || chara_ao_str > 0.f);
         const bool want_rim_tame = has_rim_tame && tame_rim;
         if (!any_sharp && !custom_spc_scl && !want_chara_gi && !want_rim_tame) return;

         if (want_chara_gi)
         {
            float vp_w = state.last_vp_w > 64.f ? state.last_vp_w : 1920.f;
            float vp_h = state.last_vp_h > 64.f ? state.last_vp_h : 1080.f;
            D3D11_VIEWPORT vp = {};
            UINT vpc = 1;
            new_context->RSGetViewports(&vpc, &vp);
            if (vpc >= 1 && vp.Width >= 64.f && vp.Height >= 64.f)
            {
               vp_w = vp.Width;
               vp_h = vp.Height;
            }
            fs.chara_gi_scale[0] = 480.f / vp_w;
            fs.chara_gi_scale[1] = 270.f / vp_h;
            fs.chara_gi_scale[2] = chara_gi_str;
            fs.chara_gi_scale[3] = chara_ao_str;
         }
         fs.chara_gi_clamp[0] = 479.f;
         fs.chara_gi_clamp[1] = 269.f;
         fs.chara_gi_clamp[2] = is_hair ? 1.f : 0.f;
         fs.chara_gi_clamp[3] = want_rim_tame ? 1.f : 0.f;

         if (!state.forward_settings)
         {
            const CD3D11_BUFFER_DESC desc(sizeof(ForwardSettings), D3D11_BIND_CONSTANT_BUFFER);
            if (FAILED(device->CreateBuffer(&desc, nullptr, &state.forward_settings)))
            {
               if (any_sharp) LatchLegacy(state, "one of our buffers can't be created", shader_hash);
               return;
            }
         }
         if (!state.has_forward_settings || std::memcmp(&state.last_forward_settings, &fs, sizeof(fs)) != 0)
         {
            new_context->UpdateSubresource(state.forward_settings.get(), 0, nullptr, &fs, 0, 0);
            state.last_forward_settings = fs;
            state.has_forward_settings = true;
         }

         context = new_context;
         slot_start = first_slot;
         slot_count = cascade_count;
         for (UINT i = 0; i < cascade_count; i++) orig_srvs[i] = srvs[i];
         context->PSGetConstantBuffers(forward_cb_slot, 1, &orig_cb);
         ID3D11Buffer* cb = state.forward_settings.get();
         context->PSSetConstantBuffers(forward_cb_slot, 1, &cb);
         context->PSSetShaderResources(first_slot, cascade_count, bound);
         if (transmit_sheet)
         {
            single_slot = transmit_slot;
            orig_single = transmit;
            context->PSSetShaderResources(single_slot, 1, &transmit_sheet);
         }
         if (want_chara_gi)
         {
            context->PSGetShaderResources(chara_gi_tex_slot, 2, &orig_chara_gi[0]);
            ID3D11ShaderResourceView* cgi[2] = { chara_gi_srv, chara_dir_srv };
            context->PSSetShaderResources(chara_gi_tex_slot, 2, cgi);
            bound_chara_gi = true;
         }
         if (!skip_shader_swap)
         {
            context->PSGetShader(&orig_ps, nullptr, nullptr);
            context->PSSetShader(patched_ps, nullptr, 0);
         }
         forward_draws++;
      }
      ~ForwardScope()
      {
         if (!context) return;
         if (orig_ps) context->PSSetShader(orig_ps.get(), nullptr, 0);
         ID3D11ShaderResourceView* srvs[map_count];
         for (UINT i = 0; i < slot_count; i++) srvs[i] = orig_srvs[i].get();
         context->PSSetShaderResources(slot_start, slot_count, srvs);
         srvs[0] = orig_single.get();
         if (single_slot >= 0) context->PSSetShaderResources(single_slot, 1, srvs);
         if (bound_chara_gi)
         {
            ID3D11ShaderResourceView* cgi[2] = { orig_chara_gi[0].get(), orig_chara_gi[1].get() };
            context->PSSetShaderResources(chara_gi_tex_slot, 2, cgi);
         }
         ID3D11Buffer* cb = orig_cb.get();
         context->PSSetConstantBuffers(cb_slot, 1, &cb);
      }
      ForwardScope(const ForwardScope&) = delete;

      ID3D11DeviceContext* context = nullptr;
      UINT slot_start = 0, slot_count = 0, cb_slot = forward_cb_slot;
      int single_slot = -1;
      bool bound_chara_gi = false;
      com_ptr<ID3D11PixelShader> orig_ps;
      com_ptr<ID3D11Buffer> orig_cb;
      com_array<ID3D11ShaderResourceView, map_count> orig_srvs; com_ptr<ID3D11ShaderResourceView> orig_single;
      com_array<ID3D11ShaderResourceView, 2> orig_chara_gi;

   private:
      static DeviceState::Map* FindSharp(DeviceState& state, ID3D11ShaderResourceView* srv)
      {
         if (!srv) return nullptr;
         com_ptr<ID3D11Resource> resource;
         srv->GetResource(&resource);
         const auto it = state.maps.find(resource.get());
         return it != state.maps.end() && IsSharp(state, it->second) ? &it->second : nullptr;
      }

      // The shader reads all four maps with "position * vCOffset.xy + vCOffset.zw" of the one that it needs, which nothing else uses. So the sheets take the place of the maps, and a copy
      // of its constants with other "vCOffset" that of the game's. The copy is made on the graphics card, so it is complete even if "ConstantWatch" doesn't know the buffer yet
      void RedirectSkin(ID3D11Device* device, ID3D11DeviceContext* new_context, DeviceState& state)
      {
         com_array<ID3D11ShaderResourceView, map_count> srvs;
         new_context->PSGetShaderResources(skin_slot, map_count, &srvs[0]);
         ID3D11ShaderResourceView* bound[map_count];
         const DeviceState::Map* sharp[map_count];
         bool any_sharp = false, any_skipped = false;
         for (UINT i = 0; i < map_count; i++)
         {
            sharp[i] = FindSharp(state, srvs[i].get());
            bound[i] = sharp[i] ? sharp[i]->sheet_srv.get() : srvs[i].get();
            any_sharp |= sharp[i] != nullptr;
            any_skipped |= sharp[i] && sharp[i]->skipped;
         }
         if (!any_sharp) return;
         com_ptr<ID3D11Buffer> constants;
         new_context->PSGetConstantBuffers(0, 1, &constants);
         if (!constants || !CreateSkinBuffers(device, state, constants.get()))
         {
            if (any_skipped) LatchLegacy(state, "the constants for the light through skin can't be changed", skin_hash);
            return;
         }

         float values[skin_constants_size / sizeof(float)];
         const bool known = ConstantWatch::Get(constants.get(), sizeof(values), values);
         float places[map_count][4] = {};
         for (UINT i = 0; i < map_count; i++)
         {
            if (!sharp[i]) continue;
            GetPlace(*sharp[i], places[i]);
            // The game's are 1, 1 and half a texel, which is where its lookup is off by. Without that it is exact. Maps that don't exist have others
            const float* const game = values + skin_offsets / sizeof(float) + i * 4;
            const float texel = 1.f / sharp[i]->size;
            if (!known || (game[0] == 1.f && game[1] == 1.f && std::fabs(game[2]) < texel && std::fabs(game[3]) < texel)) continue;
            for (int j = 0; j < 2; j++)
            {
               places[i][2 + j] += places[i][j] * (std::max)(game[2 + j], 0.f);
               places[i][j] *= game[j];
            }
         }
         new_context->CopyResource(state.skin_work.get(), constants.get());
         new_context->UpdateSubresource(state.skin_places.get(), 0, nullptr, places, 0, 0);
         for (UINT i = 0; i < map_count; i++)
         {
            const D3D11_BOX box = { i * 16, 0, 0, i * 16 + 16, 1, 1 };
            if (sharp[i]) new_context->CopySubresourceRegion(state.skin_work.get(), 0, skin_offsets + i * 16, 0, 0, state.skin_places.get(), 0, &box);
         }
         new_context->CopyResource(state.skin_constants.get(), state.skin_work.get());

         context = new_context;
         slot_start = skin_slot;
         slot_count = map_count;
         for (UINT i = 0; i < map_count; i++) orig_srvs[i] = srvs[i];
         cb_slot = 0;
         orig_cb = constants;
         ID3D11Buffer* const buffer = state.skin_constants.get();
         context->PSSetConstantBuffers(cb_slot, 1, &buffer);
         context->PSSetShaderResources(skin_slot, map_count, bound);
         forward_draws++;
      }

      static bool CreateSkinBuffers(ID3D11Device* device, DeviceState& state, ID3D11Buffer* constants)
      {
         D3D11_BUFFER_DESC desc;
         constants->GetDesc(&desc);
         if (desc.ByteWidth < skin_constants_size) return false;
         if (state.skin_size == desc.ByteWidth) return true;
         state.skin_size = 0;
         state.skin_constants = state.skin_work = state.skin_places = nullptr;
         // Parts of a buffer can only be copied if it isn't one for constants
         const CD3D11_BUFFER_DESC own(desc.ByteWidth, D3D11_BIND_CONSTANT_BUFFER), work(desc.ByteWidth, D3D11_BIND_VERTEX_BUFFER), places(map_count * 16, D3D11_BIND_VERTEX_BUFFER);
         if (FAILED(device->CreateBuffer(&own, nullptr, &state.skin_constants)) || FAILED(device->CreateBuffer(&work, nullptr, &state.skin_work)) || FAILED(device->CreateBuffer(&places, nullptr, &state.skin_places))) return false;
         state.skin_size = desc.ByteWidth;
         return true;
      }
   };

   // Applies universal IGN-dithered 3D near-lens fade sphere to the 4-MRT GBuffer draws of the stage via cb7.
   struct GBufferFadeScope
   {
      GBufferFadeScope(ID3D11Device* device, ID3D11DeviceContext* new_context, DeviceState& state, uint32_t shader_hash, float jitter_x, float jitter_y, float vfov_rad, float zoom_scale, bool in_cutscene_playback = false)
      {
         // Whatever a cutscene puts right in front of the camera is meant to be there
         if (!camera_fade_sphere || in_cutscene_playback || shader_hash == 0) return;
         ID3D11PixelShader* patched_ps = nullptr;
         if (shader_hash == state.last_gbuf_fade_hash)
         {
            patched_ps = state.last_gbuf_fade_ps;
            if (!patched_ps) return;
         }
         else
         {
            const auto [entry, added] = state.gbuf_fade_shaders.try_emplace(shader_hash);
            if (added)
            {
               const std::shared_lock lock(gbuf_fade_code_mutex);
               const auto it = gbuf_fade_patched_code.find(shader_hash);
               if (it != gbuf_fade_patched_code.end())
                  device->CreatePixelShader(it->second.data(), it->second.size(), nullptr, &entry->second);
            }
            patched_ps = entry->second.get();
            state.last_gbuf_fade_hash = shader_hash;
            state.last_gbuf_fade_ps = patched_ps;
            if (!patched_ps) return;
         }

         const float vfov = std::clamp(std::isfinite(vfov_rad) ? vfov_rad : 0.78539816f, 0.25f, 2.25f);
         if (!state.has_gbuf_fade || state.gbuf_vp_frame != state.frame || state.last_gbuf_vfov != vfov)
         {
            float vp_w = state.last_vp_w, vp_h = state.last_vp_h;
            if (state.gbuf_vp_frame != state.frame || vp_w < 64.f || vp_h < 64.f)
            {
               D3D11_VIEWPORT vp = {};
               UINT vp_count = 1;
               new_context->RSGetViewports(&vp_count, &vp);
               if (vp_count >= 1 && vp.Width >= 64.f && vp.Height >= 64.f)
               {
                  vp_w = vp.Width;
                  vp_h = vp.Height;
                  state.last_vp_w = vp_w;
                  state.last_vp_h = vp_h;
                  state.gbuf_vp_frame = state.frame;
               }
            }
            if (vp_w < 64.f || vp_h < 64.f) return;

            const float tan_half_y = std::tan(vfov * 0.5f);
            const float tan_half_x = tan_half_y * (vp_w / vp_h);
            // In units of the near plane (50 cm in the field), see "InjectNearLensFade". Everything is gone where the corners of the picture
            // reach the near plane, so that it never cuts a hard edge
            const float r_inner = std::sqrt(1.f + tan_half_x * tan_half_x + tan_half_y * tan_half_y);
            const float r_outer = r_inner + 0.5f;
            (void)jitter_x; (void)jitter_y; (void)zoom_scale;
            const float temporal_phase = 0.f; // Static IGN dither keeps GBuffer depth, normals, and MVs temporally coherent for DXR & DLAA

            GBufferFadeSettings gs = {};
            gs.proj_params[0] = 2.f / vp_w;
            gs.proj_params[1] = -2.f / vp_h;
            gs.proj_params[2] = tan_half_x;
            gs.proj_params[3] = tan_half_y;
            gs.fade_params[0] = r_inner;
            gs.fade_params[1] = 1.f / (r_outer - r_inner);
            gs.fade_params[2] = 1.f;
            gs.fade_params[3] = temporal_phase;

            if (!state.gbuf_fade_cb)
            {
               const CD3D11_BUFFER_DESC desc(sizeof(GBufferFadeSettings), D3D11_BIND_CONSTANT_BUFFER);
               if (FAILED(device->CreateBuffer(&desc, nullptr, &state.gbuf_fade_cb))) return;
            }
            if (!state.has_gbuf_fade || state.gbuf_fade_frame != state.frame || std::memcmp(&state.last_gbuf_fade, &gs, sizeof(gs)) != 0)
            {
               new_context->UpdateSubresource(state.gbuf_fade_cb.get(), 0, nullptr, &gs, 0, 0);
               state.last_gbuf_fade = gs;
               state.has_gbuf_fade = true;
               state.gbuf_fade_frame = state.frame;
            }
            state.last_gbuf_vfov = vfov;
         }
         else
         {
            (void)jitter_x; (void)jitter_y; (void)zoom_scale;
            if (!state.gbuf_fade_cb) return;
         }

         context = new_context;
         context->PSGetConstantBuffers(gbuf_fade_cb_slot, 1, &orig_cb);
         ID3D11Buffer* cb = state.gbuf_fade_cb.get();
         context->PSSetConstantBuffers(gbuf_fade_cb_slot, 1, &cb);
         context->PSGetShader(&orig_ps, nullptr, nullptr);
         context->PSSetShader(patched_ps, nullptr, 0);
      }
      ~GBufferFadeScope()
      {
         if (!context) return;
         context->PSSetShader(orig_ps.get(), nullptr, 0);
         ID3D11Buffer* cb = orig_cb.get();
         context->PSSetConstantBuffers(gbuf_fade_cb_slot, 1, &cb);
      }
      GBufferFadeScope(const GBufferFadeScope&) = delete;

      ID3D11DeviceContext* context = nullptr;
      com_ptr<ID3D11PixelShader> orig_ps;
      com_ptr<ID3D11Buffer> orig_cb;
   };

   inline void ResetFrameOnRecordThread(DeviceState& state)
   {
      state.open = state.depth_owner = nullptr;
      std::erase_if(state.maps, [&](auto& entry)
      {
         DeviceState::Map& map = entry.second;
         if ((map.skipped && map.watch >= 0) || map.last_frame + 600 >= state.frame) return false; // The game still reads the last ones, however old they are. We have the only copy
         DeviceState::Unwatch(map);
         return true;
      });
      std::erase_if(state.depths, [&](const auto& entry) { return entry.second.last_frame + 600 < state.frame; });
      state.frame++;
      state.has_forward_settings = false;
      state.has_gbuf_fade = false;
      // Retain state.amb_spc_scl across frames so DXRPasses::BeginPreLighting (which runs before mrlr) keeps the live scene's vAmbSpcScl
      state.active = enabled && OpaqueAlpha::enabled;
      state.open_rtv = nullptr;
      state.open_dsv = nullptr;
      state.vol_shadow.valid = false;
      for (auto& m : state.vol_shadow.maps) m = nullptr;
      if (!state.active)
      {
         for (auto& entry : state.maps) DeviceState::Unwatch(entry.second);
         state.maps.clear(); // Up to 700 MB
         state.has_mask = false;
      }
      const bool legacy = !state.active || keep_game_maps || state.legacy_latched || !state.has_mask || state.frame <= state.legacy_until || unredirected_readers.load(std::memory_order_relaxed) != 0;
      if (!state.active || legacy != state.need_legacy_shadow_copy)
      {
         for (auto& depths : state.sheet_depth) depths[0] = depths[1] = nullptr;
      }
      state.need_legacy_shadow_copy = legacy;
      game_maps_filled.store(legacy, std::memory_order_relaxed);
      state.checked_readers.clear();
   }

   inline void OnPresent(DeviceState& state)
   {
      ResetFrameOnRecordThread(state);
   }
}
