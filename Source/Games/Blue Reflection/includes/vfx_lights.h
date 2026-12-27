#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <vector>

#include "character_patches.h"

// Battle effects, spells, fragments and particles light up what is around them, and so do the glowing surfaces of the world: vending machines, corals, traffic lights, lamps.
// In the original, effects are only drawn on top of the picture, and what glows is only bright itself.
//  1. The game draws all effects ("ktgleffect") into one RGBA16F layer. Their shaders are patched to also write how far away they are, into a second target ("OnEffectDraw").
//  2. Once the layer is done, two compute shaders turn it into up to 8 lights in the world, that fade in and out smoothly ("OnPostEffectsCapture").
//     The same happens with the glow in the GBuffer, right before the deferred lighting reads it. It has 14 lights of its own, so neither can take them from the other ("CaptureEmission").
//  3. In the next frame, these lights go behind the game's own point lights, or behind its spot lights if they are a surface that faces one way: the light culling ("clc") runs once more
//     with copies of its buffers, and the shaders that read its result ("t16" to "t21", all of them read the spot lights as well) get the copies ("OnClcDispatch", "OnLightingDraw").
//     The game's buffers are never written, and whatever isn't swapped stays the original.
// The same patch also makes effects fade out where they touch something ("soft particles"), for the shaders that don't do that themselves. That works without the lights too.
// Everything stays on the graphics card. Only for the statistics, the lights are read back a few frames later, without waiting. See "Luma_BR_VfxLights.hlsl".
namespace VfxLights
{
   using CharacterPatches::Tokens;

   constexpr uint32_t clc_hash = 0xF7BEB0B2u;       // Puts the lights into 64x64 pixel columns of 16 clusters
   constexpr uint32_t deferred_hash = 0x130D9397u;  // "ds-cll"
   constexpr uint32_t deferred_rr_hash = 0x9270319Cu; // "ds-cllrr", other constants
   constexpr uint32_t after_effects_hash = 0xCC650FC9u; // The first pass after the last effect
   constexpr uint32_t exposure_hash = 0x72486A64u;  // The final composite

   constexpr UINT effect_light_count = 8, emission_light_count = 14; // The same as in the shader, like the next two lines
   constexpr UINT light_count = effect_light_count + emission_light_count;
   constexpr UINT tiles_x = 32, tiles_y = 18, layers = 2;
   constexpr UINT emitter_size = 48, light_size = 48;
   constexpr UINT list_count = 6;                   // t16 to t21: indices, positions, attributes, types, attributes of spot lights, their types
   constexpr UINT spot_values = 5;                  // Entries for each spot light in the lists of the lighting
   constexpr UINT clc_constants_size = 400, scene_constants_size = 288, scene_rr_offset = 160;
   constexpr UINT max_game_lights = 65536;
   constexpr double fade_seconds = 1.5;             // By then all lights are gone
   constexpr uint32_t idle_frames_until_release = 600;
   constexpr uint32_t idle_frames_until_skip = 30;

   inline bool enabled = true;           // Both
   inline float strength = 1.f;          // Of the effects
   inline bool emissive_enabled = true;  // Surfaces of the world
   inline float emissive_strength = 1.f;

   // Effects are flat pictures in the world, and end in a hard line where they cut through a character or the floor. 26 of the 55 shaders of the game fade out before that, the others do it with this
   inline bool soft_particles = true;
   inline float soft_particle_strength = 1.f;   // 0: like the original
   inline float soft_particle_char_cm = 4.f;    // How far in front of a character the fade starts. Short, or glow on a body would disappear
   inline float soft_particle_scene_cm = 15.f;  // The same for everything else, plus 2 % of the distance to the camera
   constexpr UINT soft_depth_slot = 26, soft_stencil_slot = 27, soft_constants_slot = 10; // Free in all shaders of the game, and in ours

   // All pixel shaders of the package, in order
   constexpr uint32_t effect_hashes[] = {
      0x05E3CB54, 0x09973B1C, 0x0ECCA625, 0x135D4A64, 0x14B60B4F, 0x1572D11F, 0x1E17E693, 0x20794ADB,
      0x2269A283, 0x31A30C2C, 0x31BA98AF, 0x35D97F9A, 0x3AE93948, 0x3DF32982, 0x406DB6FB, 0x410CCF9E,
      0x41D96A29, 0x50A62F45, 0x528ED428, 0x5419961C, 0x569DEE51, 0x5C018CE8, 0x65361E80, 0x67B1B8DE,
      0x73975153, 0x747DAAA5, 0x80970CD0, 0x80B66103, 0x81CB92B1, 0x8262EF61, 0x86FACE1E, 0x8A0E85A5,
      0x8C682CDA, 0x8D8B780C, 0x8E873F76, 0x974CAD8B, 0x9C31E9F2, 0x9CA27031, 0xA637CF0C, 0xA6551119,
      0xA85D2892, 0xAC7F4118, 0xAFC71E77, 0xB4463D6A, 0xC0C4CCC3, 0xC3ED4045, 0xC5700BD9, 0xC61728C0,
      0xC6B5E2C4, 0xCEBDC8C6, 0xDEAEDF9F, 0xE0CE73D9, 0xE1E76114, 0xE3407DEC, 0xF9C67294,
   };
   constexpr size_t effect_count = std::size(effect_hashes);

   // Those of them that don't read "sDepth", in order
   constexpr uint32_t hard_effect_hashes[] = {
      0x05E3CB54, 0x09973B1C, 0x0ECCA625, 0x135D4A64, 0x14B60B4F, 0x2269A283, 0x31A30C2C, 0x35D97F9A,
      0x406DB6FB, 0x50A62F45, 0x528ED428, 0x5419961C, 0x5C018CE8, 0x67B1B8DE, 0x73975153, 0x747DAAA5,
      0x80B66103, 0x81CB92B1, 0x86FACE1E, 0x8A0E85A5, 0x8D8B780C, 0x974CAD8B, 0xAC7F4118, 0xB4463D6A,
      0xC0C4CCC3, 0xC3ED4045, 0xCEBDC8C6, 0xE0CE73D9, 0xE3407DEC,
   };
   static_assert(std::size(hard_effect_hashes) == 29 && std::is_sorted(std::begin(hard_effect_hashes), std::end(hard_effect_hashes)));

   // The vertex shaders of the package that draw meshes (instanced, with normals) instead of flat pictures, in order. Shards and other solid things have to stay solid
   constexpr uint32_t mesh_vertex_hashes[] = {
      0x08AF32E0, 0x1E9BB5E8, 0x3CB612E3, 0x450E1F15, 0x48B0C44D, 0x5B5262D5, 0x689F9AC8, 0x769C9D16,
      0x78FC7B3A, 0x81A4D811, 0x93AD3C8E, 0x93CEF322, 0x990A97CB, 0x9D2B1C4A, 0xA02B1A80, 0xB3B9ADE4,
      0xB7A157B3, 0xD11C5B4E, 0xD1B2B9B4, 0xDBEFB47A, 0xECBA3C25, 0xEDAB628E, 0xF411F731, 0xFFBAE17C,
   };
   static_assert(std::size(mesh_vertex_hashes) == 24 && std::is_sorted(std::begin(mesh_vertex_hashes), std::end(mesh_vertex_hashes)));

   inline bool IsHardEffect(uint32_t shader_hash) { return std::binary_search(std::begin(hard_effect_hashes), std::end(hard_effect_hashes), shader_hash); }
   inline bool IsMeshVertexShader(uint32_t vs_hash) { return std::binary_search(std::begin(mesh_vertex_hashes), std::end(mesh_vertex_hashes), vs_hash); }

   // What a patched shader does more than the game's. Together with the shader itself, this says which one is needed. 0 is the game's own
   enum Variant : uint32_t { variant_moments = 1, variant_soft = 2, variant_count = 3 };

   enum class Status : uint32_t { disabled, no_effects, compiling, unknown_layer, no_scene, no_culling, unknown_buffers, out_of_memory, other_lists, active };
   constexpr const char* status_names[] = {
      "disabled", "idle, nothing glows", "shaders are compiling", "the effects have an unknown target", "no constants of the deferred lighting",
      "no light culling", "unknown buffers in the light culling", "out of graphics memory", "the lighting reads other lists than the culling writes", "active" };

   // For the heartbeat and the overlay
   inline std::atomic<Status> status = Status::no_effects;
   inline std::atomic<uint32_t> vfx_patched_shaders = 0, vfx_failed_shaders = 0, lighting_shaders = 0;
   inline std::atomic<uint32_t> vfx_draws_last_frame = 0;    // Effect draws that also wrote their depth
   inline std::atomic<uint32_t> captures = 0;                // Frames in which the lights of the effects were updated
   inline std::atomic<uint32_t> emission_captures = 0;       // The same for those of the surfaces
   inline std::atomic<uint32_t> orig_light_count = 0;        // Point lights of the game. Only in development builds
   inline std::atomic<uint32_t> idle_culling_frames = 0;     // How often no light was lit, and the second culling was left out
   inline std::atomic<uint32_t> injected_light_count = 0;    // Of ours that are lit, both kinds, or 0 if no draw read them. A few frames old
   inline std::atomic<uint32_t> active_effect_lights = 0, active_emissive_lights = 0; // How many of them are what. Up to 8 and 14
   inline std::atomic<uint32_t> active_spot_lights = 0;      // Those of the surfaces that only shine to one side
   inline std::atomic<uint32_t> clc_injected_draws = 0;      // Draws in the last frame that read our lists
   inline std::atomic<uint32_t> clc_t0_bytes = 0, clc_u0_bytes = 0;
   inline std::atomic<uint32_t> soft_particle_patched = 0;       // Shaders that can fade out
   inline std::atomic<uint32_t> soft_particle_draws = 0;         // Draws that did, since the start
   inline std::atomic<uint32_t> soft_particle_mesh_skipped = 0;  // Draws of meshes with these shaders
   inline std::atomic<uint32_t> soft_particle_state_skipped = 0; // Draws that write depth or stencil, or don't blend by their alpha, or have an unknown depth buffer
   inline std::atomic<bool> clc_t0_matches_lighting = false; // The culling and the lighting read the same list of positions

   inline const char* GetStatusName() { return status_names[uint32_t(status.load(std::memory_order_relaxed))]; }

   // ---------------------------------------------------------------- Which shaders are ours to change. Read on every draw, so it is a table without locks

   enum Kind : uint32_t { kind_none, kind_effect, kind_lighting };
   inline std::array<std::atomic<uint64_t>, 2048> shader_table = {}; // Hash, kind (8 bits), index (8 bits)

   inline void Remember(uint32_t shader_hash, Kind kind, uint32_t index)
   {
      const uint64_t entry = uint64_t(shader_hash) << 32 | kind << 8 | index;
      for (uint32_t i = 0; i < shader_table.size(); i++)
      {
         auto& slot = shader_table[(shader_hash + i) % shader_table.size()];
         uint64_t expected = 0;
         if (slot.compare_exchange_strong(expected, entry, std::memory_order_acq_rel) || uint32_t(expected >> 32) == shader_hash) return;
      }
   }

   inline Kind Find(uint32_t shader_hash, uint32_t* index = nullptr)
   {
      for (uint32_t i = 0; i < shader_table.size(); i++)
      {
         const uint64_t entry = shader_table[(shader_hash + i) % shader_table.size()].load(std::memory_order_acquire);
         if (entry == 0) return kind_none;
         if (uint32_t(entry >> 32) != shader_hash) continue;
         if (index) *index = uint32_t(entry & 0xFF);
         return Kind(entry >> 8 & 0xFF);
      }
      return kind_none;
   }

   // ---------------------------------------------------------------- Shader patch

   constexpr uint32_t tag_rdef = 0x46454452u, tag_isgn = 0x4E475349u, tag_osgn = 0x4E47534Fu, tag_shex = 0x58454853u, tag_shdr = 0x52444853u;

   struct Chunk
   {
      uint32_t tag, size;
      const uint8_t* data;
   };

   inline uint32_t ReadWord(const uint8_t* data)
   {
      uint32_t value;
      std::memcpy(&value, data, sizeof(value));
      return value;
   }

   inline std::vector<Chunk> GetChunks(const uint8_t* object, size_t size)
   {
      std::vector<Chunk> chunks;
      if (!object || size < 32 || std::memcmp(object, "DXBC", 4) != 0 || ReadWord(object + 24) != size) return {};
      const uint32_t count = ReadWord(object + 28);
      if (count > 32 || 32 + size_t(count) * 4 > size) return {};
      for (uint32_t i = 0; i < count; i++)
      {
         const size_t offset = ReadWord(object + 32 + i * 4);
         if (offset + 8 > size || ReadWord(object + offset + 4) > size - offset - 8) return {};
         chunks.push_back({ ReadWord(object + offset), ReadWord(object + offset + 4), object + offset + 8 });
      }
      return chunks;
   }

   inline void AppendWords(std::vector<uint8_t>& out, std::initializer_list<uint32_t> words)
   {
      for (const uint32_t word : words)
      {
         const auto* const bytes = reinterpret_cast<const uint8_t*>(&word);
         out.insert(out.end(), bytes, bytes + sizeof(word));
      }
   }

   // Adds "o1 = (l * n, l * n * n, l, o0.w)": l = luminance of what is drawn, n = depth / (depth + 400 cm). The alpha is there for the blending, which does the same to both targets.
   // SV_Position.w is the view depth here (Direct3D 11 passes the w of the vertex shader on as it is). With n below 1, the second target can't leave the range of
   // 16 bit floats before the first one does. The depth itself would: 250 m squared are already above it, in meters.
   //
   // "soft" multiplies the alpha of what is drawn before all that, so the light of an effect fades with it:
   //    surface = 1 / (depth * cb10[0].x + cb10[0].y), like the game does with "vDDot"
   //    range = stencil & cb10[1].y ? cb10[0].z : cb10[0].w + 0.02 * SV_Position.w
   //    f = saturate((surface - SV_Position.w) / range), alpha *= 1 + (f * f * (3 - 2 * f) - 1) * cb10[1].x
   inline Tokens PatchEffectCode(const uint32_t* tokens, size_t count, bool moments, bool soft)
   {
      using namespace CharacterPatches;
      std::vector<Instruction> code;
      if (!Parse(tokens, count, code) || code.back().opcode != 62 || code.back().length != 1) return {}; // "ret"
      constexpr uint32_t op_dcl_resource = 88, first_declaration = op_dcl_resource, last_declaration = 106; // "dcl_resource" to "dcl_globalFlags"
      std::vector<Edit> edits;
      size_t inputs = 0, outputs = 0;
      uint32_t color = 0;
      bool has_temps = false, writes = false;
      for (const Instruction& i : code)
      {
         const uint32_t* const t = tokens + i.start;
         if (i.opcode == op_dcl_temps && !has_temps) // Two more
         {
            color = t[1];
            edits.push_back({ i.start + 1, 1, { color + 2 } });
            has_temps = true;
         }
         else if (i.opcode >= op_dcl_input && i.opcode <= op_dcl_input_ps_siv)
         {
            if (i.length < 3 || t[2] == 0) return {}; // The position isn't used in any of them
            if (inputs++ != 0) continue;
            Tokens declarations;
            if (soft)
            {
               Add(declarations, op_dcl_constant_buffer, { { 0x00208E46u, soft_constants_slot, 2 } }); // dcl_constantbuffer CB10[2], immediateIndexed
               Add(declarations, op_dcl_resource | 3u << 11, { { 0x00107000u, soft_depth_slot, 0x00005555u } }); // dcl_resource_texture2d (float,float,float,float) t26
               Add(declarations, op_dcl_resource | 3u << 11, { { 0x00107000u, soft_stencil_slot, 0x00004444u } }); // dcl_resource_texture2d (uint,uint,uint,uint) t27
            }
            Add(declarations, op_dcl_input_ps_siv | 4u << 11, { Write(input, 0, soft ? mask_xy | mask_w : mask_w), { 1u } }); // dcl_input_ps_siv linear noperspective v0.w (or v0.xyw), position
            edits.push_back({ i.start, 0, declarations });
         }
         else if (i.opcode == op_dcl_output)
         {
            if (outputs++ != 0 || i.length != 3 || t[1] != 0x001020F2u || t[2] != 0) return {};
            if (moments) edits.push_back({ i.start + i.length, 0, { 0x03000065u, 0x001020F2u, 1u } }); // dcl_output o1.xyzw
         }
         else if (soft && ((i.opcode == op_dcl_resource && i.length >= 3 && (t[2] == soft_depth_slot || t[2] == soft_stencil_slot)) || (i.opcode == op_dcl_constant_buffer && i.length >= 3 && t[2] == soft_constants_slot))) return {};
         else if ((i.opcode >= first_declaration && i.opcode <= last_declaration) || i.opcode == op_custom_data) continue;
         else if (i.opcode == 62 || i.opcode == op_discard || i.opcode == op_if) // One "ret", at the end
         {
            if (&i != &code.back()) return {};
         }
         else
         {
            size_t operand = 1;
            for (uint32_t extended = t[0]; extended >> 31 && operand < i.length; operand++) extended = t[operand];
            const auto is_output = [](uint32_t token) { return (token & 0xFFFFF00Fu) == 0x00102002u; };
            if (operand + 1 >= i.length) continue;
            if (std::any_of(t + operand + 1, t + i.length, is_output)) return {}; // As a second result. None of them does that
            if (!is_output(t[operand])) continue;
            if (!has_temps || t[operand + 1] != 0) return {};
            edits.push_back({ i.start + operand, 2, { t[operand] & ~0x00002000u, color } });
            writes = true;
         }
      }
      if (!has_temps || inputs == 0 || outputs != 1 || !writes) return {};
      const uint32_t depth = color + 1;
      Tokens added;
      if (soft)
      {
         constexpr uint32_t extended = 1u << 31, texture_2d = 0x800000C2u, floats = 0x00155543u, uints = 0x00111103u; // Of "ld_indexable(texture2d)"
         constexpr uint32_t xyww = 0xF4, yzxw = 0xC9, xzwy = 0x78;
         const uint32_t t = depth;
         Add(added, op_ftou, { Write(temp, t, mask_xy), Read(input, 0, xyxx) });
         Add(added, op_mov, { Write(temp, t, mask_z | mask_w), Zeros() });
         Add(added, op_ld | extended, { { texture_2d, floats }, Write(temp, t, mask_z), Read(temp, t, xyww), { 0x00107006u | yzxw << 4, soft_depth_slot } });
         Add(added, op_ld | extended, { { texture_2d, uints }, Write(temp, t, mask_w), Read(temp, t, xyww), { 0x00107006u | xzwy << 4, soft_stencil_slot } }); // The stencil is in y
         Add(added, op_mad, { Write(temp, t, mask_z), ReadOne(temp, t, 2), BufferOne(soft_constants_slot, 0, 0), BufferOne(soft_constants_slot, 0, 1) });
         Add(added, op_max, { Write(temp, t, mask_z), ReadOne(temp, t, 2), Number(1e-6f) });
         Add(added, op_div, { Write(temp, t, mask_z), Number(1.f), ReadOne(temp, t, 2) });
         Add(added, op_add, { Write(temp, t, mask_z), ReadOne(temp, t, 2), ReadOneNegate(input, 0, 3) });
         Add(added, op_and, { Write(temp, t, mask_w), ReadOne(temp, t, 3), BufferOne(soft_constants_slot, 1, 1) });
         Add(added, op_mad, { Write(temp, t, mask_x), ReadOne(input, 0, 3), Number(0.02f), BufferOne(soft_constants_slot, 0, 3) });
         Add(added, op_movc, { Write(temp, t, mask_w), ReadOne(temp, t, 3), BufferOne(soft_constants_slot, 0, 2), ReadOne(temp, t, 0) });
         Add(added, op_max, { Write(temp, t, mask_w), ReadOne(temp, t, 3), Number(0.01f) });
         Add(added, op_div | saturate_bit, { Write(temp, t, mask_z), ReadOne(temp, t, 2), ReadOne(temp, t, 3) });
         Add(added, op_mad, { Write(temp, t, mask_w), ReadOne(temp, t, 2), Number(-2.f), Number(3.f) });
         Add(added, op_mul, { Write(temp, t, mask_z), ReadOne(temp, t, 2), ReadOne(temp, t, 2) });
         Add(added, op_mad, { Write(temp, t, mask_z), ReadOne(temp, t, 2), ReadOne(temp, t, 3), Number(-1.f) });
         Add(added, op_mad, { Write(temp, t, mask_z), ReadOne(temp, t, 2), BufferOne(soft_constants_slot, 1, 0), Number(1.f) }); // Exactly 1 at a strength of 0
         Add(added, op_mul, { Write(temp, color, mask_w), ReadOne(temp, color, 3), ReadOne(temp, t, 2) });
      }
      Add(added, op_mov, { Write(output, 0, mask_xyzw), Read(temp, color, xyzw) });
      if (moments)
      {
         Add(added, op_dp3, { Write(temp, depth, mask_z), Read(temp, color, xyzx), Vec4(0.2126f, 0.7152f, 0.0722f, 0.f) });
         Add(added, op_max, { Write(temp, depth, mask_z), ReadOne(temp, depth, 2), Number(0.f) }); // Also removes NaN
         Add(added, op_min, { Write(temp, depth, mask_z), ReadOne(temp, depth, 2), Number(1000.f) });
         Add(added, op_max, { Write(temp, depth, mask_x), ReadOne(input, 0, 3), Number(0.f) });
         Add(added, op_add, { Write(temp, depth, mask_y), ReadOne(temp, depth, 0), Number(400.f) });
         Add(added, op_div, { Write(temp, depth, mask_y), ReadOne(temp, depth, 0), ReadOne(temp, depth, 1) });
         Add(added, op_mul, { Write(temp, depth, mask_x), ReadOne(temp, depth, 2), ReadOne(temp, depth, 1) });
         Add(added, op_mul, { Write(temp, depth, mask_y), ReadOne(temp, depth, 0), ReadOne(temp, depth, 1) });
         Add(added, op_mov, { Write(output, 1, mask_xyz), Read(temp, depth, xyzx) });
         Add(added, op_mov, { Write(output, 1, mask_w), ReadOne(temp, color, 3) });
      }
      edits.push_back({ code.back().start, 0, added });
      std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.start < b.start; });
      return Apply(tokens, count, edits);
   }

   // The whole patched shader, or nothing if it isn't built like the others
   inline std::vector<uint8_t> PatchEffectShader(const uint8_t* object, size_t size, uint32_t variant)
   {
      const bool moments = (variant & variant_moments) != 0, soft = (variant & variant_soft) != 0;
      const std::vector<Chunk> chunks = GetChunks(object, size);
      std::vector<uint8_t> out;
      if (chunks.empty()) return out;
      out.reserve(size + 1024);
      out.insert(out.end(), object, object + 32);
      out.resize(32 + chunks.size() * 4);
      uint32_t done = 0;
      for (size_t i = 0; i < chunks.size(); i++)
      {
         const Chunk& chunk = chunks[i];
         const uint32_t offset = uint32_t(out.size());
         std::memcpy(out.data() + 32 + i * 4, &offset, sizeof(offset));
         AppendWords(out, { chunk.tag, chunk.size });
         if (chunk.tag == tag_shex || chunk.tag == tag_shdr)
         {
            // Version, number of words with these two, code
            if (chunk.size < 12 || reinterpret_cast<uintptr_t>(chunk.data) % 4 != 0 || ReadWord(chunk.data + 4) > chunk.size / 4 || ReadWord(chunk.data + 4) < 3 || ReadWord(chunk.data) >> 16 != 0) return {};
            const Tokens code = PatchEffectCode(reinterpret_cast<const uint32_t*>(chunk.data) + 2, ReadWord(chunk.data + 4) - 2, moments, soft);
            if (code.empty()) return {};
            AppendWords(out, { ReadWord(chunk.data), uint32_t(code.size() + 2) });
            const auto* const bytes = reinterpret_cast<const uint8_t*>(code.data());
            out.insert(out.end(), bytes, bytes + code.size() * 4);
            done |= 1;
         }
         else if (chunk.tag == tag_isgn)
         {
            // Name, index, system value (1: position), type, register, mask, mask of what is read
            const size_t start = out.size();
            out.insert(out.end(), chunk.data, chunk.data + chunk.size);
            if (chunk.size < 8 || ReadWord(chunk.data + 4) != 8 || ReadWord(chunk.data) > (chunk.size - 8) / 24) return {};
            for (uint32_t e = 0; e < ReadWord(chunk.data); e++)
            {
               const uint8_t* const element = chunk.data + 8 + e * 24;
               if (ReadWord(element + 8) != 1 || ReadWord(element + 16) != 0 || (element[20] & 8) == 0) continue;
               out[start + 8 + e * 24 + 21] |= soft ? 0xB : 8; // xyw, or only w
               done |= 2;
            }
         }
         else if (chunk.tag == tag_osgn && moments)
         {
            if (chunk.size < 32 || ReadWord(chunk.data) != 1 || ReadWord(chunk.data + 4) != 8) return {};
            const uint8_t* const element = chunk.data + 8;
            const uint32_t name = ReadWord(element) + 24;
            if (ReadWord(element + 4) != 0 || ReadWord(element + 16) != 0) return {};
            AppendWords(out, { 2, 8 });
            AppendWords(out, { name, 0, ReadWord(element + 8), ReadWord(element + 12), 0, ReadWord(element + 20) });
            AppendWords(out, { name, 1, ReadWord(element + 8), ReadWord(element + 12), 1, ReadWord(element + 20) });
            out.insert(out.end(), chunk.data + 32, chunk.data + chunk.size);
            done |= 4;
         }
         else out.insert(out.end(), chunk.data, chunk.data + chunk.size);
         out.resize((out.size() + 3) & ~size_t(3));
         const uint32_t chunk_size = uint32_t(out.size()) - offset - 8;
         std::memcpy(out.data() + offset + 4, &chunk_size, sizeof(chunk_size));
      }
      if (done != (moments ? 7u : 3u)) return {};
      const uint32_t file_size = uint32_t(out.size());
      std::memcpy(out.data() + 24, &file_size, sizeof(file_size));
      const auto digest = Shader::CalcDXBCHash(out.data(), out.size());
      std::memcpy(out.data() + 4, &digest.data, 16);
      return out;
   }

   // Shaders that read the lists of the light culling. All 276 of the game read the spot lights too, with the same slots, layout and maths
   inline bool ReadsLightLists(const uint8_t* object, size_t size)
   {
      constexpr const char* names[] = { "tCllLightIndices", "tCllLightPositions", "tCllLightAttributes", "tCllLightExAttributes", "tCllSptLightAttributes", "tCllSptLightExAttributes" };
      static_assert(std::size(names) == list_count);
      uint32_t found = 0;
      for (const Chunk& chunk : GetChunks(object, size))
      {
         if (chunk.tag != tag_rdef || chunk.size < 28) continue;
         const uint32_t count = ReadWord(chunk.data + 8), start = ReadWord(chunk.data + 12);
         if (start > chunk.size || count > (chunk.size - start) / 32) return false;
         for (uint32_t i = 0; i < count; i++)
         {
            const uint8_t* const binding = chunk.data + start + i * 32; // Name, type (2: texture), return type, dimension, samples, slot, slots, flags
            const uint32_t name = ReadWord(binding), slot = ReadWord(binding + 20);
            if (ReadWord(binding + 4) != 2 || slot < 16 || slot >= 16 + list_count) continue;
            const size_t length = std::strlen(names[slot - 16]) + 1;
            if (name <= chunk.size && length <= chunk.size - name && std::memcmp(chunk.data + name, names[slot - 16], length) == 0) found |= 1u << (slot - 16);
         }
      }
      return found == (1u << list_count) - 1;
   }

   // Written once, before "patched_ready" is set to 2
   template <typename T> using PerVariant = std::array<std::array<T, variant_count>, effect_count>; // The second index is the variant - 1
   inline PerVariant<std::vector<uint8_t>> patched_code;
   inline PerVariant<std::atomic<uint8_t>> patched_ready = {};

   // Called for every pixel shader on creation (PatchShaderBytecodeSync), from any thread
   inline void OnShader(uint32_t shader_hash, const std::byte* shader_object, size_t shader_object_size)
   {
      if (!shader_object || Find(shader_hash) != kind_none) return;
      const auto* const object = reinterpret_cast<const uint8_t*>(shader_object);
      const auto effect = std::lower_bound(std::begin(effect_hashes), std::end(effect_hashes), shader_hash);
      if (effect == std::end(effect_hashes) || *effect != shader_hash)
      {
         if (!ReadsLightLists(object, shader_object_size)) return;
         Remember(shader_hash, kind_lighting, 0);
         lighting_shaders++;
         return;
      }
      const uint32_t index = uint32_t(effect - std::begin(effect_hashes));
      uint8_t expected = 0;
      if (!patched_ready[index][0].compare_exchange_strong(expected, uint8_t(1), std::memory_order_acq_rel)) return; // Also stands for the other two
      const auto Patch = [&](uint32_t variant)
      {
         auto& code = patched_code[index][variant - 1];
         code = PatchEffectShader(object, shader_object_size, variant);
         if (code.empty()) return false; // Stays at 0 or 1
         patched_ready[index][variant - 1].store(2, std::memory_order_release);
         return true;
      };
      const auto Warn = [shader_hash](const char* what)
      {
         char message[128];
         snprintf(message, sizeof(message), "Blue Reflection: effect shader 0x%08X could NOT be patched, it won't %s", shader_hash, what);
         reshade::log::message(reshade::log::level::warning, message);
      };
      const bool lit = Patch(variant_moments), hard = IsHardEffect(shader_hash);
      const bool soft = hard && Patch(variant_soft) && Patch(variant_moments | variant_soft);
      if (lit) vfx_patched_shaders++;
      else
      {
         vfx_failed_shaders++;
         Warn("give light");
      }
      if (soft) soft_particle_patched++;
      else if (hard) Warn("fade out where it touches something");
      if (lit || soft) Remember(shader_hash, kind_effect, index);
   }

   // ---------------------------------------------------------------- State

   // A buffer with the views that the compute shaders and the game's shaders need
   struct ListBuffer
   {
      com_ptr<ID3D11Buffer> buffer;
      com_ptr<ID3D11ShaderResourceView> srv;
      com_ptr<ID3D11UnorderedAccessView> uav;
      UINT elements = 0;
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

      bool CreateTyped(ID3D11Device* device, DXGI_FORMAT new_format, UINT element_size, UINT new_elements)
      {
         if (buffer && format == new_format && elements == new_elements) return true;
         *this = {};
         ListBuffer created;
         const CD3D11_BUFFER_DESC desc((new_elements * element_size + 15) & ~15u, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
         const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_BUFFER, new_format, 0, new_elements);
         const CD3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc(D3D11_UAV_DIMENSION_BUFFER, new_format, 0, new_elements);
         if (FAILED(device->CreateBuffer(&desc, nullptr, &created.buffer)) || FAILED(device->CreateShaderResourceView(created.buffer.get(), &srv_desc, &created.srv)) || FAILED(device->CreateUnorderedAccessView(created.buffer.get(), &uav_desc, &created.uav))) return false;
         created.elements = new_elements;
         created.format = new_format;
         *this = std::move(created);
         return true;
      }

      // Starts with zeros
      bool CreateStructured(ID3D11Device* device, UINT element_size, UINT new_elements)
      {
         if (buffer) return true;
         ListBuffer created;
         const CD3D11_BUFFER_DESC desc(new_elements * element_size, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, element_size);
         const std::vector<uint8_t> zeros(desc.ByteWidth);
         const D3D11_SUBRESOURCE_DATA data = { zeros.data() };
         if (FAILED(device->CreateBuffer(&desc, &data, &created.buffer)) || FAILED(device->CreateShaderResourceView(created.buffer.get(), nullptr, &created.srv)) || FAILED(device->CreateUnorderedAccessView(created.buffer.get(), nullptr, &created.uav))) return false;
         created.elements = new_elements;
         *this = std::move(created);
         return true;
      }

      // Can take a copy of a constant buffer with this size, for "ByteAddressBuffer"
      bool CreateRaw(ID3D11Device* device, UINT bytes)
      {
         if (buffer && elements == bytes / 4) return true;
         *this = {};
         ListBuffer created;
         const CD3D11_BUFFER_DESC desc(bytes, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
         const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(created.buffer.get(), DXGI_FORMAT_R32_TYPELESS, 0, bytes / 4, D3D11_BUFFEREX_SRV_FLAG_RAW);
         const CD3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc(created.buffer.get(), DXGI_FORMAT_R32_TYPELESS, 0, bytes / 4, D3D11_BUFFER_UAV_FLAG_RAW);
         if (FAILED(device->CreateBuffer(&desc, nullptr, &created.buffer)) || FAILED(device->CreateShaderResourceView(created.buffer.get(), &srv_desc, &created.srv)) || FAILED(device->CreateUnorderedAccessView(created.buffer.get(), &uav_desc, &created.uav))) return false;
         created.elements = bytes / 4;
         *this = std::move(created);
         return true;
      }
   };

   struct Settings // The same as in the shader
   {
      float effect_strength;
      float emission_strength;
      float delta_time;
      uint32_t has_emitters;
      uint32_t reset_history;
      uint32_t game_lights;
      uint32_t game_spots;
      uint32_t scene_offset;
   };

   struct Light // The same as in the shader
   {
      float position[3], size, flux[3], hold, normal[3], retired;
   };
   static_assert(sizeof(Settings) == 32 && sizeof(Light) == light_size);

   struct SoftSettings // cb10 of the patched shaders, see "PatchEffectCode"
   {
      float to_depth[2];        // The game's "vDDot.xw"
      float character_distance; // Where the stencil has "character_bit"
      float scene_distance;     // Everywhere else
      float strength;
      uint32_t character_bit;   // 0 if this depth buffer doesn't know the characters
      float unused[2];
   };
   static_assert(sizeof(SoftSettings) == 32);

   // Except for "patched", "batch_context" and "copies", only the thread that owns the frame uses it
   struct DeviceState
   {
      PerVariant<com_ptr<ID3D11PixelShader>> patched;
      PerVariant<std::atomic<uint8_t>> patched_state = {}; // 0: not created, 1: in the works or failed, 2: there

      struct Blend
      {
         com_ptr<ID3D11BlendState> original; // Keeps the address from being used again
         com_ptr<ID3D11BlendState> ours;
      };
      std::vector<Blend> blends;

      // The layer of the effects, and what is next to it
      com_ptr<ID3D11RenderTargetView> layer_rtv; // Only until the end of the frame
      com_ptr<ID3D11Texture2D> layer;
      com_ptr<ID3D11ShaderResourceView> layer_srv;
      com_ptr<ID3D11Texture2D> moments;
      com_ptr<ID3D11RenderTargetView> moments_rtv;
      com_ptr<ID3D11ShaderResourceView> moments_srv;

      // There are up to 1700 effects in a row. What the first one binds stays until something else is drawn
      std::atomic<ID3D11DeviceContext*> batch_context = nullptr;
      com_ptr<ID3D11PixelShader> batch_original_shader;
      com_ptr<ID3D11PixelShader> batch_shader;
      com_ptr<ID3D11BlendState> batch_original_blend;
      com_ptr<ID3D11BlendState> batch_blend;

      // Soft particles. While the depth buffer is an input as well, it is bound with a view that can't write. That also stays until something needs the game's own
      struct DepthTexture
      {
         com_ptr<ID3D11Resource> texture; // Keeps the address from being used again
         com_ptr<ID3D11DepthStencilView> read_only; // Null if this one can't be used
         com_ptr<ID3D11ShaderResourceView> depth, stencil; // The second one can be missing
         UINT width = 0;
         uint64_t last_frame = 0;
      };
      std::vector<DepthTexture> depth_textures;
      bool soft_bound = false;
      com_ptr<ID3D11DepthStencilView> batch_original_dsv, batch_dsv;
      com_ptr<ID3D11ShaderResourceView> batch_original_srvs[2];
      com_ptr<ID3D11Buffer> batch_original_constants;
      com_ptr<ID3D11Buffer> soft_constants;
      SoftSettings soft_settings = {};
      bool soft_settings_written = false; // In this frame
      float to_depth[2] = {};
      UINT scene_width = 0;
      uint64_t frame = 1000, to_depth_frame = 0; // The second one: when "to_depth" was read
      bool scene_drawn = false;

      // What the last states of the game do. Let go at the end of the frame
      com_ptr<ID3D11BlendState> known_blend;
      com_ptr<ID3D11DepthStencilState> known_depth_state;
      bool fades_with_alpha = false, tests_depth = false, writes_depth = false;

      com_ptr<ID3D11Buffer> settings;
      com_ptr<ID3D11SamplerState> linear_clamp;
      com_ptr<ID3D11Texture2D> exposure;
      com_ptr<ID3D11ShaderResourceView> exposure_srv;
      ListBuffer scene; // Constants of "ds-cll"
      uint32_t scene_offset = 0;
      ListBuffer emitters, lights;

      // The depth buffer that the deferred lighting reads, and our view of its stencil
      com_ptr<ID3D11Resource> depth;
      com_ptr<ID3D11ShaderResourceView> stencil_srv;

      // The light culling with our lights
      ListBuffer frame_lights; // The lights of the last frame. Those of the surfaces are updated before the lists for the lighting are made, and these have to match the culling
      Settings frame_settings = {};
      ListBuffer clc_constants, new_constants;
      com_ptr<ID3D11Buffer> culling_constants;
      ListBuffer culling_positions, culling_spots, indices, counter;
      ListBuffer positions, attributes, types, spot_attributes, spot_types;
      com_ptr<ID3D11Resource> game_indices, game_positions; // Those of this frame
      com_ptr<ID3D11ShaderResourceView> game_lists[list_count]; // What our lists of this frame replace
      UINT game_lights = 0, game_spots = 0;

      // Copies of the lights for the statistics. Written by the thread that records, read by the one that presents
      com_ptr<ID3D11Buffer> copies[3];
      std::atomic<uint32_t> copy_count = 0;
      std::atomic<bool> surfaces_lit = true; // Whether the newest copy that was read has a light of a surface. The culling shader leaves out what isn't lit

      std::atomic<DWORD> owner = 0; // Thread that records this frame
      uint32_t frame_draws = 0, frame_swaps = 0;
      uint32_t idle_frames = 0, idle_effect_frames = 0;
      uint64_t scene_frame = 1000, last_effects_frame = 0, last_update_frame = 0, last_emission_frame = 0, first_emission_frame = 0;
      double last_effects = -1e9, last_update = -1e9, last_emission = -1e9;
      bool scene_known = false, captured = false, layer_rejected = false, emission_captured = false, statistics_copied = false;
      bool moments_skipped_this_frame = false;
      bool culled = false, lists_ready = false, lists_failed = false;
      bool scene_changed_effects = false, scene_changed_emission = false;
   };

   // Forces immediate light history reset on floor/map transitions or hard camera cuts
   inline void NotifySceneChanged(DeviceState& state)
   {
      state.scene_changed_effects = true;
      state.scene_changed_emission = true;
   }

   // Steady-state 30 Hz interleaving of heavy 4K tile reductions (even frames = world emission, odd frames = effect moments),
   // while always capturing immediately on frame 1 / after idle (and during snapshots) and keeping 60 Hz lighting & SoftParticles!
   inline bool ShouldCaptureEffectsThisFrame(const DeviceState& state)
   {
#if DEVELOPMENT
      if (FrameSnapshot::IsRecording()) return true;
#endif
      return state.last_update_frame == 0 || (state.scene_frame - state.last_update_frame) >= 2 || (state.scene_frame & 1u) != 0u;
   }

   inline bool ShouldCaptureEmissionThisFrame(const DeviceState& state)
   {
#if DEVELOPMENT
      if (FrameSnapshot::IsRecording()) return true;
#endif
      return state.last_emission_frame == 0 || (state.scene_frame - state.last_emission_frame) >= 2 || (state.scene_frame & 1u) == 0u;
   }

   inline double GetSeconds()
   {
      return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
   }

   inline bool Own(DeviceState& state)
   {
      const DWORD thread = GetCurrentThreadId();
      DWORD owner = state.owner.load(std::memory_order_relaxed);
      return owner == thread || (owner == 0 && state.owner.compare_exchange_strong(owner, thread, std::memory_order_acq_rel));
   }

   inline void RegisterShaders()
   {
      constexpr auto cs = reshade::api::pipeline_subobject_type::compute_shader;
      native_shaders_definitions.emplace(CompileTimeStringHash("BR VFX Tiles"), ShaderDefinition{ "Luma_BR_VfxLights", cs, nullptr, "main", { { "VFX_PASS", "0" }, { "VFX_EMISSION", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR VFX Lights"), ShaderDefinition{ "Luma_BR_VfxLights", cs, nullptr, "main", { { "VFX_PASS", "1" }, { "VFX_EMISSION", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR VFX Emission Tiles"), ShaderDefinition{ "Luma_BR_VfxLights", cs, nullptr, "main", { { "VFX_PASS", "0" }, { "VFX_EMISSION", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR VFX Emission Lights"), ShaderDefinition{ "Luma_BR_VfxLights", cs, nullptr, "main", { { "VFX_PASS", "1" }, { "VFX_EMISSION", "1" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR VFX Culling"), ShaderDefinition{ "Luma_BR_VfxLights", cs, nullptr, "main", { { "VFX_PASS", "2" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR VFX Lists"), ShaderDefinition{ "Luma_BR_VfxLights", cs, nullptr, "main", { { "VFX_PASS", "3" } } });
   }

   // Puts the game's compute state back when it goes out of scope. The number of slots is what our shaders use
   struct ComputeScope
   {
      static constexpr UINT srv_count = 8, uav_count = 5;
      explicit ComputeScope(ID3D11DeviceContext* new_context) : context(new_context)
      {
         context->CSGetShader(&shader, nullptr, nullptr);
         context->CSGetConstantBuffers(0, 1, &constants);
         context->CSGetSamplers(0, 1, &sampler);
         context->CSGetShaderResources(0, srv_count, &srvs[0]);
         context->CSGetUnorderedAccessViews(0, uav_count, &uavs[0]);
      }
      ~ComputeScope()
      {
         Unbind();
         ID3D11UnorderedAccessView* uav_pointers[uav_count];
         ID3D11ShaderResourceView* srv_pointers[srv_count];
         for (UINT i = 0; i < uav_count; i++) uav_pointers[i] = uavs[i].get();
         for (UINT i = 0; i < srv_count; i++) srv_pointers[i] = srvs[i].get();
         context->CSSetUnorderedAccessViews(0, uav_count, uav_pointers, keep_counts);
         context->CSSetShaderResources(0, srv_count, srv_pointers);
         ID3D11Buffer* const buffer = constants.get();
         context->CSSetConstantBuffers(0, 1, &buffer);
         ID3D11SamplerState* const state = sampler.get();
         context->CSSetSamplers(0, 1, &state);
         context->CSSetShader(shader.get(), nullptr, 0);
      }
      ComputeScope(const ComputeScope&) = delete;

      void Unbind() const
      {
         ID3D11UnorderedAccessView* const no_uavs[uav_count] = {};
         ID3D11ShaderResourceView* const no_srvs[srv_count] = {};
         context->CSSetUnorderedAccessViews(0, uav_count, no_uavs, keep_counts);
         context->CSSetShaderResources(0, srv_count, no_srvs);
      }

      void Run(ID3D11ComputeShader* new_shader, const std::array<ID3D11ShaderResourceView*, srv_count>& new_srvs, const std::array<ID3D11UnorderedAccessView*, uav_count>& new_uavs, UINT x, UINT y) const
      {
         Unbind(); // What one pass writes, the next one reads
         context->CSSetUnorderedAccessViews(0, uav_count, new_uavs.data(), keep_counts);
         context->CSSetShaderResources(0, srv_count, new_srvs.data());
         context->CSSetShader(new_shader, nullptr, 0);
         context->Dispatch(x, y, 1);
      }

      static constexpr UINT keep_counts[uav_count] = { UINT(-1), UINT(-1), UINT(-1), UINT(-1), UINT(-1) };
      ID3D11DeviceContext* const context;
      com_ptr<ID3D11ComputeShader> shader;
      com_ptr<ID3D11Buffer> constants;
      com_ptr<ID3D11SamplerState> sampler;
      com_ptr<ID3D11ShaderResourceView> srvs[srv_count];
      com_ptr<ID3D11UnorderedAccessView> uavs[uav_count];
   };

   inline bool SetSettings(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state, const Settings& settings)
   {
      if (!state.settings)
      {
         const CD3D11_BUFFER_DESC desc(sizeof(Settings), D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(device->CreateBuffer(&desc, nullptr, &state.settings))) return false;
      }
      context->UpdateSubresource(state.settings.get(), 0, nullptr, &settings, 0, 0);
      return true;
   }

   inline UINT GetByteWidth(ID3D11Buffer* buffer)
   {
      D3D11_BUFFER_DESC desc;
      buffer->GetDesc(&desc);
      return desc.ByteWidth;
   }

   // The whole buffer, into one that a shader can read as raw data
   inline bool CopyConstants(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Buffer* source, UINT needed, ListBuffer& copy)
   {
      if (!source) return false;
      const UINT bytes = GetByteWidth(source);
      if (bytes < needed || bytes % 4 != 0 || !copy.CreateRaw(device, bytes)) return false;
      context->CopyResource(copy.buffer.get(), source);
      return true;
   }

   // ---------------------------------------------------------------- 1. Effects

   inline ID3D11PixelShader* GetEffectShader(ID3D11Device* device, DeviceState& state, uint32_t index, uint32_t variant, bool* created = nullptr)
   {
      auto& progress = state.patched_state[index][variant - 1];
      auto& shader = state.patched[index][variant - 1];
      uint8_t expected = progress.load(std::memory_order_acquire);
      if (expected == 2) return shader.get();
      if (expected != 0 || patched_ready[index][variant - 1].load(std::memory_order_acquire) != 2) return nullptr;
      if (!progress.compare_exchange_strong(expected, uint8_t(1), std::memory_order_acq_rel)) return nullptr;
      const auto& code = patched_code[index][variant - 1];
      if (FAILED(device->CreatePixelShader(code.data(), code.size(), nullptr, &shader)))
      {
         vfx_failed_shaders++;
         return nullptr;
      }
      progress.store(2, std::memory_order_release);
      if (created) *created = true;
      return shader.get();
   }

   // On the thread that presents, after a frame: counts the lights in the oldest copy. If the graphics card isn't done with it, the numbers stay as they are
   inline void ReadStatistics(ID3D11Device* device, DeviceState& state)
   {
      const uint32_t count = state.copy_count.load(std::memory_order_acquire);
      if (count < std::size(state.copies)) return;
      ID3D11Buffer* const copy = state.copies[count % std::size(state.copies)].get();
      com_ptr<ID3D11DeviceContext> context;
      device->GetImmediateContext(&context);
      D3D11_MAPPED_SUBRESOURCE mapped;
      if (!context || FAILED(context->Map(copy, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) return;
      std::array<Light, light_count> lights;
      std::memcpy(lights.data(), mapped.pData, sizeof(lights));
      context->Unmap(copy, 0);
      uint32_t effects = 0, surfaces = 0, spots = 0;
      bool surfaces_lit = false;
      for (UINT i = 0; i < light_count; i++)
      {
         const Light& light = lights[i];
         if (i >= effect_light_count && (light.flux[0] != 0.f || light.flux[1] != 0.f || light.flux[2] != 0.f)) surfaces_lit = true;
         if (!(light.flux[0] * 0.2126f + light.flux[1] * 0.7152f + light.flux[2] * 0.0722f > 0.5f)) continue;
         if (i < effect_light_count) effects++;
         else surfaces++;
         if (i >= effect_light_count && std::hypot(light.normal[0], light.normal[1], light.normal[2]) > 0.5f) spots++;
      }
      state.surfaces_lit.store(surfaces_lit, std::memory_order_relaxed);
      active_effect_lights.store(strength > 0.f ? effects : 0, std::memory_order_relaxed);
      active_emissive_lights.store(emissive_enabled && emissive_strength > 0.f ? surfaces : 0, std::memory_order_relaxed);
      active_spot_lights.store(emissive_enabled && emissive_strength > 0.f ? spots : 0, std::memory_order_relaxed);
      injected_light_count.store(active_effect_lights.load(std::memory_order_relaxed) + active_emissive_lights.load(std::memory_order_relaxed), std::memory_order_relaxed);
   }

   // Creates the patched shaders ahead of their first draw. Returns how many it did
   inline uint32_t WarmupPendingShaders(ID3D11Device* device, DeviceState& state, uint32_t max_per_call = 4)
   {
      uint32_t count = 0;
      if (enabled) ReadStatistics(device, state);
      const bool wanted[variant_count] = { enabled, soft_particles && !enabled, soft_particles && enabled };
      for (uint32_t i = 0; i < effect_count * variant_count && count < max_per_call; i++)
      {
         const uint32_t index = i / variant_count, variant = i % variant_count + 1;
         if (!wanted[variant - 1] || state.patched_state[index][variant - 1].load(std::memory_order_relaxed) != 0 || patched_ready[index][variant - 1].load(std::memory_order_relaxed) != 2) continue;
         bool created = false;
         GetEffectShader(device, state, index, variant, &created);
         if (created) count++;
      }
      return count;
   }

   // The second target blends like the first one
   inline ID3D11BlendState* GetBlend(ID3D11Device* device, DeviceState& state, ID3D11BlendState* original)
   {
      for (const DeviceState::Blend& blend : state.blends)
         if (blend.original == original) return blend.ours.get();
      if (state.blends.size() >= 64) state.blends.clear(); // The game has 3 for its effects
      D3D11_BLEND_DESC desc = CD3D11_BLEND_DESC(CD3D11_DEFAULT());
      if (original) original->GetDesc(&desc);
      desc.IndependentBlendEnable = TRUE;
      desc.RenderTarget[1] = desc.RenderTarget[0];
      // state.moments uses alpha-less R11G11B10_FLOAT (half ROP bandwidth); sanitize DEST_ALPHA blends if any ever appear
      const auto sanitize_blend = [](D3D11_BLEND b) {
         if (b == D3D11_BLEND_DEST_ALPHA) return D3D11_BLEND_ONE;
         if (b == D3D11_BLEND_INV_DEST_ALPHA) return D3D11_BLEND_ZERO;
         return b;
      };
      desc.RenderTarget[1].SrcBlend = sanitize_blend(desc.RenderTarget[1].SrcBlend);
      desc.RenderTarget[1].DestBlend = sanitize_blend(desc.RenderTarget[1].DestBlend);
      desc.RenderTarget[1].SrcBlendAlpha = sanitize_blend(desc.RenderTarget[1].SrcBlendAlpha);
      desc.RenderTarget[1].DestBlendAlpha = sanitize_blend(desc.RenderTarget[1].DestBlendAlpha);
      desc.RenderTarget[1].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
      for (UINT i = 2; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) desc.RenderTarget[i] = desc.RenderTarget[0];
      DeviceState::Blend blend;
      blend.original = original;
      if (FAILED(device->CreateBlendState(&desc, &blend.ours))) return nullptr;
      state.blends.push_back(blend);
      return blend.ours.get();
   }

   // Always before the depth buffer can be written again, or Direct3D would take it out of the inputs itself
   inline void UnbindSoftInputs(ID3D11DeviceContext* context, DeviceState& state)
   {
      ID3D11ShaderResourceView* const srvs[2] = { state.batch_original_srvs[0].get(), state.batch_original_srvs[1].get() };
      context->PSSetShaderResources(soft_depth_slot, 2, srvs);
      ID3D11Buffer* const buffer = state.batch_original_constants.get();
      context->PSSetConstantBuffers(soft_constants_slot, 1, &buffer);
      state.batch_original_srvs[0] = nullptr;
      state.batch_original_srvs[1] = nullptr;
      state.batch_original_constants = nullptr;
      state.batch_original_dsv = nullptr;
      state.batch_dsv = nullptr;
      state.soft_bound = false;
   }

   // Puts back what is still bound from the last effect. The game might have changed it already
   inline void EndBatch(ID3D11DeviceContext* context, DeviceState& state)
   {
      com_ptr<ID3D11RenderTargetView> rtvs[2];
      com_ptr<ID3D11DepthStencilView> dsv;
      context->OMGetRenderTargets(2, &rtvs[0], &dsv);
      bool set_targets = rtvs[1] && rtvs[1] == state.moments_rtv;
      if (state.soft_bound)
      {
         if (dsv == state.batch_dsv)
         {
            dsv = state.batch_original_dsv;
            set_targets = true;
         }
         UnbindSoftInputs(context, state);
      }
      if (set_targets)
      {
         if (rtvs[1] == state.moments_rtv) rtvs[1] = nullptr;
         ID3D11RenderTargetView* const targets[] = { rtvs[0].get(), rtvs[1].get() };
         context->OMSetRenderTargets(rtvs[1] ? 2 : 1, targets, dsv.get());
      }
      com_ptr<ID3D11BlendState> blend;
      float factor[4];
      UINT mask;
      context->OMGetBlendState(&blend, factor, &mask);
      if (blend && blend == state.batch_blend) context->OMSetBlendState(state.batch_original_blend.get(), factor, mask);
      com_ptr<ID3D11PixelShader> shader;
      context->PSGetShader(&shader, nullptr, nullptr);
      if (shader && shader == state.batch_shader) context->PSSetShader(state.batch_original_shader.get(), nullptr, 0);
      state.batch_blend = nullptr;
      state.batch_original_blend = nullptr;
      state.batch_shader = nullptr;
      state.batch_original_shader = nullptr;
      state.batch_context.store(nullptr, std::memory_order_release);
   }

   // The first effect of the frame decides which texture is the layer
   inline bool SetLayer(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state, ID3D11RenderTargetView* rtv)
   {
      D3D11_RENDER_TARGET_VIEW_DESC view;
      rtv->GetDesc(&view);
      com_ptr<ID3D11Resource> resource;
      rtv->GetResource(&resource);
      com_ptr<ID3D11Texture2D> texture;
      if (view.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || view.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || view.Texture2D.MipSlice != 0 || FAILED(resource->QueryInterface(&texture))) return false;
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || desc.Width < 64 || desc.Height < 64 || !(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE)) return false;
      if (state.layer != texture || !state.layer_srv)
      {
         state.layer = nullptr;
         state.layer_srv = nullptr;
         const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 1);
         if (FAILED(device->CreateShaderResourceView(texture.get(), &srv_desc, &state.layer_srv))) return false;
         state.layer = texture;
      }
      D3D11_TEXTURE2D_DESC moments = {};
      if (state.moments) state.moments->GetDesc(&moments);
      if (!state.moments_srv || !state.moments_rtv || moments.Width != desc.Width || moments.Height != desc.Height)
      {
         state.moments = nullptr;
         state.moments_rtv = nullptr;
         state.moments_srv = nullptr;
         const CD3D11_TEXTURE2D_DESC new_desc(DXGI_FORMAT_R16G16B16A16_FLOAT, desc.Width, desc.Height, 1, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
         if (FAILED(device->CreateTexture2D(&new_desc, nullptr, &state.moments)) || FAILED(device->CreateRenderTargetView(state.moments.get(), nullptr, &state.moments_rtv)) || FAILED(device->CreateShaderResourceView(state.moments.get(), nullptr, &state.moments_srv)))
         {
            state.moments_rtv = nullptr;
            status = Status::out_of_memory;
            return false;
         }
      }
      constexpr float clear[4] = { 0.f, 0.f, 0.f, 1.f };
      context->ClearRenderTargetView(state.moments_rtv.get(), clear);
      state.layer_rtv = rtv;
      return true;
   }

   // How depth becomes distance, at the draw of the deferred lighting. The last column of its "mP2W" is 1 / distance, whatever the camera and its near plane are: the same numbers as "vDDot" in the effects
   inline void CaptureProjection(ID3D11DeviceContext* context, DeviceState& state, bool rr)
   {
      if ((state.scene_drawn && (rr || state.to_depth_frame == state.frame)) || !Own(state)) return;
      state.scene_drawn = true;
      D3D11_VIEWPORT viewport = {};
      UINT viewports = 1;
      context->RSGetViewports(&viewports, &viewport);
      state.scene_width = viewports != 0 ? UINT(viewport.Width) : 0;
      com_ptr<ID3D11Buffer> constants;
      context->PSGetConstantBuffers(0, 1, &constants);
      constexpr size_t matrix = 208, matrix_end = matrix + 64;
      const size_t offset = rr ? scene_rr_offset : 0;
      float values[(scene_rr_offset + matrix_end) / sizeof(float)];
      if (!ConstantWatch::Get(constants.get(), offset + matrix_end, values)) return; // Then those of the last frame are still good
      const float* const to_world = values + (offset + matrix) / sizeof(float);
      const float scale = to_world[2 * 4 + 3], bias = to_world[3 * 4 + 3];
      if (!std::isfinite(scale) || !std::isfinite(bias) || !((std::max)(bias, scale + bias) > 0.f)) return;
      state.to_depth[0] = scale;
      state.to_depth[1] = bias;
      state.to_depth_frame = state.frame;
   }

   // The views of the depth buffer that is bound, in whatever size the effects are drawn. Null if it can't be read
   inline DeviceState::DepthTexture* GetDepthTexture(ID3D11Device* device, DeviceState& state, ID3D11DepthStencilView* dsv)
   {
      com_ptr<ID3D11Resource> resource;
      dsv->GetResource(&resource);
      for (auto& known : state.depth_textures)
      {
         if (known.texture != resource) continue;
         known.last_frame = state.frame;
         return known.read_only ? &known : nullptr;
      }
      DeviceState::DepthTexture views;
      views.texture = resource;
      views.last_frame = state.frame;
      com_ptr<ID3D11Texture2D> texture;
      D3D11_TEXTURE2D_DESC desc = {};
      if (SUCCEEDED(resource->QueryInterface(&texture))) texture->GetDesc(&desc);
      constexpr UINT flags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
      if ((desc.BindFlags & flags) == flags && desc.SampleDesc.Count == 1 && desc.ArraySize == 1 && desc.MipLevels == 1)
      {
         DXGI_FORMAT target = DXGI_FORMAT_UNKNOWN, depth = DXGI_FORMAT_UNKNOWN, stencil = DXGI_FORMAT_UNKNOWN;
         switch (desc.Format)
         {
         case DXGI_FORMAT_R32G8X24_TYPELESS: target = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; depth = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; stencil = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT; break;
         case DXGI_FORMAT_R24G8_TYPELESS: target = DXGI_FORMAT_D24_UNORM_S8_UINT; depth = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; stencil = DXGI_FORMAT_X24_TYPELESS_G8_UINT; break;
         case DXGI_FORMAT_R32_TYPELESS: target = DXGI_FORMAT_D32_FLOAT; depth = DXGI_FORMAT_R32_FLOAT; break;
         case DXGI_FORMAT_R16_TYPELESS: target = DXGI_FORMAT_D16_UNORM; depth = DXGI_FORMAT_R16_UNORM; break;
         default: break;
         }
         if (target != DXGI_FORMAT_UNKNOWN)
         {
            const CD3D11_DEPTH_STENCIL_VIEW_DESC dsv_desc(D3D11_DSV_DIMENSION_TEXTURE2D, target, 0, 0, 0, stencil != DXGI_FORMAT_UNKNOWN ? D3D11_DSV_READ_ONLY_DEPTH | D3D11_DSV_READ_ONLY_STENCIL : D3D11_DSV_READ_ONLY_DEPTH);
            const CD3D11_SHADER_RESOURCE_VIEW_DESC depth_desc(D3D11_SRV_DIMENSION_TEXTURE2D, depth, 0, 1), stencil_desc(D3D11_SRV_DIMENSION_TEXTURE2D, stencil, 0, 1);
            if (stencil != DXGI_FORMAT_UNKNOWN) device->CreateShaderResourceView(resource.get(), &stencil_desc, &views.stencil);
            if (FAILED(device->CreateShaderResourceView(resource.get(), &depth_desc, &views.depth)) || FAILED(device->CreateDepthStencilView(resource.get(), &dsv_desc, &views.read_only))) views.read_only = nullptr;
         }
         views.width = desc.Width;
      }
      state.depth_textures.push_back(std::move(views));
      return state.depth_textures.back().read_only ? &state.depth_textures.back() : nullptr;
   }

   inline bool WriteSoftSettings(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state, const DeviceState::DepthTexture& depth)
   {
      if (!state.soft_constants)
      {
         const CD3D11_BUFFER_DESC desc(sizeof(SoftSettings), D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(device->CreateBuffer(&desc, nullptr, &state.soft_constants))) return false;
      }
      SoftSettings settings = {};
      settings.to_depth[0] = state.to_depth[0];
      settings.to_depth[1] = state.to_depth[1];
      settings.character_distance = std::clamp(soft_particle_char_cm, 1.f, 20.f);
      settings.scene_distance = std::clamp(soft_particle_scene_cm, 2.f, 60.f);
      settings.strength = std::clamp(soft_particle_strength, 0.f, 1.f);
      // Effects that fill the screen are drawn at half the size, with a depth buffer of their own. It doesn't know the characters, so everything gets a distance in between
      if (depth.stencil && depth.width >= state.scene_width) settings.character_bit = 2;
      else settings.scene_distance = std::sqrt(settings.character_distance * settings.scene_distance);
      if (state.soft_settings_written && std::memcmp(&settings, &state.soft_settings, sizeof(settings)) == 0) return true;
      context->UpdateSubresource(state.soft_constants.get(), 0, nullptr, &settings, 0, 0);
      state.soft_settings = settings;
      state.soft_settings_written = true;
      return true;
   }

   // With an alpha of 0, nothing may be left of the draw. All blending that the game uses for effects is like that: SRC_ALPHA with ONE or INV_SRC_ALPHA
   inline bool FadesWithAlpha(DeviceState& state, ID3D11BlendState* blend)
   {
      if (!blend) return false;
      if (state.known_blend == blend) return state.fades_with_alpha;
      D3D11_BLEND_DESC desc;
      blend->GetDesc(&desc);
      const D3D11_RENDER_TARGET_BLEND_DESC& target = desc.RenderTarget[0];
      state.fades_with_alpha = target.BlendEnable && target.SrcBlend == D3D11_BLEND_SRC_ALPHA && (target.DestBlend == D3D11_BLEND_ONE || target.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
         && (target.BlendOp == D3D11_BLEND_OP_ADD || target.BlendOp == D3D11_BLEND_OP_REV_SUBTRACT);
      state.known_blend = blend;
      return state.fades_with_alpha;
   }

   // Sets "tests_depth" and "writes_depth", the second one for the stencil too
   inline void ReadDepthState(ID3D11DeviceContext* context, DeviceState& state)
   {
      com_ptr<ID3D11DepthStencilState> depth_state;
      context->OMGetDepthStencilState(&depth_state, nullptr);
      if (depth_state && depth_state == state.known_depth_state) return;
      D3D11_DEPTH_STENCIL_DESC desc = CD3D11_DEPTH_STENCIL_DESC(CD3D11_DEFAULT());
      if (depth_state) depth_state->GetDesc(&desc);
      const auto Keeps = [](const D3D11_DEPTH_STENCILOP_DESC& face) { return face.StencilFailOp == D3D11_STENCIL_OP_KEEP && face.StencilDepthFailOp == D3D11_STENCIL_OP_KEEP && face.StencilPassOp == D3D11_STENCIL_OP_KEEP; };
      state.tests_depth = desc.DepthEnable;
      state.writes_depth = (desc.DepthEnable && desc.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO) || (desc.StencilEnable && desc.StencilWriteMask != 0 && !(Keeps(desc.FrontFace) && Keeps(desc.BackFace)));
      state.known_depth_state = depth_state;
   }

   // Binds what the draw needs: the second target with the blending for both, the depth buffer as an input, and the shader for that. Or only what the game changed since the last effect
   inline void OnEffectDraw(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state, uint32_t index, uint32_t vs_hash)
   {
      const bool capture_moments = ShouldCaptureEffectsThisFrame(state);
      if (enabled && !capture_moments) state.moments_skipped_this_frame = true;
      bool moments = enabled && capture_moments && !state.captured && !state.layer_rejected && state.scene_known; // Without the lighting of a scene there is nothing to light
      bool soft = soft_particles && state.scene_drawn && state.frame - state.to_depth_frame <= 60 && patched_ready[index][variant_soft - 1].load(std::memory_order_acquire) == 2;
      const bool in_batch = state.batch_context.load(std::memory_order_relaxed) == context;
      if ((!moments && !soft && !in_batch) || !Own(state)) return;
      if (moments && !GetEffectShader(device, state, index, variant_moments)) moments = false;
      if (soft && IsMeshVertexShader(vs_hash))
      {
         soft = false;
         soft_particle_mesh_skipped.fetch_add(1, std::memory_order_relaxed);
      }
      else if (vs_hash == 0) soft = false; // Unknown

      com_ptr<ID3D11RenderTargetView> rtvs[2];
      com_ptr<ID3D11DepthStencilView> dsv;
      context->OMGetRenderTargets(2, &rtvs[0], &dsv);
      if (!rtvs[0] || !dsv || (rtvs[1] && rtvs[1] != state.moments_rtv))
      {
         if (in_batch) EndBatch(context, state);
         return;
      }
      if (state.soft_bound && dsv != state.batch_dsv) UnbindSoftInputs(context, state); // The game has set its targets again
      const bool was_soft = state.soft_bound;

      if (moments && state.layer_rtv && rtvs[0] != state.layer_rtv) moments = false;
      if (moments && !state.layer_rtv && !SetLayer(device, context, state, rtvs[0].get()))
      {
         state.layer_rejected = true;
         if (status.load(std::memory_order_relaxed) != Status::out_of_memory) status = Status::unknown_layer;
         moments = false;
      }

      com_ptr<ID3D11BlendState> blend;
      float factor[4];
      UINT mask;
      context->OMGetBlendState(&blend, factor, &mask);
      const bool blend_is_ours = state.batch_blend && blend == state.batch_blend;
      const com_ptr<ID3D11BlendState> original_blend = blend_is_ours ? state.batch_original_blend : blend;
      ID3D11BlendState* const moments_blend = !moments ? nullptr : blend_is_ours ? state.batch_blend.get() : GetBlend(device, state, original_blend.get());
      if (!moments_blend) moments = false;

      const DeviceState::DepthTexture* depth = nullptr;
      if (soft || was_soft) ReadDepthState(context, state);
      if (soft)
      {
         soft = state.tests_depth && !state.writes_depth && FadesWithAlpha(state, original_blend.get());
         if (soft && !was_soft) soft = (depth = GetDepthTexture(device, state, dsv.get())) != nullptr && WriteSoftSettings(device, context, state, *depth);
         if (!soft) soft_particle_state_skipped.fetch_add(1, std::memory_order_relaxed);
      }
      ID3D11PixelShader* shader = nullptr;
      if (soft && !(shader = GetEffectShader(device, state, index, moments ? variant_moments | variant_soft : variant_soft))) soft = false;
      if (!shader && moments) shader = GetEffectShader(device, state, index, variant_moments);

      // A draw that doesn't write depth can keep the view that can't, whatever its shader is: up to 1300 effects of both kinds are mixed in one frame
      const bool release = was_soft && !soft && state.writes_depth;
      if (!shader && (!was_soft || release))
      {
         if (in_batch) EndBatch(context, state);
         return;
      }

      ID3D11DepthStencilView* target_dsv = dsv.get();
      com_ptr<ID3D11DepthStencilView> original_dsv;
      const bool bind = soft && !was_soft;
      if (release)
      {
         original_dsv = state.batch_original_dsv;
         target_dsv = original_dsv.get();
         UnbindSoftInputs(context, state); // First this, then the view that can write
      }
      else if (bind) target_dsv = depth->read_only.get(); // First the view that can't write, then the input
      ID3D11RenderTargetView* const second = moments ? state.moments_rtv.get() : nullptr;
      if (bind || release || rtvs[1] != second)
      {
         ID3D11RenderTargetView* const targets[] = { rtvs[0].get(), second };
         context->OMSetRenderTargets(second ? 2 : 1, targets, target_dsv);
      }
      if (bind)
      {
         context->PSGetShaderResources(soft_depth_slot, 2, &state.batch_original_srvs[0]);
         context->PSGetConstantBuffers(soft_constants_slot, 1, &state.batch_original_constants);
         ID3D11ShaderResourceView* const srvs[2] = { depth->depth.get(), depth->stencil.get() };
         context->PSSetShaderResources(soft_depth_slot, 2, srvs);
         ID3D11Buffer* const buffer = state.soft_constants.get();
         context->PSSetConstantBuffers(soft_constants_slot, 1, &buffer);
         state.batch_original_dsv = dsv;
         state.batch_dsv = target_dsv;
         state.soft_bound = true;
      }

      if (moments && !blend_is_ours)
      {
         context->OMSetBlendState(moments_blend, factor, mask);
         state.batch_original_blend = blend;
         state.batch_blend = moments_blend;
      }
      else if (!moments && state.batch_blend)
      {
         if (blend_is_ours) context->OMSetBlendState(original_blend.get(), factor, mask);
         state.batch_original_blend = nullptr;
         state.batch_blend = nullptr;
      }

      com_ptr<ID3D11PixelShader> current;
      context->PSGetShader(&current, nullptr, nullptr);
      const bool shader_is_ours = state.batch_shader && current == state.batch_shader;
      if (!shader_is_ours) state.batch_original_shader = current;
      if (!shader && shader_is_ours) context->PSSetShader(state.batch_original_shader.get(), nullptr, 0);
      else if (shader && current != shader) context->PSSetShader(shader, nullptr, 0);
      state.batch_shader = shader;
      if (!shader) state.batch_original_shader = nullptr;

      state.batch_context.store(context, std::memory_order_release);
      if (moments) state.frame_draws++;
      if (soft) soft_particle_draws.fetch_add(1, std::memory_order_relaxed);
   }

   // ---------------------------------------------------------------- 2. Lights

   // At the draw of the deferred lighting: where the camera is, and how to get from a pixel to the world
   inline void CaptureScene(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state, bool rr)
   {
      if ((state.scene_known && (rr || state.scene_offset == 0)) || !Own(state)) return; // If there are both, those of "ds-cll": the glow needs them
      com_ptr<ID3D11Buffer> constants;
      context->PSGetConstantBuffers(0, 1, &constants);
      state.scene_offset = rr ? scene_rr_offset : 0;
      state.scene_known = CopyConstants(device, context, constants.get(), scene_constants_size + state.scene_offset, state.scene);
   }

   // At the final composite, for the next frame: the effects are drawn after the exposure, the lighting comes before it
   inline void CaptureExposure(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state)
   {
      if (!state.captured || !Own(state)) return;
      com_ptr<ID3D11ShaderResourceView> srv;
      context->PSGetShaderResources(3, 1, &srv);
      if (!srv) return;
      com_ptr<ID3D11Resource> resource;
      srv->GetResource(&resource);
      com_ptr<ID3D11Texture2D> texture;
      if (FAILED(resource->QueryInterface(&texture))) return;
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      if (desc.Width != 1 || desc.Height != 1 || desc.MipLevels != 1 || desc.ArraySize != 1 || desc.SampleDesc.Count != 1 || (desc.Format != DXGI_FORMAT_R32_FLOAT && desc.Format != DXGI_FORMAT_R16_FLOAT)) return;
      if (state.exposure)
      {
         D3D11_TEXTURE2D_DESC ours;
         state.exposure->GetDesc(&ours);
         if (ours.Format != desc.Format) state.exposure = nullptr;
      }
      if (!state.exposure || !state.exposure_srv)
      {
         state.exposure_srv = nullptr;
         state.exposure = nullptr;
         const CD3D11_TEXTURE2D_DESC new_desc(desc.Format, 1, 1, 1, 1, D3D11_BIND_SHADER_RESOURCE);
         if (FAILED(device->CreateTexture2D(&new_desc, nullptr, &state.exposure)) || FAILED(device->CreateShaderResourceView(state.exposure.get(), nullptr, &state.exposure_srv))) return;
      }
      context->CopyResource(state.exposure.get(), texture.get());
   }

   // Takes the render targets away while their textures are read, and puts them back when it goes out of scope
   struct TargetScope
   {
      explicit TargetScope(ID3D11DeviceContext* new_context) : context(new_context)
      {
         context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
         context->OMSetRenderTargets(0, nullptr, nullptr);
      }
      ~TargetScope()
      {
         ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
         for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) targets[i] = rtvs[i].get();
         context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, dsv.get());
      }
      TargetScope(const TargetScope&) = delete;

      ID3D11DeviceContext* const context;
      com_array<ID3D11RenderTargetView, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvs;
      com_ptr<ID3D11DepthStencilView> dsv;
   };

   // What both kinds of lights need. They are next to each other in one buffer, with one more entry for each. The emitters are only needed for a moment, so they share theirs
   inline bool CreateLights(ID3D11Device* device, DeviceState& state)
   {
      if (!state.linear_clamp)
      {
         const CD3D11_SAMPLER_DESC desc(D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP, 0.f, 1, D3D11_COMPARISON_NEVER, nullptr, 0.f, D3D11_FLOAT32_MAX);
         if (FAILED(device->CreateSamplerState(&desc, &state.linear_clamp))) return false;
      }
      return state.emitters.CreateStructured(device, emitter_size, tiles_x * tiles_y * layers) && state.lights.CreateStructured(device, light_size, light_count + 2);
   }

   // After the lights of this frame were updated, for "ReadStatistics"
   inline void CopyStatistics(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state)
   {
      if (state.statistics_copied) return;
      state.statistics_copied = true;
      const uint32_t count = state.copy_count.load(std::memory_order_relaxed);
      auto& copy = state.copies[count % std::size(state.copies)];
      if (!copy) // Only in the first frames, before the other thread looks at them
      {
         const CD3D11_BUFFER_DESC desc(GetByteWidth(state.lights.buffer.get()), 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
         if (count >= std::size(state.copies) || FAILED(device->CreateBuffer(&desc, nullptr, &copy))) return;
      }
      context->CopyResource(copy.get(), state.lights.buffer.get());
      state.copy_count.store(count + 1, std::memory_order_release);
   }

   // Before the first pass that follows the effects
   inline void OnPostEffectsCapture(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state)
   {
      if (state.captured || !Own(state)) return;
      state.captured = true;
      if (!ShouldCaptureEffectsThisFrame(state))
      {
         state.moments_skipped_this_frame = true;
         return;
      }
      const double now = GetSeconds();
      const bool has_effects = state.frame_draws != 0 && state.layer_rtv && state.scene_known;
      if (has_effects)
      {
         state.last_effects = now;
         state.last_effects_frame = state.scene_frame;
      }
      else if (state.scene_frame - state.last_effects_frame > 90)
      {
         if (!state.layer_rejected) status = state.scene_known ? Status::no_effects : Status::no_scene;
         return;
      }
      if (!state.scene.srv) return;
      const com_ptr<ID3D11ComputeShader> tiles = FindComputeShader(device_data, CompileTimeStringHash("BR VFX Tiles"));
      const com_ptr<ID3D11ComputeShader> gather = FindComputeShader(device_data, CompileTimeStringHash("BR VFX Lights"));
      if (!tiles || !gather)
      {
         status = Status::compiling;
         return;
      }
      const bool scene_reset = state.scene_changed_effects;
      state.scene_changed_effects = false;
      const bool has_history = !scene_reset && state.lights.buffer && state.scene_frame - state.last_update_frame <= 30;
      Settings settings = {};
      settings.delta_time = has_history ? std::clamp(float(now - state.last_update), 0.f, 0.1f) : 1.f / 60.f;
      settings.has_emitters = has_effects;
      settings.reset_history = !has_history;
      settings.scene_offset = state.scene_offset;
      if (!CreateLights(device, state) || !SetSettings(device, context, state, settings))
      {
         status = Status::out_of_memory;
         return;
      }

      // The layer can still be the target of the draw that comes next
      const TargetScope targets(context);
      {
         const ComputeScope scope(context);
         ID3D11Buffer* const constants = state.settings.get();
         context->CSSetConstantBuffers(0, 1, &constants);
         ID3D11SamplerState* const sampler = state.linear_clamp.get();
         context->CSSetSamplers(0, 1, &sampler);
         if (has_effects) scope.Run(tiles.get(), { state.layer_srv.get(), state.moments_srv.get(), state.scene.srv.get(), state.exposure_srv.get() }, { state.emitters.uav.get() }, tiles_x, tiles_y);
         scope.Run(gather.get(), { state.emitters.srv.get(), nullptr, state.scene.srv.get() }, { state.lights.uav.get() }, 1, 1);
      }
      state.last_update = now;
      state.last_update_frame = state.scene_frame;
      captures++;
      CopyStatistics(device, context, state);
   }

   // The stencil of the depth buffer tells characters from the scene
   inline ID3D11ShaderResourceView* GetStencil(ID3D11Device* device, DeviceState& state, ID3D11ShaderResourceView* depth)
   {
      com_ptr<ID3D11Resource> resource;
      depth->GetResource(&resource);
      if (resource == state.depth) return state.stencil_srv.get();
      state.depth = resource; // Also if the rest fails: then it isn't tried again in every frame
      state.stencil_srv = nullptr;
      com_ptr<ID3D11Texture2D> texture;
      if (FAILED(resource->QueryInterface(&texture))) return nullptr;
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      const DXGI_FORMAT format = desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : desc.Format == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_X24_TYPELESS_G8_UINT : DXGI_FORMAT_UNKNOWN;
      if (format == DXGI_FORMAT_UNKNOWN || desc.SampleDesc.Count != 1 || desc.ArraySize != 1) return nullptr;
      const CD3D11_SHADER_RESOURCE_VIEW_DESC view(D3D11_SRV_DIMENSION_TEXTURE2D, format, 0, 1);
      if (FAILED(device->CreateShaderResourceView(texture.get(), &view, &state.stencil_srv))) return nullptr;
      return state.stencil_srv.get();
   }

   // At the draw of the deferred lighting, which has the whole GBuffer bound: the lights of glowing surfaces, for the next frame
   inline void CaptureEmission(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state)
   {
      if (!emissive_enabled || emissive_strength <= 0.f || state.emission_captured || !Own(state)) return;
      state.emission_captured = true;
      if (!ShouldCaptureEmissionThisFrame(state)) return;
      if (!state.scene_known || state.scene_offset != 0) return;
      com_ptr<ID3D11ShaderResourceView> inputs[5]; // t4 to t8: depth, albedo, F0 and flags, normal, emission
      context->PSGetShaderResources(4, 5, &inputs[0]);
      for (const auto& input : inputs)
         if (!input) return;
      ID3D11ShaderResourceView* const stencil = GetStencil(device, state, inputs[0].get());
      if (!stencil) return; // Characters would light themselves
      const com_ptr<ID3D11ComputeShader> tiles = FindComputeShader(device_data, CompileTimeStringHash("BR VFX Emission Tiles"));
      const com_ptr<ID3D11ComputeShader> gather = FindComputeShader(device_data, CompileTimeStringHash("BR VFX Emission Lights"));
      if (!tiles || !gather)
      {
         status = Status::compiling;
         return;
      }
      const double now = GetSeconds();
      const bool scene_reset = state.scene_changed_emission;
      state.scene_changed_emission = false;
      const bool has_history = !scene_reset && state.lights.buffer && state.scene_frame - state.last_emission_frame <= 30;
      Settings settings = {};
      settings.delta_time = has_history ? std::clamp(float(now - state.last_emission), 0.f, 0.1f) : 1.f / 60.f;
      settings.has_emitters = 1;
      settings.reset_history = !has_history;
      if (!CreateLights(device, state) || !SetSettings(device, context, state, settings))
      {
         status = Status::out_of_memory;
         return;
      }
      const TargetScope targets(context); // The depth buffer may be bound with its stencil
      {
         const ComputeScope scope(context);
         ID3D11Buffer* const constants = state.settings.get();
         context->CSSetConstantBuffers(0, 1, &constants);
         ID3D11SamplerState* const sampler = state.linear_clamp.get();
         context->CSSetSamplers(0, 1, &sampler);
         scope.Run(tiles.get(), { inputs[1].get(), inputs[2].get(), state.scene.srv.get(), inputs[3].get(), inputs[4].get(), inputs[0].get(), stencil }, { state.emitters.uav.get() }, tiles_x, tiles_y);
         scope.Run(gather.get(), { state.emitters.srv.get(), nullptr, state.scene.srv.get() }, { state.lights.uav.get() }, 1, 1);
      }
      if (!has_history) state.first_emission_frame = state.scene_frame;
      state.last_emission = now;
      state.last_emission_frame = state.scene_frame;
      emission_captures++;
      CopyStatistics(device, context, state);
   }

   // ---------------------------------------------------------------- 3. Lighting

   inline UINT GetUintSize(DXGI_FORMAT format) { return format == DXGI_FORMAT_R16_UINT ? 2 : format == DXGI_FORMAT_R32_UINT ? 4 : 0; }

   inline UINT GetElements(ID3D11ShaderResourceView* srv)
   {
      if (!srv) return 0;
      D3D11_SHADER_RESOURCE_VIEW_DESC desc;
      srv->GetDesc(&desc);
      return desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFER ? desc.Buffer.NumElements : desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX && desc.BufferEx.Flags == 0 ? desc.BufferEx.NumElements : 0;
   }

   // Before the game's own dispatch, which stays as it is: the same again, with our lights and into our buffers
   inline void OnClcDispatch(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state, UINT cluster_count, std::function<void()>* original_dispatch)
   {
      if (!original_dispatch || state.culled || !Own(state)) return;
      com_ptr<ID3D11Buffer> constants;
      com_ptr<ID3D11ShaderResourceView> game_srvs[2]; // Positions of point lights and of spot lights
      com_ptr<ID3D11UnorderedAccessView> uavs[2]; // Indices, counter
      context->CSGetConstantBuffers(0, 1, &constants);
      context->CSGetShaderResources(0, 2, &game_srvs[0]);
      const auto& positions = game_srvs[0];
      context->CSGetUnorderedAccessViews(0, 2, &uavs[0]);
      if (!constants || !positions || !uavs[0] || !uavs[1])
      {
         status = Status::unknown_buffers;
         return;
      }
      com_ptr<ID3D11Resource> resources[3];
      com_ptr<ID3D11Buffer> buffers[3];
      D3D11_BUFFER_DESC buffer_descs[3] = {};
      D3D11_UNORDERED_ACCESS_VIEW_DESC uav_descs[2];
      positions->GetResource(&resources[0]);
      for (UINT i = 0; i < 2; i++)
      {
         uavs[i]->GetResource(&resources[i + 1]);
         uavs[i]->GetDesc(&uav_descs[i]);
      }
      for (UINT i = 0; i < 3; i++)
         if (SUCCEEDED(resources[i]->QueryInterface(&buffers[i]))) buffers[i]->GetDesc(&buffer_descs[i]);
      clc_t0_bytes.store(buffer_descs[0].ByteWidth, std::memory_order_relaxed);
      clc_u0_bytes.store(buffer_descs[1].ByteWidth, std::memory_order_relaxed);
#if DEVELOPMENT
      uint32_t watched[clc_constants_size / 4];
      if (ConstantWatch::Get(constants.get(), sizeof(watched), watched)) orig_light_count.store(watched[12], std::memory_order_relaxed);
#endif
      const bool has_effects = strength > 0.f && state.scene_frame - state.last_update_frame <= 30 && state.scene_frame - state.last_effects_frame <= 90;
      const bool has_emission = emissive_enabled && emissive_strength > 0.f && state.scene_frame - state.last_emission_frame <= 30;
      if (!state.lights.srv || (!has_effects && !has_emission)) return;
      // No effects for a while, and nothing in the picture that glows: our lists would be the same as the game's.
      // The lights are still updated in every frame. What is known about them is a few frames old, so this waits after they started again
      if (!has_effects && state.frame_draws == 0 && !state.surfaces_lit.load(std::memory_order_relaxed) && state.scene_frame - state.first_emission_frame > idle_frames_until_skip)
      {
         idle_culling_frames.fetch_add(1, std::memory_order_relaxed);
         return;
      }

      const UINT game_lights = GetElements(positions.get());
      const UINT game_spots = GetElements(game_srvs[1].get()); // Can be missing, then there are none
      const UINT index_size = GetUintSize(uav_descs[0].Format);
      if (game_lights == 0 || game_lights > max_game_lights || game_spots > max_game_lights || !buffers[1] || !buffers[2] || index_size == 0 || uav_descs[0].ViewDimension != D3D11_UAV_DIMENSION_BUFFER || uav_descs[1].ViewDimension != D3D11_UAV_DIMENSION_BUFFER || uav_descs[1].Buffer.Flags != 0 || GetByteWidth(constants.get()) < clc_constants_size)
      {
         status = Status::unknown_buffers;
         return;
      }
      const com_ptr<ID3D11ComputeShader> shader = FindComputeShader(device_data, CompileTimeStringHash("BR VFX Culling"));
      if (!shader || !FindComputeShader(device_data, CompileTimeStringHash("BR VFX Lists")))
      {
         status = Status::compiling;
         return;
      }

      // Room for all of ours in every cluster, so nothing gets lost that has a place in the original. Each cluster has 4 entries of its own at the start. No light is in both lists at once
      const UINT clusters = cluster_count != 0 ? (std::min)(cluster_count, uav_descs[0].Buffer.NumElements / 4) : uav_descs[0].Buffer.NumElements / 4;
      const UINT index_count = uav_descs[0].Buffer.NumElements + clusters * light_count;
      bool created = index_count < (1u << D3D11_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP)
         && state.indices.CreateTyped(device, uav_descs[0].Format, index_size, index_count)
         && state.culling_positions.CreateTyped(device, DXGI_FORMAT_R32G32B32A32_FLOAT, 16, game_lights + light_count)
         && state.culling_spots.CreateTyped(device, DXGI_FORMAT_R32G32B32A32_FLOAT, 16, game_spots + emission_light_count)
         && state.frame_lights.CreateStructured(device, light_size, light_count + 2)
         && state.new_constants.CreateRaw(device, clc_constants_size);
      if (created && !state.culling_constants)
      {
         const CD3D11_BUFFER_DESC desc(clc_constants_size, D3D11_BIND_CONSTANT_BUFFER);
         created = SUCCEEDED(device->CreateBuffer(&desc, nullptr, &state.culling_constants));
      }
      if (created && (!state.counter.buffer || GetByteWidth(state.counter.buffer.get()) != buffer_descs[2].ByteWidth || state.counter.format != uav_descs[1].Format || state.counter.elements != uav_descs[1].Buffer.NumElements))
      {
         state.counter = {};
         D3D11_BUFFER_DESC desc = buffer_descs[2];
         desc.Usage = D3D11_USAGE_DEFAULT;
         desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
         desc.CPUAccessFlags = 0;
         desc.MiscFlags &= D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
         created = SUCCEEDED(device->CreateBuffer(&desc, nullptr, &state.counter.buffer)) && SUCCEEDED(device->CreateUnorderedAccessView(state.counter.buffer.get(), &uav_descs[1], &state.counter.uav));
         state.counter.format = uav_descs[1].Format;
         state.counter.elements = uav_descs[1].Buffer.NumElements;
         if (!created) state.counter = {};
      }
      Settings& settings = state.frame_settings;
      settings = {};
      settings.effect_strength = has_effects ? strength : 0.f;
      settings.emission_strength = has_emission ? emissive_strength : 0.f;
      settings.game_lights = game_lights;
      settings.game_spots = game_spots;
      if (!created || !CopyConstants(device, context, constants.get(), clc_constants_size, state.clc_constants) || !SetSettings(device, context, state, settings))
      {
         status = Status::out_of_memory;
         return;
      }
      context->CopyResource(state.frame_lights.buffer.get(), state.lights.buffer.get());

      {
         const ComputeScope scope(context);
         ID3D11Buffer* const cb = state.settings.get();
         context->CSSetConstantBuffers(0, 1, &cb);
         scope.Run(shader.get(), { positions.get(), state.clc_constants.srv.get(), state.frame_lights.srv.get(), nullptr, nullptr, state.exposure_srv.get(), game_srvs[1].get() },
            { state.culling_positions.uav.get(), state.new_constants.uav.get(), state.culling_spots.uav.get() }, ((std::max)((std::max)(game_lights, game_spots) + light_count, clc_constants_size / 4) + 63) / 64, 1);
      }
      context->CopyResource(state.culling_constants.get(), state.new_constants.buffer.get());
      context->CopyResource(state.counter.buffer.get(), buffers[2].get()); // The game has just set it to where the lists start

      const auto bind = [context](ID3D11Buffer* cb, ID3D11ShaderResourceView* points, ID3D11ShaderResourceView* spots, ID3D11UnorderedAccessView* indices, ID3D11UnorderedAccessView* counter)
      {
         ID3D11UnorderedAccessView* const targets[] = { indices, counter };
         ID3D11ShaderResourceView* const srvs[] = { points, spots };
         context->CSSetUnorderedAccessViews(0, 2, targets, ComputeScope::keep_counts);
         context->CSSetConstantBuffers(0, 1, &cb);
         context->CSSetShaderResources(0, 2, srvs);
      };
      bind(state.culling_constants.get(), state.culling_positions.srv.get(), state.culling_spots.srv.get(), state.indices.uav.get(), state.counter.uav.get());
      (*original_dispatch)();
      bind(constants.get(), positions.get(), game_srvs[1].get(), uavs[0].get(), uavs[1].get());
      state.game_positions = resources[0];
      state.game_indices = resources[1];
      state.game_lights = game_lights;
      state.game_spots = game_spots;
      state.culled = true;
   }

   // The lists that the lighting shaders read, with our lights in the same places as in the culling. Once per frame
   inline bool BuildLists(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state, com_array<ID3D11ShaderResourceView, list_count>& lists)
   {
      if (GetElements(lists[1].get()) == 0 || GetElements(lists[2].get()) == 0 || GetElements(lists[3].get()) == 0)
      {
         status = Status::unknown_buffers;
         return false;
      }
      com_ptr<ID3D11Resource> positions;
      lists[1]->GetResource(&positions);
      clc_t0_matches_lighting.store(positions == state.game_positions, std::memory_order_relaxed);
      const com_ptr<ID3D11ComputeShader> shader = FindComputeShader(device_data, CompileTimeStringHash("BR VFX Lists"));
      if (!shader) return false;
      const UINT count = state.game_lights + light_count, spots = state.game_spots + emission_light_count;
      if (!state.positions.CreateTyped(device, DXGI_FORMAT_R32G32B32A32_FLOAT, 16, count) || !state.attributes.CreateTyped(device, DXGI_FORMAT_R32G32B32A32_FLOAT, 16, count * 2) || !state.types.CreateTyped(device, DXGI_FORMAT_R32_UINT, 4, count)
         || !state.spot_attributes.CreateTyped(device, DXGI_FORMAT_R32G32B32A32_FLOAT, 16, spots * spot_values) || !state.spot_types.CreateTyped(device, DXGI_FORMAT_R32_UINT, 4, spots)
         || !SetSettings(device, context, state, state.frame_settings)) // The same as in the culling
      {
         status = Status::out_of_memory;
         return false;
      }
      const ComputeScope scope(context);
      ID3D11Buffer* const cb = state.settings.get();
      context->CSSetConstantBuffers(0, 1, &cb);
      scope.Run(shader.get(), { lists[1].get(), state.clc_constants.srv.get(), state.frame_lights.srv.get(), lists[2].get(), lists[3].get(), state.exposure_srv.get(), lists[4].get(), lists[5].get() },
         { state.positions.uav.get(), state.attributes.uav.get(), state.types.uav.get(), state.spot_attributes.uav.get(), state.spot_types.uav.get() }, ((std::max)(count, spots) + 63) / 64, 1);
      return true;
   }

   // Returns true if the draw reads our lists. "lists" are the game's, to put back after it
   inline bool OnLightingDraw(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state, com_array<ID3D11ShaderResourceView, list_count>& lists)
   {
      if (!state.culled || state.lists_failed || !Own(state)) return false;
      context->PSGetShaderResources(16, list_count, &lists[0]);
      if (!lists[0] || !lists[1] || !lists[2] || !lists[3]) return false; // Those of the spot lights can be missing
      if (!state.lists_ready)
      {
         com_ptr<ID3D11Resource> indices;
         lists[0]->GetResource(&indices);
         if (indices != state.game_indices) // Comes from another culling
         {
            status = Status::other_lists;
            return false;
         }
         if (!BuildLists(device, context, device_data, state, lists))
         {
            state.lists_failed = true;
            return false;
         }
         for (UINT i = 0; i < list_count; i++) state.game_lists[i] = lists[i];
         state.lists_ready = true;
      }
      for (UINT i = 0; i < list_count; i++)
         if (lists[i] != state.game_lists[i]) return false;
      ID3D11ShaderResourceView* const ours[list_count] = { state.indices.srv.get(), state.positions.srv.get(), state.attributes.srv.get(), state.types.srv.get(), state.spot_attributes.srv.get(), state.spot_types.srv.get() };
      context->PSSetShaderResources(16, list_count, ours);
      state.frame_swaps++;
      return true;
   }

   // ---------------------------------------------------------------- Entry points

   // At the start of "OnDrawOrDispatch", for all draws and dispatches
   inline void OnDraw(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state, uint32_t shader_hash, bool compute, UINT cluster_count, std::function<void()>* original_draw_dispatch)
   {
      if (state.batch_context.load(std::memory_order_acquire) == context && (compute || (!enabled && !soft_particles) || Find(shader_hash) != kind_effect)) EndBatch(context, state);
      if (!compute && soft_particles && (shader_hash == deferred_hash || shader_hash == deferred_rr_hash) && soft_particle_patched.load(std::memory_order_relaxed) != 0) CaptureProjection(context, state, shader_hash == deferred_rr_hash);
      if (!enabled) return;
      if (compute)
      {
         if (shader_hash == clc_hash) OnClcDispatch(device, context, device_data, state, cluster_count, original_draw_dispatch);
      }
      else if (shader_hash == deferred_hash || shader_hash == deferred_rr_hash)
      {
         CaptureScene(device, context, state, shader_hash == deferred_rr_hash);
         if (shader_hash == deferred_hash) CaptureEmission(device, context, device_data, state); // What the other one draws, water, doesn't glow
      }
      else if (shader_hash == after_effects_hash) OnPostEffectsCapture(device, context, device_data, state);
      else if (shader_hash == exposure_hash) CaptureExposure(device, context, state);
   }

   // "vs_hash" is only for the soft particles: without it there are none.
   // Around the draw itself. If "context" is set, the draw has to happen before this goes out of scope. What effects need stays bound until "OnDraw" sees something else
   struct DrawScope
   {
      DrawScope(ID3D11Device* device, ID3D11DeviceContext* new_context, const DeviceData& device_data, DeviceState& state, uint32_t shader_hash, uint32_t vs_hash = 0)
      {
         if (!enabled && !soft_particles) return;
         uint32_t index = 0;
         const Kind kind = Find(shader_hash, &index);
         if (kind == kind_effect) OnEffectDraw(device, new_context, state, index, vs_hash);
         else if (enabled && kind == kind_lighting && OnLightingDraw(device, new_context, device_data, state, lists)) context = new_context;
      }
      ~DrawScope()
      {
         if (!context) return;
         ID3D11ShaderResourceView* originals[list_count];
         for (UINT i = 0; i < list_count; i++) originals[i] = lists[i].get();
         context->PSSetShaderResources(16, list_count, originals);
      }
      DrawScope(const DrawScope&) = delete;

      ID3D11DeviceContext* context = nullptr;
      com_array<ID3D11ShaderResourceView, list_count> lists;
   };

   inline void ReleaseLayer(DeviceState& state)
   {
      state.layer = nullptr;
      state.layer_srv = nullptr;
      state.moments = nullptr;
      state.moments_rtv = nullptr;
      state.moments_srv = nullptr;
   }

   inline void ReleaseResources(DeviceState& state)
   {
      ReleaseLayer(state);
      state.depth = nullptr;
      state.stencil_srv = nullptr;
      state.scene = state.emitters = state.lights = state.frame_lights = {};
      state.clc_constants = state.new_constants = {};
      state.culling_positions = state.culling_spots = state.indices = state.counter = {};
      state.positions = state.attributes = state.types = state.spot_attributes = state.spot_types = {};
      state.last_effects = state.last_update = state.last_emission = -1e9;
      state.last_effects_frame = state.last_update_frame = state.last_emission_frame = state.first_emission_frame = 0;
   }

   // At the end of the frame, on the thread that records it
   inline void ResetFrameOnRecordThread(DeviceState& state)
   {
      if (!state.moments_skipped_this_frame || state.frame_draws != 0)
         vfx_draws_last_frame.store(state.frame_draws, std::memory_order_relaxed);
      clc_injected_draws.store(state.frame_swaps, std::memory_order_relaxed);
      if (state.frame_swaps == 0) active_effect_lights = active_emissive_lights = active_spot_lights = 0;
      injected_light_count.store(active_effect_lights.load(std::memory_order_relaxed) + active_emissive_lights.load(std::memory_order_relaxed), std::memory_order_relaxed);
      const Status last = status.load(std::memory_order_relaxed); // Set by whatever went wrong
      if (!enabled) status = Status::disabled;
      else if (state.frame_swaps != 0) status = Status::active;
      else if (last == Status::active || last == Status::disabled) status = Status::no_effects;
      else if (last == Status::no_effects && state.frame_draws != 0 && !state.culled && strength > 0.f) status = Status::no_culling;

      if (state.scene_known)
      {
         state.scene_frame++;
         if (!state.moments_skipped_this_frame)
            state.idle_effect_frames = state.frame_draws != 0 ? 0 : state.idle_effect_frames + 1;
         state.idle_frames = state.frame_draws != 0 || state.emission_captured || state.moments_skipped_this_frame ? 0 : state.idle_frames + 1;
      }
      if (!state.batch_context.load(std::memory_order_relaxed))
      {
         if (state.idle_effect_frames >= idle_frames_until_release && state.moments) ReleaseLayer(state); // As large as the picture
         if (state.idle_frames >= idle_frames_until_release && (state.lights.buffer || state.scene.buffer)) ReleaseResources(state);
      }

      // As above: the depth buffers are as large as the picture, and the game makes new ones when a scene loads
      if (!state.batch_context.load(std::memory_order_relaxed)) std::erase_if(state.depth_textures, [&](const auto& depth) { return depth.last_frame + idle_frames_until_release < state.frame; });
      state.known_blend = nullptr;
      state.known_depth_state = nullptr;
      state.soft_settings_written = state.scene_drawn = false;
      state.frame++;

      state.layer_rtv = nullptr;
      state.game_positions = nullptr;
      state.game_indices = nullptr;
      for (auto& list : state.game_lists) list = nullptr;
      state.frame_draws = state.frame_swaps = 0;
      state.scene_known = state.captured = state.layer_rejected = state.emission_captured = state.statistics_copied = false;
      state.moments_skipped_this_frame = false;
      state.culled = state.lists_ready = state.lists_failed = false;
      state.owner.store(0, std::memory_order_release);
   }

   // Only if the game doesn't record its frames on another thread
   inline void OnPresent(DeviceState& state) { ResetFrameOnRecordThread(state); }

   inline void LoadConfigs(reshade::api::effect_runtime* runtime)
   {
      reshade::get_config_value(runtime, NAME, "VfxLights", enabled);
      reshade::get_config_value(runtime, NAME, "VfxLightsStrength", strength);
      strength = std::isfinite(strength) ? std::clamp(strength, 0.f, 2.5f) : 1.f;
      reshade::get_config_value(runtime, NAME, "WorldEmissiveLights", emissive_enabled);
      reshade::get_config_value(runtime, NAME, "WorldEmissiveStrength", emissive_strength);
      emissive_strength = std::isfinite(emissive_strength) ? std::clamp(emissive_strength, 0.f, 2.5f) : 1.f;
      reshade::get_config_value(runtime, NAME, "SoftParticles", soft_particles);
      reshade::get_config_value(runtime, NAME, "SoftParticleStrength", soft_particle_strength);
      soft_particle_strength = std::isfinite(soft_particle_strength) ? std::clamp(soft_particle_strength, 0.f, 1.f) : 1.f;
      reshade::get_config_value(runtime, NAME, "SoftParticleCharDist", soft_particle_char_cm);
      soft_particle_char_cm = std::isfinite(soft_particle_char_cm) ? std::clamp(soft_particle_char_cm, 1.f, 20.f) : 4.f;
      reshade::get_config_value(runtime, NAME, "SoftParticleSceneDist", soft_particle_scene_cm);
      soft_particle_scene_cm = std::isfinite(soft_particle_scene_cm) ? std::clamp(soft_particle_scene_cm, 2.f, 60.f) : 15.f;
   }

   inline void DrawSoftParticleSettings(reshade::api::effect_runtime* runtime)
   {
      if (ImGui::Checkbox("Soft Particles", &soft_particles)) reshade::set_config_value(runtime, NAME, "SoftParticles", soft_particles);
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Fades sparks, smoke, and magic effects smoothly where they meet characters, floors, and walls instead of cutting off sharply.");
#if DEVELOPMENT
      if (!soft_particles) return;
      ImGui::Indent();
      if (ImGui::SliderFloat("Soft Particle Strength", &soft_particle_strength, 0.f, 1.f)) reshade::set_config_value(runtime, NAME, "SoftParticleStrength", soft_particle_strength);
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Strength of the soft intersection fade (0 = off).");
      DrawResetButton(soft_particle_strength, 1.f, "SoftParticleStrength", runtime);
      if (ImGui::SliderFloat("Fade at Characters (cm)", &soft_particle_char_cm, 1.f, 20.f, "%.1f")) reshade::set_config_value(runtime, NAME, "SoftParticleCharDist", soft_particle_char_cm);
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Fade distance in front of characters.");
      DrawResetButton(soft_particle_char_cm, 4.f, "SoftParticleCharDist", runtime);
      if (ImGui::SliderFloat("Fade at Scenery (cm)", &soft_particle_scene_cm, 2.f, 60.f, "%.1f")) reshade::set_config_value(runtime, NAME, "SoftParticleSceneDist", soft_particle_scene_cm);
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Fade distance in front of floors, walls, and objects.");
      DrawResetButton(soft_particle_scene_cm, 15.f, "SoftParticleSceneDist", runtime);
      ImGui::Unindent();
      ImGui::TextDisabled("%u shaders, %u soft draws, left alone: %u meshes, %u others", soft_particle_patched.load(), soft_particle_draws.load(), soft_particle_mesh_skipped.load(), soft_particle_state_skipped.load());
#endif
   }

   inline void DrawLightSettings(reshade::api::effect_runtime* runtime)
   {
      if (ImGui::Checkbox("Dynamic VFX & World Lights", &enabled)) reshade::set_config_value(runtime, NAME, "VfxLights", enabled);
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Spells, fragments, and glowing world objects cast dynamic light onto nearby floors, walls, and characters.");
      if (!enabled) return;
      ImGui::Indent();
      if (ImGui::SliderFloat("VFX Light Strength", &strength, 0.f, 2.5f)) reshade::set_config_value(runtime, NAME, "VfxLightsStrength", strength);
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Brightness of light cast by spells, portals, and battle effects.");
      DrawResetButton(strength, 1.f, "VfxLightsStrength", runtime);
      if (ImGui::Checkbox("World Emissive Lights", &emissive_enabled)) reshade::set_config_value(runtime, NAME, "WorldEmissiveLights", emissive_enabled);
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Glowing world surfaces such as lamps, vending machines, corals, and traffic lights illuminate nearby surroundings.");
      if (emissive_enabled)
      {
         ImGui::Indent();
         if (ImGui::SliderFloat("World Emissive Strength", &emissive_strength, 0.f, 2.5f)) reshade::set_config_value(runtime, NAME, "WorldEmissiveStrength", emissive_strength);
         if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Brightness of light cast by glowing world surfaces.");
         DrawResetButton(emissive_strength, 1.f, "WorldEmissiveStrength", runtime);
         ImGui::Unindent();
      }
      ImGui::Unindent();
#if DEVELOPMENT
      ImGui::TextDisabled("%s | %u effect draws, %u lit draws, %u + %u effect + %u surface lights (%u to one side), %u shaders", GetStatusName(), vfx_draws_last_frame.load(), clc_injected_draws.load(), orig_light_count.load(), active_effect_lights.load(), active_emissive_lights.load(), active_spot_lights.load(), vfx_patched_shaders.load());
#endif
   }

   inline void DrawImGuiSettings(reshade::api::effect_runtime* runtime)
   {
      DrawLightSettings(runtime);
      DrawSoftParticleSettings(runtime);
   }
}
