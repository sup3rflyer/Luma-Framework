#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <vector>

// Small edits of the game's compiled character shaders, see "character_shading.h". Every function looks for one exact group of instructions that all variants share,
// and returns nothing if it isn't there: then the game's own shader stays. "tokens" starts after the version and length of the "SHEX" chunk.
namespace CharacterPatches
{
   using Tokens = std::vector<uint32_t>;

   enum Opcode : uint32_t { op_add = 0, op_and = 1, op_discard = 13, op_div = 14, op_dp2 = 15, op_dp3 = 16, op_dp4 = 17, op_frc = 26, op_ftoi = 27, op_ftou = 28, op_ge = 29, op_if = 31, op_ine = 39, op_ld = 45, op_lt = 49, op_mad = 50, op_min = 51, op_max = 52, op_custom_data = 53, op_mov = 54, op_movc = 55, op_mul = 56, op_rsq = 68, op_sample = 69, op_sample_l = 72, op_sqrt = 75, op_dcl_resource = 88, op_dcl_constant_buffer = 89, op_dcl_input = 95, op_dcl_input_ps = 98, op_dcl_input_ps_siv = 100, op_dcl_output = 101, op_dcl_temps = 104, op_rcp = 129 };
   enum Type : uint32_t { temp = 0, input = 1, output = 2 };
   constexpr uint32_t mask_x = 1, mask_y = 2, mask_z = 4, mask_w = 8, mask_xy = 3, mask_yz = 6, mask_xyz = 7, mask_zw = 12, mask_yzw = 14, mask_xyzw = 15;
   constexpr uint32_t xyxx = 0x04, xxyx = 0x10, yzxx = 0x09, xyzx = 0x24, xyzw = 0xE4, zwzz = 0xAE, xxxx = 0x00, yyyy = 0x55, zzzz = 0xAA, wwww = 0xFF;
   constexpr uint32_t saturate_bit = 1u << 13;

   struct Instruction
   {
      size_t start, length;
      uint32_t opcode;
   };

   inline bool Parse(const uint32_t* tokens, size_t count, std::vector<Instruction>& out)
   {
      for (size_t i = 0; i < count;)
      {
         const uint32_t opcode = tokens[i] & 0x7FF;
         const size_t length = opcode == op_custom_data ? (i + 1 < count ? tokens[i + 1] : 0) : ((tokens[i] >> 24) & 0x7F);
         if (length == 0 || i + length > count) return false;
         out.push_back({ i, length, opcode });
         i += length;
      }
      return !out.empty();
   }

   // Operands
   inline Tokens Write(Type type, uint32_t index, uint32_t mask) { return { 0x00100002u | (type << 12) | (mask << 4), index }; }
   inline Tokens Read(Type type, uint32_t index, uint32_t swizzle) { return { 0x00100006u | (type << 12) | (swizzle << 4), index }; }
   inline Tokens ReadNegate(Type type, uint32_t index, uint32_t swizzle) { return { 0x80100006u | (type << 12) | (swizzle << 4), 0x00000041u, index }; }
   inline Tokens ReadAbsolute(uint32_t index, uint32_t swizzle) { return { 0x80100006u | (swizzle << 4), 0x00000081u, index }; }
   inline Tokens ReadOne(Type type, uint32_t index, uint32_t component) { return { 0x0010000Au | (type << 12) | (component << 4), index }; }
   inline Tokens ReadOneNegate(Type type, uint32_t index, uint32_t component) { return { 0x8010000Au | (type << 12) | (component << 4), 0x00000041u, index }; }
   inline Tokens ReadOneAbsolute(uint32_t index, uint32_t component) { return { 0x8010000Au | (component << 4), 0x00000081u, index }; }
   inline Tokens Buffer(uint32_t slot, uint32_t element, uint32_t swizzle) { return { 0x00208006u | (swizzle << 4), slot, element }; }
   inline Tokens BufferNegate(uint32_t slot, uint32_t element, uint32_t swizzle) { return { 0x80208006u | (swizzle << 4), 0x00000041u, slot, element }; }
   inline Tokens BufferAbsolute(uint32_t slot, uint32_t element, uint32_t swizzle) { return { 0x80208006u | (swizzle << 4), 0x00000081u, slot, element }; }
   inline Tokens BufferOne(uint32_t slot, uint32_t element, uint32_t component) { return { 0x0020800Au | (component << 4), slot, element }; }
   inline Tokens BufferOneNegate(uint32_t slot, uint32_t element, uint32_t component) { return { 0x8020800Au | (component << 4), 0x00000041u, slot, element }; }
   inline Tokens Number(float value) { return { 0x00004001u, std::bit_cast<uint32_t>(value) }; }
   inline Tokens IntNumber(uint32_t value) { return { 0x00004001u, value }; }
   inline Tokens Vec4(float x, float y, float z, float w) { return { 0x00004002u, std::bit_cast<uint32_t>(x), std::bit_cast<uint32_t>(y), std::bit_cast<uint32_t>(z), std::bit_cast<uint32_t>(w) }; }
   inline Tokens Zeros() { return { 0x00004002u, 0, 0, 0, 0 }; }

   inline void Add(Tokens& out, uint32_t opcode, std::initializer_list<Tokens> operands)
   {
      const size_t start = out.size();
      out.push_back(opcode);
      for (const Tokens& operand : operands) out.insert(out.end(), operand.begin(), operand.end());
      out[start] |= uint32_t(out.size() - start) << 24;
   }

   inline bool IsWrite(const uint32_t* operand, Type type, uint32_t mask) { return (operand[0] & 0xFFFFF000u) == (0x00100000u | (type << 12)) && (operand[0] & 0xFFu) == (2u | (mask << 4)); }
   inline bool IsTemp(const uint32_t* operand) { return (operand[0] & 0xFFFFF000u) == 0x00100000u; }

   // Writes a copy with replacements: "edits" are (first token, tokens to skip, tokens to put there), in order
   struct Edit
   {
      size_t start, removed;
      Tokens added;
   };
   inline Tokens Apply(const uint32_t* tokens, size_t count, const std::vector<Edit>& edits)
   {
      Tokens out;
      size_t position = 0;
      for (const Edit& edit : edits)
      {
         if (edit.start < position || edit.start + edit.removed > count) return {};
         out.insert(out.end(), tokens + position, tokens + edit.start);
         out.insert(out.end(), edit.added.begin(), edit.added.end());
         position = edit.start + edit.removed;
      }
      out.insert(out.end(), tokens + position, tokens + count);
      return out;
   }

   // Allocates "extra" new temporary registers. Returns the first new index
   inline bool AddTemps(const uint32_t* tokens, const std::vector<Instruction>& code, std::vector<Edit>& edits, uint32_t extra, uint32_t& index)
   {
      for (const Instruction& i : code)
      {
         if (i.opcode != op_dcl_temps) continue;
         index = tokens[i.start + 1];
         edits.push_back({ i.start + 1, 1, { index + extra } });
         return true;
      }
      return false;
   }

   // One more temporary register. Returns its index
   inline bool AddTemp(const uint32_t* tokens, const std::vector<Instruction>& code, std::vector<Edit>& edits, uint32_t& index)
   {
      return AddTemps(tokens, code, edits, 1u, index);
   }

   // Helpers for arbitrary 3-component register packings (.xyz, .xyw, .xzw, .yzw)
   inline bool Is3Mask(uint32_t m) { return m == 0x7u || m == 0xBu || m == 0xDu || m == 0xEu; }
   inline bool Is1Mask(uint32_t m) { return m == 1u || m == 2u || m == 4u || m == 8u; }
   inline uint32_t MaskToComp(uint32_t m) { return m == 1u ? 0u : m == 2u ? 1u : m == 4u ? 2u : 3u; }
   inline uint32_t ReplicateComp(uint32_t c) { return c | (c << 2) | (c << 4) | (c << 6); }
   inline uint32_t UnpackSwizzle(uint32_t m)
   {
      uint32_t c[3] = {}, k = 0;
      for (uint32_t b = 0; b < 4 && k < 3; b++)
         if ((m >> b) & 1u) c[k++] = b;
      return c[0] | (c[1] << 2) | (c[2] << 4) | (c[0] << 6);
   }
   inline uint32_t PackSwizzle(uint32_t m)
   {
      uint32_t lane[4] = {}, k = 0;
      for (uint32_t b = 0; b < 4 && k < 3; b++)
         if ((m >> b) & 1u) lane[b] = k++;
      return lane[0] | (lane[1] << 2) | (lane[2] << 4) | (lane[3] << 6);
   }
   inline uint32_t ExtractLogicalSwizzle(uint32_t src_swiz, uint32_t write_mask)
   {
      uint32_t c[3] = {}, k = 0;
      for (uint32_t b = 0; b < 4 && k < 3; b++)
         if ((write_mask >> b) & 1u) c[k++] = (src_swiz >> (2u * b)) & 3u;
      return c[0] | (c[1] << 2) | (c[2] << 4) | (c[0] << 6);
   }

   // Outlines, vertex shader (packages "outline" and "outlinec", all 12). The line is a copy of the mesh, moved outwards on the screen by "add o0.xy, offset, position".
   // All extrusion and termination tapering happen in VS (no Geometry Shader mismatch) so DLAA Stream-Out captures 100% exact outline motion vectors.
   //  - cb11[0].xy: half the size of the picture in pixels; cb11[0].z: min width (px, 0 disables widening); cb11[0].w: max widening factor (1 disables widening).
   //  - cb11[1].x: termination taper strength (0 = vanilla normal foreshortening s, 1 = smooth s^5 ink-pen tapering on crease terminations).
   //  - o3.xyz (always 0 in vanilla): x = opacity (SteadyOutlines smooth fade-to-zero), y = widened pixel width (px), z = tapered pixel width (px).
   inline Tokens OutlineVertex(const uint32_t* tokens, size_t count)
   {
      std::vector<Instruction> code;
      if (!Parse(tokens, count, code)) return {};
      std::vector<Edit> edits;
      uint32_t n;
      size_t buffer = 0, move = 0, clear = 0;
      uint32_t thickness_input = UINT32_MAX;
      for (size_t i = 0; i < code.size(); i++)
      {
         const uint32_t* t = tokens + code[i].start;
         if (code[i].opcode == op_dcl_constant_buffer && buffer == 0) buffer = i;
         if (code[i].opcode == op_dcl_input && code[i].length == 3 && IsWrite(t + 1, input, mask_y | mask_w))
            thickness_input = t[2];
         if (code[i].opcode == op_add && code[i].length == 7 && IsWrite(t + 1, output, mask_xy) && t[2] == 0)
         {
            if (move != 0) return {};
            move = i;
         }
         if (code[i].opcode == op_mov && code[i].length == 8 && IsWrite(t + 1, output, mask_xyz) && t[2] == 3 && t[3] == 0x00004002u) clear = i;
      }
      if (buffer == 0 || move < 2 || clear <= move) return {};
      const uint32_t* const add = tokens + code[move].start;
      const uint32_t* const widen = tokens + code[move - 2].start; // mul offset.xy, |width|, offset.xyxx
      const uint32_t offset = add[4], position = add[6];
      if (!IsTemp(add + 3) || !IsTemp(add + 5) || code[move - 2].opcode != op_mul || code[move - 2].length != 8 || !IsWrite(widen + 1, temp, mask_xy) || widen[2] != offset) return {};
      if ((widen[3] >> 31) == 0 || widen[4] != 0x00000081u || (widen[3] & 0x7FFFF000u) != 0x00100000u) return {}; // Absolute value of a temporary register
      const uint32_t width = widen[5], width_component = (widen[3] >> 4) & 3;
      if (width != offset || width_component < 2 || code[move - 1].opcode != op_mul || !IsWrite(tokens + code[move - 1].start + 1, temp, mask_x)) return {};

      Tokens declaration;
      Add(declaration, op_dcl_constant_buffer, { { 0x00208E46u, 11, 2 } }); // cb11[2]
      edits.push_back({ code[buffer].start, 0, declaration });
      if (!AddTemp(tokens, code, edits, n)) return {};
      Tokens added;
      // 1. Smooth termination tapering: recover s^2 = saturate(|offset.xy|^2 / |width|^2) from vanilla's 4D clip-normal foreshortening,
      //    and multiply offset.xy by lerp(1.0, s^4, cb11[1].x). Keeps outer silhouettes (theta ~ 75..90 deg, s ~ 0.99..1.0) at full vanilla weight
      //    while tapering terminating creases/folds smoothly to a fine tip (theta < 45 deg -> zero blunt stubs, zero popping!).
      Add(added, op_dp2, { Write(temp, n, mask_x), Read(temp, offset, xyxx), Read(temp, offset, xyxx) });
      Add(added, op_mul, { Write(temp, n, mask_y), ReadOneAbsolute(width, width_component), ReadOneAbsolute(width, width_component) });
      Add(added, op_max, { Write(temp, n, mask_y), ReadOne(temp, n, 1), Number(1e-12f) });
      Add(added, op_div | saturate_bit, { Write(temp, n, mask_x), ReadOne(temp, n, 0), ReadOne(temp, n, 1) });
      Add(added, op_mul, { Write(temp, n, mask_x), ReadOne(temp, n, 0), ReadOne(temp, n, 0) });
      Add(added, op_add, { Write(temp, n, mask_x), ReadOne(temp, n, 0), Number(-1.f) });
      Add(added, op_mad, { Write(temp, n, mask_x), ReadOne(temp, n, 0), BufferOne(11, 1, 0), Number(1.f) });
      Add(added, op_mul, { Write(temp, offset, mask_xy), Read(temp, offset, xyxx), Read(temp, n, xxxx) });

      // 2. Actual tapered screen-space pixel width in r[n].z = length(offset.xy * halfSize) / max(|position.w|, 1e-6)
      Add(added, op_mul, { Write(temp, n, mask_xy), Read(temp, offset, xyxx), Buffer(11, 0, xyxx) });
      Add(added, op_dp2, { Write(temp, n, mask_x), Read(temp, n, xyxx), Read(temp, n, xyxx) });
      Add(added, op_sqrt, { Write(temp, n, mask_x), ReadOne(temp, n, 0) });
      Add(added, op_max, { Write(temp, n, mask_w), ReadOneAbsolute(position, 3), Number(1e-6f) });
      Add(added, op_div, { Write(temp, n, mask_z), ReadOne(temp, n, 0), ReadOne(temp, n, 3) });

      // 3. SteadyOutlines smooth opacity fade-to-zero in r[n].x = 1 / max(minWidth / actualPxWidth, 1)
      //    (monotonic all the way down to 0.0 at tapered tips; stays exact 1.0 when minWidth == 0)
      Add(added, op_max, { Write(temp, n, mask_x), ReadOne(temp, n, 2), Number(1e-6f) });
      Add(added, op_div, { Write(temp, n, mask_w), BufferOne(11, 0, 2), ReadOne(temp, n, 0) });
      Add(added, op_max, { Write(temp, n, mask_w), ReadOne(temp, n, 3), Number(1.f) });
      Add(added, op_div, { Write(temp, n, mask_x), Number(1.f), ReadOne(temp, n, 3) });

      // 4. SteadyOutlines geometric widening scale in r[n].w (softly ramped on artist-zeroed creases vK.w in [0..0.08])
      if (thickness_input != UINT32_MAX)
      {
         Add(added, op_mul | saturate_bit, { Write(temp, n, mask_y), ReadOne(input, thickness_input, 3), Number(12.5f) });
         Add(added, op_mul, { Write(temp, n, mask_y), ReadOne(temp, n, 1), BufferOne(11, 0, 2) });
         Add(added, op_max, { Write(temp, n, mask_w), ReadOne(temp, n, 2), Number(1e-6f) });
         Add(added, op_div, { Write(temp, n, mask_w), ReadOne(temp, n, 1), ReadOne(temp, n, 3) });
         Add(added, op_max, { Write(temp, n, mask_w), ReadOne(temp, n, 3), Number(1.f) });
      }
      Add(added, op_min, { Write(temp, n, mask_w), ReadOne(temp, n, 3), BufferOne(11, 0, 3) });

      // 5. Apply widening scale to offset.xy and pack o3.xyz = (opacity, widenedPxWidth, actualPxWidth)
      Add(added, op_mul, { Write(temp, offset, mask_xy), Read(temp, offset, xyxx), Read(temp, n, wwww) });
      Add(added, op_mul, { Write(temp, n, mask_y), ReadOne(temp, n, 2), ReadOne(temp, n, 3) });
      edits.push_back({ code[move].start, 0, added });
      Tokens opacity;
      Add(opacity, op_mov, { Write(output, 3, mask_xyz), Read(temp, n, xyzx) });
      edits.push_back({ code[clear].start, code[clear].length, opacity });
      std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.start < b.start; });
      return Apply(tokens, count, edits);
   }

   // Outlines, pixel shader: the opacity from above instead of 1. "faded" draws only the pixels that are not opaque, the other version only those that are
   inline Tokens OutlinePixel(const uint32_t* tokens, size_t count, bool faded)
   {
      std::vector<Instruction> code;
      if (!Parse(tokens, count, code)) return {};
      std::vector<Edit> edits;
      size_t inputs = 0, opaque = 0;
      for (size_t i = 0; i < code.size(); i++)
      {
         const uint32_t* t = tokens + code[i].start;
         if (code[i].opcode == op_dcl_input_ps)
         {
            if (t[2] == 3) return {};
            if (inputs == 0) inputs = i;
         }
         if (code[i].opcode == op_mov && code[i].length == 5 && IsWrite(t + 1, temp, mask_w) && t[3] == 0x00004001u && t[4] == 0x3F800000u) opaque = i; // The last one
      }
      if (inputs == 0 || opaque == 0 || code.size() < 3 || opaque != code.size() - 3 || code[opaque + 1].opcode != op_mad) return {}; // "mov r.w, 1", "mad o0, r, ...", "ret"
      edits.push_back({ code[inputs].start + code[inputs].length, 0, { 0x03001062u, 0x00101012u, 3 } }); // dcl_input_ps linear v3.x
      size_t first = 0;
      while (first < code.size() && code[first].opcode != op_dcl_temps) first++;
      if (++first >= opaque) return {};
      Tokens select;
      if (faded) Add(select, op_lt, { Write(temp, 0, mask_x), Number(0.999f), ReadOne(input, 3, 0) });
      else Add(select, op_lt, { Write(temp, 0, mask_x), ReadOne(input, 3, 0), Number(0.999f) });
      Add(select, op_discard | 0x00040000u, { ReadOne(temp, 0, 0) }); // discard_nz
      edits.push_back({ code[first].start, 0, select });
      Tokens opacity;
      Add(opacity, op_mov, { Write(temp, tokens[code[opaque].start + 2], mask_w), ReadOne(input, 3, 0) });
      edits.push_back({ code[opaque].start, code[opaque].length, opacity });
      return Apply(tokens, count, edits);
   }

   // Deferred light on characters: the light color is read from our texture at this pixel, instead of from the ramp at (light, material)
   inline Tokens RampByPixel(const uint32_t* tokens, size_t count, uint32_t ramp_slot)
   {
      std::vector<Instruction> code;
      if (!Parse(tokens, count, code)) return {};
      std::vector<Edit> edits;
      uint32_t n;
      size_t sample = 0;
      for (size_t i = 0; i < code.size(); i++)
      {
         const uint32_t* t = tokens + code[i].start;
         if (code[i].opcode != op_sample || code[i].length != 11 || (t[0] >> 31) == 0 || (t[1] >> 31) == 0 || (t[2] >> 31) != 0 || t[8] != ramp_slot) continue;
         if (sample != 0 || (t[7] & 0x000FF000u) != 0x00007000u || !IsWrite(t + 3, temp, mask_xyz)) return {};
         sample = i;
      }
      if (sample == 0 || !AddTemp(tokens, code, edits, n)) return {};
      const uint32_t* const t = tokens + code[sample].start;
      Tokens load;
      Add(load, op_ftou, { Write(temp, n, mask_xy), Read(input, 0, xyxx) });
      Add(load, op_mov, { Write(temp, n, mask_z | mask_w), Zeros() });
      Add(load, op_ld | 0x80000000u, { { t[1], t[2] }, { t[3], t[4] }, Read(temp, n, xyzw), { t[7], t[8] } });
      edits.push_back({ code[sample].start, code[sample].length, load });
      return Apply(tokens, count, edits);
   }

   // Hair (all shaders with "sHairHighlight"): a soft highlight roll-off ("knee" -> "top") on the final hair radiance before fog, for extreme glints.
   // The bright patch in front of Yuzu's ears is not fixed here: it is wrong data in the models, see hair_material_fix.h.
   inline Tokens HairLimit(const uint32_t* tokens, size_t count, float knee, float top)
   {
      std::vector<Instruction> code;
      if (!Parse(tokens, count, code) || code.size() < 7) return {};
      size_t last = code.size() - 1; // "add r0.xyz, r0, -vFog", "mad color.xyz, fog, r0, vFog", "add_sat c, ...", "mov_sat b, ...", "mad o0, color, b, c", then "ret" or the second output
      while (last > 5 && !(code[last - 1].opcode == op_mad && IsWrite(tokens + code[last - 1].start + 1, output, mask_xyzw) && tokens[code[last - 1].start + 2] == 0)) last--;
      const uint32_t* const out = tokens + code[last - 1].start;
      const uint32_t* const sub = tokens + code[last - 5].start;
      const uint32_t* const fog = tokens + code[last - 4].start;
      const uint32_t* const add = tokens + code[last - 3].start;
      const uint32_t* const mov = tokens + code[last - 2].start;
      if (code[last - 1].opcode != op_mad || code[last - 1].length != 9 || !IsWrite(out + 1, output, mask_xyzw) || out[2] != 0 || !IsTemp(out + 3) || !IsTemp(out + 5) || !IsTemp(out + 7)) return {};
      const uint32_t color = out[4], b = out[6], c = out[8];
      if (code[last - 3].opcode != op_add || !IsWrite(add + 1, temp, mask_xyzw) || add[2] != c || code[last - 2].opcode != op_mov || !IsWrite(mov + 1, temp, mask_xyzw) || mov[2] != b) return {};
      if (code[last - 4].opcode != op_mad || code[last - 4].length != 9 || !IsWrite(fog + 1, temp, mask_xyz) || fog[2] != color) return {};
      if ((fog[7] & 0xFFFFF000u) != 0x00101000u || b == c || b == color || c == color) return {};
      // Verify pre-fog subtraction "add rC.xyz, rC.xyzx, -vFog.xyzx" right before "mad rColor.xyz, vTrans, rC, vFog":
      // vFog (v11/v13) is the UNATTENUATED sky + Mie forward-scattering color (up to 30..127 facing the sun), NOT (1-trans)*sky!
      // Operating directly on pre-fog rC.xyz before code[last - 5] keeps the highlight knee/top invariant to atmospheric Mie scattering.
      if (code[last - 5].opcode != op_add || code[last - 5].length != 8 || !IsWrite(sub + 1, temp, mask_xyz) || sub[2] != c || !IsTemp(sub + 3) || sub[4] != c) return {};
      if (!IsTemp(fog + 5) || fog[6] != c) return {};

      std::vector<Edit> edits;
      // Directly before code[last - 5]: rC.xyz holds exact pre-fog hair radiance, and rB.xyzw is dead (overwritten at code[last - 2]).
      Tokens added;
      const float range = top - knee;
      Add(added, op_max, { Write(temp, b, mask_x), ReadOne(temp, c, 1), ReadOne(temp, c, 0) });
      Add(added, op_max, { Write(temp, b, mask_x), ReadOne(temp, b, 0), ReadOne(temp, c, 2) });
      Add(added, op_lt, { Write(temp, b, mask_w), Number(knee), ReadOne(temp, b, 0) });
      Add(added, op_add, { Write(temp, b, mask_y), ReadOne(temp, b, 0), Number(-knee) });
      Add(added, op_add, { Write(temp, b, mask_z), ReadOne(temp, b, 1), Number(range) });
      Add(added, op_div, { Write(temp, b, mask_y), ReadOne(temp, b, 1), ReadOne(temp, b, 2) });
      Add(added, op_mad, { Write(temp, b, mask_y), ReadOne(temp, b, 1), Number(range), Number(knee) });
      Add(added, op_div, { Write(temp, b, mask_x), ReadOne(temp, b, 1), ReadOne(temp, b, 0) });
      Add(added, op_mul, { Write(temp, b, mask_xyz), Read(temp, c, xyzx), Read(temp, b, xxxx) });
      Add(added, op_movc, { Write(temp, c, mask_xyz), ReadOne(temp, b, 3), Read(temp, b, xyzx), Read(temp, c, xyzx) });
      edits.push_back({ code[last - 5].start, 0, std::move(added) });
      return Apply(tokens, count, edits);
   }

   // Splits forward alpha-blended shaders with the standard "mad o0.xyzw, rColor, rB, rC" epilogue (e.g. 0x8706CDC6 sheer reflector outfits, hair)
   // into an opaque depth-writing pass (alpha >= eff_threshold) and a sheer read-only-depth pass (alpha < eff_threshold).
   // When near_threshold < threshold and SV_Position.z is declared, pixels in the near-blurred foreground (pos.z < cb[cb_slot][0].x)
   // use near_threshold instead of threshold so wispy foreground hair and sheer cloth write foreground depth and blur smoothly in DoF
   // while in-focus characters keep the higher threshold so wispy tips never punch sharp holes into far-blurred backgrounds.
   inline Tokens AlphaSplit(const uint32_t* tokens, size_t count, float threshold, bool keep_opaque, float near_threshold = -1.f, uint32_t cb_slot = 9u)
   {
      std::vector<Instruction> code;
      if (!Parse(tokens, count, code) || code.size() < 4) return {};
      size_t last = code.size() - 1;
      while (last > 2 && !(code[last - 1].opcode == op_mad && IsWrite(tokens + code[last - 1].start + 1, output, mask_xyzw) && tokens[code[last - 1].start + 2] == 0)) last--;
      const uint32_t* const out = tokens + code[last - 1].start;
      if (code[last - 1].opcode != op_mad || code[last - 1].length != 9 || !IsWrite(out + 1, output, mask_xyzw) || out[2] != 0 || !IsTemp(out + 3) || !IsTemp(out + 5) || !IsTemp(out + 7)) return {};
      const uint32_t rColor = out[4], rB = out[6], rC = out[8];

      size_t first_cb = 0;
      uint32_t pos_reg = UINT32_MAX;
      for (size_t i = 0; i < code.size(); i++)
      {
         const uint32_t* t = tokens + code[i].start;
         if (code[i].opcode == op_dcl_constant_buffer && first_cb == 0) first_cb = i;
         if (code[i].opcode == op_dcl_input_ps_siv && code[i].length >= 4 && t[3] == 1u && ((t[1] >> 4) & mask_z) != 0)
            pos_reg = t[2];
      }
      const bool use_near = (near_threshold >= 0.f && near_threshold < threshold && first_cb != 0 && pos_reg != UINT32_MAX);

      std::vector<Edit> edits;
      if (use_near)
      {
         Tokens decl;
         Add(decl, op_dcl_constant_buffer, { { 0x00208E46u, cb_slot, 1 } });
         edits.push_back({ code[first_cb].start, 0, std::move(decl) });
      }
      uint32_t n = 0;
      if (!AddTemp(tokens, code, edits, n)) return {};
      Tokens test;
      Add(test, op_mad, { Write(temp, n, mask_x), ReadOne(temp, rColor, 3), ReadOne(temp, rB, 3), ReadOne(temp, rC, 3) });
      if (use_near)
      {
         Add(test, op_lt, { Write(temp, n, mask_z), ReadOne(input, pos_reg, 2), BufferOne(cb_slot, 0, 0) });
         Add(test, op_movc, { Write(temp, n, mask_z), ReadOne(temp, n, 2), Number(near_threshold), Number(threshold) });
         if (keep_opaque) Add(test, op_lt, { Write(temp, n, mask_y), ReadOne(temp, n, 0), ReadOne(temp, n, 2) });
         else Add(test, op_lt, { Write(temp, n, mask_y), ReadOne(temp, n, 2), ReadOne(temp, n, 0) });
      }
      else
      {
         if (keep_opaque) Add(test, op_lt, { Write(temp, n, mask_y), ReadOne(temp, n, 0), Number(threshold) });
         else Add(test, op_lt, { Write(temp, n, mask_y), Number(threshold), ReadOne(temp, n, 0) });
      }
      Add(test, op_discard | 0x00040000u, { ReadOne(temp, n, 1) });
      edits.push_back({ code[last - 1].start, 0, std::move(test) });
      std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.start < b.start; });
      return Apply(tokens, count, edits);
   }

   // Walks a single SM5 operand starting at tokens[pos], advancing pos past it.
   // If the operand is a statically-indexed 2D cb0[elem] reference matching vSMOf/scSMD/scSM2D, rewrites it to cb_slot[0..11].
   inline bool WalkOperandAndRewriteCB(uint32_t* tokens, size_t& pos, size_t end, uint32_t vsmof_reg, uint32_t scsmd_reg, uint32_t scsm2d_reg, uint32_t cb_slot, uint32_t& rewritten)
   {
      if (pos >= end) return false;
      const uint32_t op0 = tokens[pos++];
      for (uint32_t prev = op0; (prev >> 31) != 0;)
      {
         if (pos >= end) return false;
         prev = tokens[pos++];
      }
      const uint32_t op_type = (op0 >> 12) & 0xFFu;
      const uint32_t num_comp = op0 & 3u;
      const uint32_t index_dim = (op0 >> 20) & 3u;
      if (op_type == 4u) // IMMEDIATE32
      {
         const size_t n = (num_comp == 1u) ? 1u : 4u;
         if (pos + n > end) return false;
         pos += n;
         return true;
      }
      if (op_type == 5u) // IMMEDIATE64
      {
         const size_t n = (num_comp == 1u) ? 2u : 8u;
         if (pos + n > end) return false;
         pos += n;
         return true;
      }
      size_t dim_pos[3] = {};
      uint32_t dim_rep[3] = {};
      for (uint32_t d = 0; d < index_dim; d++)
      {
         const uint32_t rep = (op0 >> (22u + 3u * d)) & 7u;
         dim_rep[d] = rep;
         dim_pos[d] = pos;
         if (rep == 0u) // IMMEDIATE32
         {
            if (pos + 1 > end) return false;
            pos += 1;
         }
         else if (rep == 1u) // IMMEDIATE64
         {
            if (pos + 2 > end) return false;
            pos += 2;
         }
         else if (rep == 2u) // RELATIVE
         {
            if (!WalkOperandAndRewriteCB(tokens, pos, end, vsmof_reg, scsmd_reg, scsm2d_reg, cb_slot, rewritten)) return false;
         }
         else if (rep == 3u) // IMMEDIATE32_PLUS_RELATIVE
         {
            if (pos + 1 > end) return false;
            pos += 1;
            if (!WalkOperandAndRewriteCB(tokens, pos, end, vsmof_reg, scsmd_reg, scsm2d_reg, cb_slot, rewritten)) return false;
         }
         else if (rep == 4u) // IMMEDIATE64_PLUS_RELATIVE
         {
            if (pos + 2 > end) return false;
            pos += 2;
            if (!WalkOperandAndRewriteCB(tokens, pos, end, vsmof_reg, scsmd_reg, scsm2d_reg, cb_slot, rewritten)) return false;
         }
         else
         {
            return false;
         }
      }
      if (op_type == 8u && index_dim == 2u && dim_rep[0] == 0u && dim_rep[1] == 0u)
      {
         const uint32_t slot = tokens[dim_pos[0]];
         const uint32_t elem = tokens[dim_pos[1]];
         if (slot == 0u)
         {
            uint32_t mapped = UINT32_MAX;
            if (elem >= vsmof_reg && elem < vsmof_reg + 4u) mapped = elem - vsmof_reg;
            else if (elem >= scsmd_reg && elem < scsmd_reg + 4u) mapped = 4u + (elem - scsmd_reg);
            else if (elem >= scsm2d_reg && elem < scsm2d_reg + 4u) mapped = 8u + (elem - scsm2d_reg);
            if (mapped != UINT32_MAX)
            {
               tokens[dim_pos[0]] = cb_slot;
               tokens[dim_pos[1]] = mapped;
               rewritten++;
            }
         }
      }
      return true;
   }

   // Redirects forward shadow-map parameter reads (vSMOf[4], scSMD[4], scSM2D[4]) from cb0 to cb_slot[0..17]
   // so forward shaders (glass, blouses, reflector outfits, hair) sample our 4096 steady shadow sheet, upgrade Cascade 0
   // to the zoomed 4096 close-up near tile (cb_slot[12..15]) whenever SharpCloseShadows is active, apply mrlr vAmbSpcScl
   // (cb_slot[16].xyz) to stage camera-fade props so fading geometry matches deferred reflections, and replace whole-object
   // camera fade (atColor.w < 0.995) with a smooth 3D per-pixel Camera Fade-Sphere around the camera lens (cb_slot[17]).
   inline Tokens RedirectForwardShadows(const uint32_t* tokens, size_t count, uint32_t vsmof_reg, uint32_t scsmd_reg, uint32_t scsm2d_reg, uint32_t cb_slot = 6u, int vamb_param_reg = -1, int veye_reg = -1, int atcolor_reg = -1, bool* out_fade_patched = nullptr)
   {
      if (out_fade_patched) *out_fade_patched = false;
      std::vector<Instruction> code;
      if (!Parse(tokens, count, code)) return {};
      size_t first_cb_dcl = SIZE_MAX;
      for (size_t i = 0; i < code.size(); i++)
      {
         if (code[i].opcode == op_dcl_constant_buffer)
         {
            const uint32_t* t = tokens + code[i].start;
            if (code[i].length >= 4 && t[2] == cb_slot) return {}; // Already uses cb_slot
            if (first_cb_dcl == SIZE_MAX) first_cb_dcl = i;
         }
      }
      if (first_cb_dcl == SIZE_MAX) return {};

      Tokens out(tokens, tokens + count);
      uint32_t rewritten = 0;
      for (const Instruction& inst : code)
      {
         const uint32_t op = inst.opcode;
         const bool is_decl = op == op_custom_data || (op >= 88u && op <= 106u) || (op >= 113u && op <= 120u) || (op >= 143u && op <= 162u);
         if (is_decl) continue;
         size_t pos = inst.start + 1;
         const size_t end = inst.start + inst.length;
         for (uint32_t prev = out[inst.start]; (prev >> 31) != 0 && pos < end;) prev = out[pos++];
         while (pos < end)
         {
            if (!WalkOperandAndRewriteCB(out.data(), pos, end, vsmof_reg, scsmd_reg, scsm2d_reg, cb_slot, rewritten)) return {};
         }
      }
      if (rewritten == 0) return {};

      // Check for the standard 4-instruction Cascade 0/1 selection block (present in 403/404 forward shadow shaders):
      //   movc rUV.(xyz|xyzw|yzw), rCond, vC1, vC0
      //   movc rVsmof.xyzw,        rCond, cb_slot[1], cb_slot[0]
      //   movc rScsmd.xyzw,        rCond, cb_slot[5], cb_slot[4]
      //   movc rScsm2d.(xy|xyzw),  rCond, cb_slot[9], cb_slot[8]
      auto IsStaticCB = [&](const uint32_t* op, uint32_t elem) {
         return (op[0] & 0xFFFFF003u) == 0x00208002u && op[1] == cb_slot && op[2] == elem;
      };
      size_t near_insert_idx = 0;
      uint32_t uv_reg = 0, uv_is_yz = 0, cond_reg = 0, cond_comp = 0;
      uint32_t vsmof_dst = 0, scsmd_dst = 0, scsm2d_dst = 0, scsm2d_mask = mask_xy;
      for (size_t i = 1; i + 2 < code.size(); i++)
      {
         if (code[i - 1].opcode != op_movc || code[i].opcode != op_movc || code[i + 1].opcode != op_movc || code[i + 2].opcode != op_movc) continue;
         if (code[i - 1].length != 9 || code[i].length != 11 || code[i + 1].length != 11 || code[i + 2].length != 11) continue;
         const uint32_t* t_uv = out.data() + code[i - 1].start;
         const uint32_t* t_v0 = out.data() + code[i].start;
         const uint32_t* t_s1 = out.data() + code[i + 1].start;
         const uint32_t* t_s2 = out.data() + code[i + 2].start;
         if (!IsWrite(t_v0 + 1, temp, mask_xyzw) || !IsTemp(t_v0 + 3) || !IsStaticCB(t_v0 + 5, 1u) || !IsStaticCB(t_v0 + 8, 0u)) continue;
         if (!IsWrite(t_s1 + 1, temp, mask_xyzw) || !IsTemp(t_s1 + 3) || !IsStaticCB(t_s1 + 5, 5u) || !IsStaticCB(t_s1 + 8, 4u)) continue;
         const uint32_t s2m = (t_s2[1] >> 4) & 0xFu;
         if ((s2m != mask_xy && s2m != mask_xyzw) || !IsWrite(t_s2 + 1, temp, s2m) || !IsTemp(t_s2 + 3) || !IsStaticCB(t_s2 + 5, 9u) || !IsStaticCB(t_s2 + 8, 8u)) continue;
         if (t_uv[4] != t_v0[4] || t_s1[4] != t_v0[4] || t_s2[4] != t_v0[4]) continue; // Same rCond temp
         if ((t_uv[5] & 0xFFFFF000u) != 0x00101000u || (t_uv[7] & 0xFFFFF000u) != 0x00101000u) continue; // vC1, vC0 inputs
         const uint32_t uvm = (t_uv[1] >> 4) & 0xFu;
         const uint32_t uvsw = (t_uv[7] >> 4) & 0xFFu;
         if ((uvm == mask_xyz || uvm == mask_xyzw) && (uvsw & 0x0Fu) == 0x04u) uv_is_yz = 0;
         else if (uvm == mask_yzw && ((uvsw >> 2) & 0x0Fu) == 0x04u) uv_is_yz = 1;
         else continue;
         uv_reg = t_uv[2];
         cond_reg = t_v0[4];
         cond_comp = (t_v0[3] >> 4) & 3u;
         vsmof_dst = t_v0[2];
         scsmd_dst = t_s1[2];
         scsm2d_dst = t_s2[2];
         scsm2d_mask = s2m;
         near_insert_idx = i + 3;
         break;
      }

      std::vector<Edit> edits;
      Tokens dcl;
      Add(dcl, op_dcl_constant_buffer, { { 0x00208E46u, cb_slot, 18u } }); // dcl_constantbuffer cb6[18], immediateIndexed
      edits.push_back({ code[first_cb_dcl].start, 0, std::move(dcl) });

      // For stage forward shaders that omitted vAmbSpcScl (e.g. 0xB796D725 camera-fading railings), multiply the
      // specular cubemap right after "mul rX.xyz, rX.xyzx, cb0[vAmbParam].yyyy" by cb6[16].xyz (= mrlr vAmbSpcScl).
      if (vamb_param_reg >= 0)
      {
         const uint32_t target_cb0_yyyy = 0x00208006u | (yyyy << 4);
         for (size_t i = 0; i < code.size(); i++)
         {
            if (code[i].opcode != op_mul || code[i].length != 8) continue;
            const uint32_t* t = out.data() + code[i].start;
            if (!IsWrite(t + 1, temp, mask_xyz)) continue;
            const uint32_t dst_reg = t[2];
            const bool match_a = IsTemp(t + 3) && t[4] == dst_reg && t[5] == target_cb0_yyyy && t[6] == 0u && t[7] == uint32_t(vamb_param_reg);
            const bool match_b = t[3] == target_cb0_yyyy && t[4] == 0u && t[5] == uint32_t(vamb_param_reg) && IsTemp(t + 6) && t[7] == dst_reg;
            if (match_a || match_b)
            {
               Tokens spc_scl;
               Add(spc_scl, op_mul, { Write(temp, dst_reg, mask_xyz), Read(temp, dst_reg, xyzx), Buffer(cb_slot, 16u, xyzx) });
               edits.push_back({ code[i].start + code[i].length, 0, std::move(spc_scl) });
               break;
            }
         }
      }

      // Detect worldPos input register & atColor epilogue for stage forward camera-fade shaders (48/48 stage _cll shaders):
      // replaces whole-object camera fade (atColor.w < 0.995) with a smooth 3D per-pixel fade sphere around the camera lens
      // while leaving frosted glass / normal translucents (atColor.w >= 0.995) bit-for-bit untouched!
      size_t fade_insert_idx = 0;
      uint32_t fade_world_in = UINT32_MAX, fade_rb_reg = 0;
      if (vamb_param_reg >= 0 && veye_reg >= 0 && atcolor_reg >= 0 && code.size() >= 6)
      {
         auto is_neg_input_xyz = [](const uint32_t* p) {
            return (p[0] & 0xFFFFF00Fu) == 0x80101006u && p[1] == 0x00000041u;
         };
         auto is_cb0_xyz = [&](const uint32_t* p, uint32_t elem) {
            return (p[0] & 0xFFFFF00Fu) == 0x00208006u && p[1] == 0u && p[2] == elem;
         };
         for (size_t i = 0; i < code.size(); i++)
         {
            if (code[i].opcode != op_add || code[i].length != 9) continue;
            const uint32_t* t = out.data() + code[i].start;
            if (!IsWrite(t + 1, temp, mask_xyz)) continue;
            if (is_neg_input_xyz(t + 3) && is_cb0_xyz(t + 6, uint32_t(veye_reg))) { fade_world_in = t[5]; break; }
            if (is_cb0_xyz(t + 3, uint32_t(veye_reg)) && is_neg_input_xyz(t + 6)) { fade_world_in = t[8]; break; }
         }
         if (fade_world_in != UINT32_MAX)
         {
            const size_t scan_lo = code.size() > 12 ? code.size() - 12 : 2;
            for (size_t i = code.size() - 1; i >= scan_lo; i--)
            {
               if (code[i].opcode != op_mad || code[i].length != 9) continue;
               if (code[i - 1].opcode != op_mov || code[i - 1].length != 6) continue;
               if (code[i - 2].opcode != op_add || code[i - 2].length != 11) continue;
               const uint32_t* tm = out.data() + code[i].start;
               const uint32_t* tv = out.data() + code[i - 1].start;
               const uint32_t* ta = out.data() + code[i - 2].start;
               if (!IsWrite(tm + 1, output, mask_xyzw) || tm[2] != 0 || !IsTemp(tm + 3) || !IsTemp(tm + 5) || !IsTemp(tm + 7)) continue;
               if (!IsWrite(tv + 1, temp, mask_xyzw) || tv[2] != tm[6] || !is_cb0_xyz(tv + 3, uint32_t(atcolor_reg))) continue;
               if (!IsWrite(ta + 1, temp, mask_xyzw) || ta[2] != tm[8] || !is_cb0_xyz(ta + 3, uint32_t(atcolor_reg))) continue;
               fade_rb_reg = tm[6];
               fade_insert_idx = i;
               break;
            }
         }
      }

      const bool do_near = (near_insert_idx > 0 && near_insert_idx < code.size());
      const bool do_fade = (fade_insert_idx > 0 && fade_insert_idx < code.size());
      uint32_t n = 0;
      if ((do_near || do_fade) && AddTemp(out.data(), code, edits, n))
      {
         if (do_near)
         {
            Tokens near_code;
            Add(near_code, op_mad, { Write(temp, n, mask_xy), Read(temp, uv_reg, uv_is_yz ? yzxx : xyxx), Buffer(cb_slot, 15u, xyxx), Buffer(cb_slot, 15u, zwzz) });
            Add(near_code, op_lt, { Write(temp, n, mask_z), Number(0.f), BufferOne(cb_slot, 15u, 0) });
            Add(near_code, op_lt, { Write(temp, n, mask_w), Number(0.004f), ReadOne(temp, n, 0) });
            Add(near_code, op_and, { Write(temp, n, mask_z), ReadOne(temp, n, 2), ReadOne(temp, n, 3) });
            Add(near_code, op_lt, { Write(temp, n, mask_w), Number(0.004f), ReadOne(temp, n, 1) });
            Add(near_code, op_and, { Write(temp, n, mask_z), ReadOne(temp, n, 2), ReadOne(temp, n, 3) });
            Add(near_code, op_lt, { Write(temp, n, mask_w), ReadOne(temp, n, 0), Number(0.996f) });
            Add(near_code, op_and, { Write(temp, n, mask_z), ReadOne(temp, n, 2), ReadOne(temp, n, 3) });
            Add(near_code, op_lt, { Write(temp, n, mask_w), ReadOne(temp, n, 1), Number(0.996f) });
            Add(near_code, op_and, { Write(temp, n, mask_z), ReadOne(temp, n, 2), ReadOne(temp, n, 3) });
            Add(near_code, op_movc, { Write(temp, n, mask_z), ReadOne(temp, cond_reg, cond_comp), IntNumber(0), ReadOne(temp, n, 2) });
            if (uv_is_yz)
               Add(near_code, op_movc, { Write(temp, uv_reg, mask_yz), Read(temp, n, zzzz), Read(temp, n, xxyx), Read(temp, uv_reg, xyzw) });
            else
               Add(near_code, op_movc, { Write(temp, uv_reg, mask_xy), Read(temp, n, zzzz), Read(temp, n, xyxx), Read(temp, uv_reg, xyxx) });
            Add(near_code, op_movc, { Write(temp, vsmof_dst, mask_xyzw), Read(temp, n, zzzz), Buffer(cb_slot, 12u, xyzw), Read(temp, vsmof_dst, xyzw) });
            Add(near_code, op_movc, { Write(temp, scsmd_dst, mask_xyzw), Read(temp, n, zzzz), Buffer(cb_slot, 13u, xyzw), Read(temp, scsmd_dst, xyzw) });
            Add(near_code, op_movc, { Write(temp, scsm2d_dst, scsm2d_mask), Read(temp, n, zzzz), Buffer(cb_slot, 14u, scsm2d_mask == mask_xy ? xyxx : xyzw), Read(temp, scsm2d_dst, scsm2d_mask == mask_xy ? xyxx : xyzw) });
            edits.push_back({ code[near_insert_idx].start, 0, std::move(near_code) });
         }
         if (do_fade)
         {
            Tokens fade_code;
            // True 3D Euclidean distance from camera lens: n.x = length(vWorld.xyz - vEye.xyz)
            Add(fade_code, op_add, { Write(temp, n, mask_xyz), Read(input, fade_world_in, xyzx), BufferNegate(0u, uint32_t(veye_reg), xyzx) });
            Add(fade_code, op_dp3, { Write(temp, n, mask_x), Read(temp, n, xyzx), Read(temp, n, xyzx) });
            Add(fade_code, op_sqrt, { Write(temp, n, mask_x), ReadOne(temp, n, 0) });
            // u = saturate((dist - R_inner) * invSpan); s = u*u*(3 - 2*u)
            Add(fade_code, op_add, { Write(temp, n, mask_x), ReadOne(temp, n, 0), BufferOneNegate(cb_slot, 17u, 0) });
            Add(fade_code, op_mul | saturate_bit, { Write(temp, n, mask_x), ReadOne(temp, n, 0), BufferOne(cb_slot, 17u, 1) });
            Add(fade_code, op_mad, { Write(temp, n, mask_y), ReadOne(temp, n, 0), Number(-2.f), Number(3.f) });
            Add(fade_code, op_mul, { Write(temp, n, mask_x), ReadOne(temp, n, 0), ReadOne(temp, n, 0) });
            Add(fade_code, op_mul, { Write(temp, n, mask_x), ReadOne(temp, n, 0), ReadOne(temp, n, 1) });
            // activeFade = saturate((0.995 - atColor.w) * 10.0) * enabled -> 0 on frosted glass (atColor.w == 1.0), 1 on camera-fading props!
            Add(fade_code, op_mad | saturate_bit, { Write(temp, n, mask_y), ReadOne(temp, fade_rb_reg, 3), Number(-10.f), Number(9.95f) });
            Add(fade_code, op_mul, { Write(temp, n, mask_y), ReadOne(temp, n, 1), BufferOne(cb_slot, 17u, 2) });
            // rB.w = lerp(rB.w, s, activeFade): transparent near lens, 100% solid opaque outside sphere!
            Add(fade_code, op_add, { Write(temp, n, mask_x), ReadOne(temp, n, 0), ReadOneNegate(temp, fade_rb_reg, 3) });
            Add(fade_code, op_mad, { Write(temp, fade_rb_reg, mask_w), ReadOne(temp, n, 0), ReadOne(temp, n, 1), ReadOne(temp, fade_rb_reg, 3) });
            edits.push_back({ code[fade_insert_idx].start, 0, std::move(fade_code) });
            if (out_fade_patched) *out_fade_patched = true;
         }
      }
      std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.start < b.start; });
      return Apply(out.data(), out.size(), edits);
   }

   // Injects a universal 3D near-lens IGN-dithered fade sphere into any 4-MRT GBuffer pixel shader (o0..o3)
   // right after dcl_temps using 1 extra temp register and cb_slot[0..1]:
   //   cb[0] = (2.0 / width, -2.0 / height, tanHalfFovX, tanHalfFovY)
   //   cb[1] = (nearInnerCm, invNearSpan, enableFlag, temporalPhase)
   // Unbound-CB safety invariant: vis = (vis - 1.0) * cb[1].z + 1.0 -> when cb is all zeros, vis == 1.0 -> ZERO discards!
   inline Tokens InjectGBufferNearFade(const uint32_t* tokens, size_t count, uint32_t cb_slot = 7u, bool* out_widened_v0 = nullptr)
   {
      if (out_widened_v0) *out_widened_v0 = false;
      std::vector<Instruction> code;
      if (!Parse(tokens, count, code)) return {};

      uint32_t output_mask = 0;
      size_t first_cb_dcl = SIZE_MAX, v0_dcl_idx = SIZE_MAX, temps_idx = SIZE_MAX;
      for (size_t i = 0; i < code.size(); i++)
      {
         const uint32_t* t = tokens + code[i].start;
         const uint32_t op = code[i].opcode;
         if (op == op_dcl_constant_buffer)
         {
            if (code[i].length >= 4 && t[2] == cb_slot) return {}; // Already uses cb_slot
            if (first_cb_dcl == SIZE_MAX) first_cb_dcl = i;
         }
         else if (op == op_dcl_output && code[i].length == 3 && ((t[1] >> 12) & 0xFFu) == output && t[2] < 8u)
         {
            output_mask |= (1u << t[2]);
         }
         else if (op == op_dcl_input_ps_siv && code[i].length == 4 && ((t[1] >> 12) & 0xFFu) == input && t[2] == 0u && t[3] == 1u)
         {
            v0_dcl_idx = i;
         }
         else if (op == op_dcl_temps && code[i].length == 2)
         {
            temps_idx = i;
         }
      }
      if ((output_mask & 0xFu) != 0xFu || v0_dcl_idx == SIZE_MAX || temps_idx == SIZE_MAX) return {};

      size_t first_exec = temps_idx + 1;
      while (first_exec < code.size())
      {
         const uint32_t op = code[first_exec].opcode;
         const bool is_decl = op == op_custom_data || (op >= 88u && op <= 106u) || (op >= 113u && op <= 120u) || (op >= 143u && op <= 162u);
         if (!is_decl) break;
         first_exec++;
      }
      if (first_exec >= code.size()) return {};

      std::vector<Edit> edits;
      const uint32_t v0_op = tokens[code[v0_dcl_idx].start + 1];
      const uint32_t v0_mask = (v0_op >> 4) & 0xFu;
      constexpr uint32_t need_mask = mask_x | mask_y | mask_w; // 0xB
      if ((v0_mask & need_mask) != need_mask)
      {
         const uint32_t widened = (v0_op & ~0xF0u) | ((v0_mask | need_mask) << 4);
         edits.push_back({ code[v0_dcl_idx].start + 1, 1, { widened } });
         if (out_widened_v0) *out_widened_v0 = true;
      }

      Tokens dcl;
      Add(dcl, op_dcl_constant_buffer, { { 0x00208E46u, cb_slot, 2u } }); // dcl_constantbuffer cb7[2], immediateIndexed
      const size_t cb_insert = (first_cb_dcl != SIZE_MAX) ? code[first_cb_dcl].start : code[temps_idx].start;
      edits.push_back({ cb_insert, 0, std::move(dcl) });

      uint32_t n = 0;
      if (!AddTemp(tokens, code, edits, n)) return {};

      Tokens fade;
      // viewZ = 1.0 / max(v0.w, 1e-6) (uses op_div so both ps_4_0 and ps_5_0 validate cleanly)
      Add(fade, op_max, { Write(temp, n, mask_z), ReadOne(input, 0, 3), Number(1e-6f) });
      Add(fade, op_div, { Write(temp, n, mask_z), Number(1.f), ReadOne(temp, n, 2) });
      // ndc = v0.xy * cb7[0].xy + (-1.0, 1.0); viewXY = ndc * cb7[0].zw * viewZ
      Add(fade, op_mad, { Write(temp, n, mask_xy), Read(input, 0, xyxx), Buffer(cb_slot, 0u, xyxx), Vec4(-1.f, 1.f, 0.f, 0.f) });
      Add(fade, op_mul, { Write(temp, n, mask_xy), Read(temp, n, xyxx), Buffer(cb_slot, 0u, zwzz) });
      Add(fade, op_mul, { Write(temp, n, mask_xy), Read(temp, n, xyxx), Read(temp, n, zzzz) });
      // dist3D = sqrt(dot(viewXY, viewXY) + viewZ * viewZ)
      Add(fade, op_dp3, { Write(temp, n, mask_x), Read(temp, n, xyzx), Read(temp, n, xyzx) });
      Add(fade, op_sqrt, { Write(temp, n, mask_x), ReadOne(temp, n, 0) });
      // u = saturate((dist3D - cb7[1].x) * cb7[1].y); vis = u*u*(3 - 2*u)
      Add(fade, op_add, { Write(temp, n, mask_x), ReadOne(temp, n, 0), BufferOneNegate(cb_slot, 1u, 0) });
      Add(fade, op_mul | saturate_bit, { Write(temp, n, mask_x), ReadOne(temp, n, 0), BufferOne(cb_slot, 1u, 1) });
      Add(fade, op_mad, { Write(temp, n, mask_y), ReadOne(temp, n, 0), Number(-2.f), Number(3.f) });
      Add(fade, op_mul, { Write(temp, n, mask_x), ReadOne(temp, n, 0), ReadOne(temp, n, 0) });
      // Unbound-CB safety invariant: vis = (vis - 1.0) * cb7[1].z + 1.0 (0 when unbound -> vis = 1.0 -> zero discards)
      Add(fade, op_mad, { Write(temp, n, mask_x), ReadOne(temp, n, 0), ReadOne(temp, n, 1), Number(-1.f) });
      Add(fade, op_mad, { Write(temp, n, mask_z), ReadOne(temp, n, 0), BufferOne(cb_slot, 1u, 2), Number(1.f) });
      // IGN dither: frac(52.9829189 * frac(dot(v0.xy + cb7[1].w * float2(5.588238, 11.31), float2(0.06711056, 0.00583715)))) * 0.998
      Add(fade, op_mad, { Write(temp, n, mask_xy), Buffer(cb_slot, 1u, wwww), Vec4(5.588238f, 11.31f, 0.f, 0.f), Read(input, 0, xyxx) });
      Add(fade, op_dp2, { Write(temp, n, mask_y), Read(temp, n, xyxx), Vec4(0.06711056f, 0.00583715f, 0.f, 0.f) });
      Add(fade, op_frc, { Write(temp, n, mask_y), ReadOne(temp, n, 1) });
      Add(fade, op_mul, { Write(temp, n, mask_y), ReadOne(temp, n, 1), Number(52.9829189f) });
      Add(fade, op_frc, { Write(temp, n, mask_y), ReadOne(temp, n, 1) });
      Add(fade, op_mul, { Write(temp, n, mask_y), ReadOne(temp, n, 1), Number(0.998f) });
      // if (vis < dither) discard;
      Add(fade, op_lt, { Write(temp, n, mask_w), ReadOne(temp, n, 2), ReadOne(temp, n, 1) });
      Add(fade, op_discard | 0x00040000u, { ReadOne(temp, n, 3) });
      edits.push_back({ code[first_exec].start, 0, std::move(fade) });

      std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.start < b.start; });
      return Apply(tokens, count, edits);
   }

   // Softly tames extreme "colored oil" rim radiance in rS.xyz while leaving subtle rim (peak <= knee) 100% untouched.
   // Exact algebraic identity: when over = max(peak - knee, 0),
   //   scale = (knee + over / (1 + over * rate)) / (knee + over)
   //   -> equals EXACT 1.0 whenever peak <= knee (over == 0), and equals softPeak / peak whenever peak > knee!
   // Uses ONLY rS.w and rT.w as scratch (leaves rT.xyz untouched!).
   inline void EmitSoftDeOilRim(Tokens& out, uint32_t rS, uint32_t rT, float knee, float compress_rate, float desat_slope, float desat_max)
   {
      // rS.w = peak = max(rS.r, max(rS.g, rS.b))
      Add(out, op_max, { Write(temp, rS, mask_w), ReadOne(temp, rS, 0), ReadOne(temp, rS, 1) });
      Add(out, op_max, { Write(temp, rS, mask_w), ReadOne(temp, rS, 3), ReadOne(temp, rS, 2) });
      // rT.w = over = max(peak - knee, 0.0)
      Add(out, op_add, { Write(temp, rT, mask_w), ReadOne(temp, rS, 3), Number(-knee) });
      Add(out, op_max, { Write(temp, rT, mask_w), ReadOne(temp, rT, 3), Number(0.f) });
      // rS.w = softPeak = knee + over / (1.0 + over * compress_rate)
      Add(out, op_mad, { Write(temp, rS, mask_w), ReadOne(temp, rT, 3), Number(compress_rate), Number(1.f) });
      Add(out, op_div, { Write(temp, rS, mask_w), ReadOne(temp, rT, 3), ReadOne(temp, rS, 3) });
      Add(out, op_add, { Write(temp, rS, mask_w), ReadOne(temp, rS, 3), Number(knee) });
      // rS.xyz = rS.xyz * softPeak / (knee + over)
      Add(out, op_mul, { Write(temp, rS, mask_xyz), Read(temp, rS, xyzx), Read(temp, rS, wwww) });
      Add(out, op_add, { Write(temp, rS, mask_w), ReadOne(temp, rT, 3), Number(knee) });
      Add(out, op_div, { Write(temp, rS, mask_xyz), Read(temp, rS, xyzx), Read(temp, rS, wwww) });
      // desat = saturate(over * desat_slope) * desat_max -> rT.w (exact 0 when peak <= knee)
      Add(out, op_mul | saturate_bit, { Write(temp, rT, mask_w), ReadOne(temp, rT, 3), Number(desat_slope) });
      Add(out, op_mul, { Write(temp, rT, mask_w), ReadOne(temp, rT, 3), Number(desat_max) });
      // rS.xyz = rS.xyz * (1 - desat) + luma * desat
      Add(out, op_dp3, { Write(temp, rS, mask_w), Read(temp, rS, xyzx), Vec4(0.299f, 0.587f, 0.114f, 0.f) });
      Add(out, op_mul, { Write(temp, rS, mask_w), ReadOne(temp, rS, 3), ReadOne(temp, rT, 3) });
      Add(out, op_add, { Write(temp, rT, mask_w), ReadOneNegate(temp, rT, 3), Number(1.f) });
      Add(out, op_mad, { Write(temp, rS, mask_xyz), Read(temp, rS, xyzx), Read(temp, rT, wwww), Read(temp, rS, wwww) });
   }

   // Injects character-only depth-aware dilated RTGI + ambient light removal + directional sculpting into forward character shaders
   // (sailor blouses 0x76FAB128, Reflector outfits 0x8706CDC6, trim 0x2ABDFFF0, sheer 0x06AA313E, accessories 0xB7F38D03, and all 24 hair shaders).
   // Must run AFTER RedirectForwardShadows (cb_slot already declared); widens cb_slot to 21 float4s and declares t22/t23.
   //   cb[cb_slot][19] = (480.0 / targetW, 270.0 / targetH, giStrength, aoStrength)   (gi/ao == 0 -> bit-exact vanilla!)
   //   cb[cb_slot][20] = (479.0, 269.0, isHair, rimTameEnable)
   inline Tokens InjectForwardCharaGI(const uint32_t* tokens, size_t count, int amb_lit_reg, int amb_dif_slot, uint32_t cb_slot = 6u, uint32_t tex_gi_slot = 22u, uint32_t tex_dir_slot = 23u)
   {
      if (amb_lit_reg < 0 || amb_dif_slot < 0) return {};
      std::vector<Instruction> code;
      if (!Parse(tokens, count, code)) return {};

      size_t cb_dcl_idx = SIZE_MAX, first_res_dcl = SIZE_MAX;
      uint32_t pos_reg = UINT32_MAX;
      for (size_t i = 0; i < code.size(); i++)
      {
         const uint32_t* t = tokens + code[i].start;
         const uint32_t op = code[i].opcode;
         if (op == op_dcl_constant_buffer && code[i].length == 4 && t[2] == cb_slot) cb_dcl_idx = i;
         else if (op == op_dcl_resource && code[i].length >= 4)
         {
            if (t[2] == tex_gi_slot || t[2] == tex_dir_slot) return {};
            if (first_res_dcl == SIZE_MAX) first_res_dcl = i;
         }
         else if (op == op_dcl_input_ps_siv && code[i].length == 4 && ((t[1] >> 12) & 0xFFu) == input && t[3] == 1u)
         {
            if (((t[1] >> 4) & mask_xy) == mask_xy) pos_reg = t[2];
         }
      }
      if (cb_dcl_idx == SIZE_MAX || first_res_dcl == SIZE_MAX || pos_reg == UINT32_MAX) return {};

      // 1. Find world normal temp register from "sample_indexable(texturecube) rDst, rNorm, t[amb_dif_slot], s..."
      size_t cub_idx = SIZE_MAX;
      uint32_t norm_reg = 0, norm_swiz = xyzx;
      for (size_t i = 0; i < code.size(); i++)
      {
         if (code[i].opcode != op_sample) continue;
         const uint32_t* t = tokens + code[i].start;
         size_t opnd = 1;
         while (opnd < code[i].length && (t[opnd - 1] >> 31) != 0) opnd++;
         if (opnd + 8 != code[i].length) continue;
         if ((t[opnd + 4] & 0x000FF000u) != 0x00007000u || t[opnd + 5] != uint32_t(amb_dif_slot)) continue;
         if (!IsTemp(t + opnd + 2)) continue;
         const uint32_t dst_mask = (t[opnd] >> 4) & 0xFu;
         if (!Is3Mask(dst_mask)) continue;
         norm_reg = t[opnd + 3];
         norm_swiz = ExtractLogicalSwizzle((t[opnd + 2] >> 4) & 0xFFu, dst_mask);
         cub_idx = i;
         break;
      }
      if (cub_idx == SIZE_MAX) return {};

      // 2. Find the exact ambLit (cb0[amb_lit_reg]) combine right after the cubemap sample
      auto is_static_cb0 = [](const uint32_t* op, uint32_t reg) {
         return (op[0] & 0xFFFFF003u) == 0x00208002u && op[1] == 0u && op[2] == reg;
      };
      size_t combine_idx = SIZE_MAX;
      uint32_t amb_reg = 0, amb_mask = mask_xyz;
      for (size_t i = cub_idx + 1; i < code.size() && i <= cub_idx + 24; i++)
      {
         const uint32_t* t = tokens + code[i].start;
         const uint32_t op = code[i].opcode;
         // Pattern A (ilaScale): mul rTmp.m3, rScl, cb0[amb_lit_reg] -> mad rAmb.m3, rAmb, rScl2, rTmp
         if (op == op_mul && code[i].length == 8 && IsTemp(t + 1) && IsTemp(t + 3) && is_static_cb0(t + 5, uint32_t(amb_lit_reg)) && i + 1 < code.size())
         {
            const uint32_t m1 = (t[1] >> 4) & 0xFu;
            const uint32_t rTmp = t[2];
            const uint32_t* tn = tokens + code[i + 1].start;
            if (Is3Mask(m1) && code[i + 1].opcode == op_mad && code[i + 1].length == 9 && IsTemp(tn + 1) && IsTemp(tn + 3) && IsTemp(tn + 5) && IsTemp(tn + 7) && tn[4] == tn[2] && tn[8] == rTmp)
            {
               const uint32_t m2 = (tn[1] >> 4) & 0xFu;
               if (Is3Mask(m2))
               {
                  amb_reg = tn[2];
                  amb_mask = m2;
                  combine_idx = i + 1;
                  break;
               }
            }
         }
         // Pattern B (no ilaScale): mad rAmb.m3, rAmb, cb0[any], cb0[amb_lit_reg]
         if (op == op_mad && code[i].length == 11 && IsTemp(t + 1) && IsTemp(t + 3) && t[4] == t[2] && (t[5] & 0xFFFFF003u) == 0x00208002u && t[6] == 0u && is_static_cb0(t + 8, uint32_t(amb_lit_reg)))
         {
            const uint32_t m = (t[1] >> 4) & 0xFu;
            if (Is3Mask(m))
            {
               amb_reg = t[2];
               amb_mask = m;
               combine_idx = i;
               break;
            }
         }
         // Pattern C (plain add): add rAmb.m3, rAmb, cb0[amb_lit_reg]
         if (op == op_add && code[i].length == 8 && IsTemp(t + 1) && IsTemp(t + 3) && t[4] == t[2] && is_static_cb0(t + 5, uint32_t(amb_lit_reg)))
         {
            const uint32_t m = (t[1] >> 4) & 0xFu;
            if (Is3Mask(m))
            {
               amb_reg = t[2];
               amb_mask = m;
               combine_idx = i;
               break;
            }
         }
      }
      if (combine_idx == SIZE_MAX) return {};

      std::vector<Edit> edits;
      const uint32_t cur_cb_elems = tokens[code[cb_dcl_idx].start + 3];
      if (cur_cb_elems < 21u)
         edits.push_back({ code[cb_dcl_idx].start + 3, 1, { 21u } });
      Tokens res_dcls = {
         0x04001858u, 0x00107000u, tex_gi_slot,  0x00005555u,
         0x04001858u, 0x00107000u, tex_dir_slot, 0x00005555u
      };
      edits.push_back({ code[first_res_dcl].start, 0, std::move(res_dcls) });

      uint32_t rA = 0;
      if (!AddTemps(tokens, code, edits, 3u, rA)) return {};
      const uint32_t rB = rA + 1u, rC = rA + 2u;

      Tokens gi;
      // 1. Clamped integer coords into 480x270 character-only dilated GI/Dir field
      Add(gi, op_mul, { Write(temp, rA, mask_xy), Read(input, pos_reg, xyxx), Buffer(cb_slot, 19u, xyxx) });
      Add(gi, op_max, { Write(temp, rA, mask_xy), Read(temp, rA, xyxx), Zeros() });
      Add(gi, op_min, { Write(temp, rA, mask_xy), Read(temp, rA, xyxx), Buffer(cb_slot, 20u, xyxx) });
      Add(gi, op_ftoi, { Write(temp, rA, mask_xy), Read(temp, rA, xyxx) });
      Add(gi, op_mov, { Write(temp, rA, mask_zw), Zeros() });
      // 2. Load t22 (gi.rgb, effAO) -> rB, t23 (domDir.xyz, validDepth) -> rA
      Add(gi, op_ld | 0x80000000u, { { 0x800000C2u, 0x00155543u }, Write(temp, rB, mask_xyzw), Read(temp, rA, xyzw), { 0x00107E46u, tex_gi_slot } });
      Add(gi, op_ld | 0x80000000u, { { 0x800000C2u, 0x00155543u }, Write(temp, rA, mask_xyzw), Read(temp, rA, xyzw), { 0x00107E46u, tex_dir_slot } });
      // 3. valid = (rA.w > 0) ? 1.0 : 0.0 -> rA.w
      Add(gi, op_lt, { Write(temp, rA, mask_w), Number(0.f), ReadOne(temp, rA, 3) });
      Add(gi, op_movc, { Write(temp, rA, mask_w), ReadOne(temp, rA, 3), Number(1.f), Number(0.f) });
      // 4. Directional shading from domDir (rA.xyz) vs world normal (norm_reg.<norm_swiz>)
      Add(gi, op_dp3, { Write(temp, rC, mask_x), Read(temp, rA, xyzx), Read(temp, rA, xyzx) });          // dirLenSq
      Add(gi, op_sqrt | saturate_bit, { Write(temp, rC, mask_y), ReadOne(temp, rC, 0) });                 // aniso = saturate(dirLen)
      Add(gi, op_max, { Write(temp, rC, mask_x), ReadOne(temp, rC, 0), Number(1e-6f) });
      Add(gi, op_rsq, { Write(temp, rC, mask_x), ReadOne(temp, rC, 0) });                                 // invLen
      Add(gi, op_dp3, { Write(temp, rC, mask_z), Read(temp, norm_reg, norm_swiz), Read(temp, rA, xyzx) });
      Add(gi, op_mul, { Write(temp, rC, mask_z), ReadOne(temp, rC, 2), ReadOne(temp, rC, 0) });           // domNdotL
      Add(gi, op_mad | saturate_bit, { Write(temp, rC, mask_z), ReadOne(temp, rC, 2), Number(0.5f), Number(0.5f) }); // lobe in [0,1]
      Add(gi, op_mad, { Write(temp, rC, mask_z), ReadOne(temp, rC, 2), Number(0.72f), Number(0.66f) });   // clothLobe in [0.66, 1.38]
      // activeGI = valid * saturate(cb6[19].z) -> rC.w
      Add(gi, op_mov | saturate_bit, { Write(temp, rC, mask_w), BufferOne(cb_slot, 19u, 2) });
      Add(gi, op_mul, { Write(temp, rC, mask_w), ReadOne(temp, rC, 3), ReadOne(temp, rA, 3) });
      // dirAmb = 1 + (clothLobe - 1) * (aniso * 0.38 * activeGI) -> rA.x
      // dirBounce = 1 + (clothLobe - 1) * (aniso * 0.55) -> rA.y
      Add(gi, op_add, { Write(temp, rC, mask_z), ReadOne(temp, rC, 2), Number(-1.f) });
      Add(gi, op_mul, { Write(temp, rA, mask_y), ReadOne(temp, rC, 1), Number(0.55f) });
      Add(gi, op_mad, { Write(temp, rA, mask_y), ReadOne(temp, rC, 2), ReadOne(temp, rA, 1), Number(1.f) });
      Add(gi, op_mul, { Write(temp, rA, mask_x), ReadOne(temp, rC, 1), Number(0.38f) });
      Add(gi, op_mul, { Write(temp, rA, mask_x), ReadOne(temp, rA, 0), ReadOne(temp, rC, 3) });
      Add(gi, op_mad, { Write(temp, rA, mask_x), ReadOne(temp, rC, 2), ReadOne(temp, rA, 0), Number(1.f) });
      // 5. Ambient light removal from visibility effAO (rB.w: 1=open/bright, 0=occluded):
      //    occ = saturate(1.0 - effAO), aoOccEff = occ * saturate(aoStr * 0.72) * valid
      Add(gi, op_add | saturate_bit, { Write(temp, rC, mask_x), ReadOneNegate(temp, rB, 3), Number(1.f) });
      Add(gi, op_mul | saturate_bit, { Write(temp, rC, mask_y), BufferOne(cb_slot, 19u, 3), Number(0.72f) });
      Add(gi, op_mul, { Write(temp, rC, mask_x), ReadOne(temp, rC, 0), ReadOne(temp, rC, 1) });
      Add(gi, op_mul, { Write(temp, rC, mask_x), ReadOne(temp, rC, 0), ReadOne(temp, rA, 3) });
      Add(gi, op_mad, { Write(temp, rC, mask_y), BufferOne(cb_slot, 20u, 2), Number(0.04f), Number(0.54f) }); // ambFloor (0.54 cloth / 0.58 hair)
      Add(gi, op_mad, { Write(temp, rC, mask_z), ReadOne(temp, rC, 3), Number(-0.06f), Number(1.f) });        // baseAmb (1.0 off, 0.94 active)
      // Hair uses gentler AO removal (-0.36 vs -0.50 on cloth) so white sailor blouses & hair stay luminous and never turn dark gray
      Add(gi, op_mad, { Write(temp, rB, mask_w), BufferOne(cb_slot, 20u, 2), Number(0.14f), Number(-0.50f) });
      Add(gi, op_mad, { Write(temp, rC, mask_x), ReadOne(temp, rC, 0), ReadOne(temp, rB, 3), Number(1.f) });  // 1 - aoOccEff * (0.50 cloth / 0.36 hair)
      Add(gi, op_mul, { Write(temp, rC, mask_x), ReadOne(temp, rC, 0), ReadOne(temp, rC, 2) });
      Add(gi, op_max, { Write(temp, rC, mask_x), ReadOne(temp, rC, 0), ReadOne(temp, rC, 1) });               // ambScale
      Add(gi, op_mul, { Write(temp, rA, mask_x), ReadOne(temp, rC, 0), ReadOne(temp, rA, 0) });               // totalAmbMul
      // 6. Directional colored RTGI bounce (rB.xyz): 82% chroma + soft-knee cap at 0.38
      Add(gi, op_dp3, { Write(temp, rC, mask_x), Read(temp, rB, xyzx), Vec4(0.299f, 0.587f, 0.114f, 0.f) });
      Add(gi, op_mul, { Write(temp, rC, mask_x), ReadOne(temp, rC, 0), Number(0.18f) });
      Add(gi, op_mad, { Write(temp, rB, mask_xyz), Read(temp, rB, xyzx), Vec4(0.82f, 0.82f, 0.82f, 0.f), Read(temp, rC, xxxx) });
      Add(gi, op_mul, { Write(temp, rC, mask_y), BufferOne(cb_slot, 19u, 2), Number(0.85f) });
      Add(gi, op_mul, { Write(temp, rC, mask_y), ReadOne(temp, rC, 1), ReadOne(temp, rA, 3) });
      Add(gi, op_mul, { Write(temp, rC, mask_y), ReadOne(temp, rC, 1), ReadOne(temp, rA, 1) });
      Add(gi, op_mul, { Write(temp, rB, mask_xyz), Read(temp, rB, xyzx), Read(temp, rC, yyyy) });
      Add(gi, op_dp3, { Write(temp, rC, mask_x), Read(temp, rB, xyzx), Vec4(0.299f, 0.587f, 0.114f, 0.f) });
      Add(gi, op_add, { Write(temp, rC, mask_y), ReadOne(temp, rC, 0), Number(-0.38f) });
      Add(gi, op_max, { Write(temp, rC, mask_y), ReadOne(temp, rC, 1), Number(0.f) });
      Add(gi, op_mad, { Write(temp, rC, mask_z), ReadOne(temp, rC, 1), Number(1.6f), Number(1.f) });
      Add(gi, op_div, { Write(temp, rC, mask_z), ReadOne(temp, rC, 1), ReadOne(temp, rC, 2) });
      Add(gi, op_add, { Write(temp, rC, mask_z), ReadOne(temp, rC, 2), Number(0.38f) });
      Add(gi, op_mul, { Write(temp, rB, mask_xyz), Read(temp, rB, xyzx), Read(temp, rC, zzzz) });
      Add(gi, op_add, { Write(temp, rC, mask_z), ReadOne(temp, rC, 1), Number(0.38f) });
      Add(gi, op_div, { Write(temp, rB, mask_xyz), Read(temp, rB, xyzx), Read(temp, rC, zzzz) });
      // 7. Apply to ambient register: rAmb = rAmb * totalAmbMul + bounce (preserves exact 3-channel write mask)
      Add(gi, op_mov, { Write(temp, rC, mask_xyz), Read(temp, amb_reg, UnpackSwizzle(amb_mask)) });
      Add(gi, op_mad, { Write(temp, rC, mask_xyz), Read(temp, rC, xyzx), Read(temp, rA, xxxx), Read(temp, rB, xyzx) });
      Add(gi, op_mov, { Write(temp, amb_reg, amb_mask), Read(temp, rC, PackSwizzle(amb_mask)) });

      edits.push_back({ code[combine_idx].start + code[combine_idx].length, 0, std::move(gi) });
      std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.start < b.start; });
      return Apply(tokens, count, edits);
   }

   // Tames extreme "colored oil" rim blowups from ALR (alrPrms[3] screen-blended grazing rim) and RampRim (rampRimPackedParams[1]
   // hard-stepped Y=0.5 saturated rim) across deferred _dsgb and forward _cll character shaders, preserving subtle tasteful rims intact.
   // When cb_slot == UINT32_MAX (deferred _dsgb), applies unconditionally (toggled via PS swap).
   // When cb_slot != UINT32_MAX (forward _cll), blends cleanly via cb[cb_slot][enable_elem][enable_comp] (0 = bit-exact vanilla, 1 = tamed).
   inline Tokens TameAlrAndRampRim(const uint32_t* tokens, size_t count, int alr_reg, int ramp_rim_reg, int ramp_rim_thres_reg, int ramp_rim_thres_comp, uint32_t cb_slot = UINT32_MAX, uint32_t enable_elem = 20u, uint32_t enable_comp = 3u)
   {
      if (alr_reg < 0 && (ramp_rim_reg < 0 || ramp_rim_thres_reg < 0)) return {};
      std::vector<Instruction> code;
      if (!Parse(tokens, count, code)) return {};

      auto is_static_cb0 = [](const uint32_t* op, uint32_t reg) {
         return (op[0] & 0xFFFFF003u) == 0x00208002u && op[1] == 0u && op[2] == reg;
      };
      auto is_cb0_one = [](const uint32_t* op, uint32_t reg, uint32_t comp) {
         return op[0] == (0x0020800Au | (comp << 4)) && op[1] == 0u && op[2] == reg;
      };
      auto is_neg_temp = [](const uint32_t* op) {
         return (op[0] & 0xFFFFF00Fu) == 0x80100006u && op[1] == 0x00000041u;
      };
      auto is_input_op = [](const uint32_t* op) {
         return (op[0] & 0xFFFFF000u) == 0x00101000u;
      };

      size_t cb_dcl_idx = SIZE_MAX;
      if (cb_slot != UINT32_MAX)
      {
         for (size_t i = 0; i < code.size(); i++)
         {
            const uint32_t* t = tokens + code[i].start;
            if (code[i].opcode == op_dcl_constant_buffer && code[i].length == 4 && t[2] == cb_slot)
            {
               cb_dcl_idx = i;
               break;
            }
         }
         if (cb_dcl_idx == SIZE_MAX) return {};
      }

      // 1. Locate ALR 3-instruction screen-blend sequence at cb0[alr_reg + 3]
      size_t alr_idx = SIZE_MAX;
      uint32_t alr_tmp_reg = 0, alr_tmp_mask = 0, alr_rim_reg = 0, alr_rim_swiz = 0;
      uint32_t alr_out_reg = 0, alr_out_mask = 0, alr_base_reg = 0, alr_base_swiz = 0;
      uint32_t alr_sat_bit = 0;
      if (alr_reg >= 0)
      {
         const uint32_t reg3 = uint32_t(alr_reg + 3);
         for (size_t i = 0; i + 2 < code.size(); i++)
         {
            if (code[i].opcode != op_mul || code[i].length != 8) continue;
            if (code[i + 1].opcode != op_mad || code[i + 1].length != 10) continue;
            if (code[i + 2].opcode != op_mad || code[i + 2].length != 10) continue;
            const uint32_t* t1 = tokens + code[i].start;
            const uint32_t* t2 = tokens + code[i + 1].start;
            const uint32_t* t3 = tokens + code[i + 2].start;
            if (!IsTemp(t1 + 1) || !IsTemp(t1 + 3) || !is_static_cb0(t1 + 5, reg3)) continue;
            const uint32_t m1 = (t1[1] >> 4) & 0xFu;
            if (!Is3Mask(m1)) continue;
            if (!IsTemp(t2 + 1) || !is_neg_temp(t2 + 3) || !IsTemp(t2 + 6) || !IsTemp(t2 + 8)) continue;
            if (t2[7] != t1[2] || t2[5] != t2[9]) continue;
            if (!IsTemp(t3 + 1) || !IsTemp(t3 + 3) || t3[4] != t1[4] || !is_static_cb0(t3 + 5, reg3) || !IsTemp(t3 + 8) || t3[9] != t2[2]) continue;
            const uint32_t m3 = (t3[1] >> 4) & 0xFu;
            if (!Is3Mask(m3)) continue;
            alr_idx = i;
            alr_tmp_reg = t1[2];
            alr_tmp_mask = m1;
            alr_rim_reg = t1[4];
            alr_rim_swiz = ExtractLogicalSwizzle((t1[3] >> 4) & 0xFFu, m1);
            alr_out_reg = t3[2];
            alr_out_mask = m3;
            alr_base_reg = t3[9];
            alr_base_swiz = (t3[8] >> 4) & 0xFFu;
            alr_sat_bit = t3[0] & saturate_bit;
            break;
         }
      }

      // 2. Locate RampRim sequence (ge -> lt -> and ... mul cb0[rr1] -> mad -> [opt mad] -> movc)
      size_t rr_ge_idx = SIZE_MAX, rr_mul_idx = SIZE_MAX, rr_movc_idx = SIZE_MAX;
      uint32_t rr_cond_reg = 0, rr_cond_comp = 0, rr_val_reg = 0, rr_val_comp = 0;
      uint32_t rr_mask_reg = 0, rr_mask_comp = 0;
      uint32_t rr_vin_reg = 0, rr_vin_comp = 0;
      uint32_t rr_tint_reg = 0, rr_tint_mask = 0;
      uint32_t rr_base_reg = 0, rr_base_swiz = 0, rr_base_log_swiz = 0;
      uint32_t rr_dst_reg = 0, rr_dst_mask = 0;
      uint32_t rr_movc_t_swiz = 0, rr_false_reg = 0, rr_false_swiz = 0;
      if (ramp_rim_reg >= 0 && ramp_rim_thres_reg >= 0 && ramp_rim_thres_comp >= 0)
      {
         const uint32_t rr1 = uint32_t(ramp_rim_reg + 1);
         const uint32_t th_reg = uint32_t(ramp_rim_thres_reg);
         const uint32_t th_comp = uint32_t(ramp_rim_thres_comp);
         for (size_t i = 0; i + 8 < code.size(); i++)
         {
            if (code[i].opcode != op_ge || code[i].length != 8) continue;
            const uint32_t* tge = tokens + code[i].start;
            if (!IsTemp(tge + 1) || !IsTemp(tge + 3) || !is_cb0_one(tge + 5, th_reg, th_comp)) continue;
            const uint32_t cm = (tge[1] >> 4) & 0xFu;
            if (!Is1Mask(cm)) continue;
            const uint32_t cond_r = tge[2], cond_c = MaskToComp(cm);
            if (code[i + 1].opcode != op_lt || code[i + 1].length != 7) continue;
            if (code[i + 2].opcode != op_and || code[i + 2].length != 7) continue;
            const uint32_t* tlt = tokens + code[i + 1].start;
            const uint32_t* tand = tokens + code[i + 2].start;
            if (!IsTemp(tlt + 1) || tlt[3] != 0x00004001u || tlt[4] != 0u || !is_input_op(tlt + 5)) continue;
            const uint32_t mm = (tlt[1] >> 4) & 0xFu;
            if (!Is1Mask(mm)) continue;
            const uint32_t mask_r = tlt[2], mask_c = MaskToComp(mm);
            if (!IsTemp(tand + 1) || tand[2] != cond_r || ((tand[1] >> 4) & 0xFu) != cm) continue;
            const bool a_is_cond = IsTemp(tand + 3) && tand[4] == cond_r && (((tand[3] >> 4) & 3u) == cond_c);
            const bool b_is_mask = IsTemp(tand + 5) && tand[6] == mask_r && (((tand[5] >> 4) & 3u) == mask_c);
            const bool a_is_mask = IsTemp(tand + 3) && tand[4] == mask_r && (((tand[3] >> 4) & 3u) == mask_c);
            const bool b_is_cond = IsTemp(tand + 5) && tand[6] == cond_r && (((tand[5] >> 4) & 3u) == cond_c);
            if (!((a_is_cond && b_is_mask) || (a_is_mask && b_is_cond))) continue;

            bool found_tail = false;
            for (size_t j = i + 4; j + 2 < code.size() && j <= i + 15; j++)
            {
               if (code[j].opcode != op_mul || code[j].length != 8) continue;
               const uint32_t* tmul = tokens + code[j].start;
               if (!IsTemp(tmul + 1) || !IsTemp(tmul + 3) || !is_static_cb0(tmul + 5, rr1)) continue;
               const uint32_t tm = (tmul[1] >> 4) & 0xFu;
               if (!Is3Mask(tm)) continue;
               if (code[j + 1].opcode != op_mad || code[j + 1].length != 9) continue;
               const uint32_t* tmad = tokens + code[j + 1].start;
               if (!IsTemp(tmad + 1) || tmad[2] != tmul[2] || ((tmad[1] >> 4) & 0xFu) != tm) continue;
               if (!is_input_op(tmad + 3) || tmad[4] != tlt[6] || !IsTemp(tmad + 5) || tmad[6] != tmul[2] || !IsTemp(tmad + 7)) continue;
               for (size_t k = j + 2; k <= j + 3 && k < code.size(); k++)
               {
                  if (code[k].opcode != op_movc || code[k].length != 9) continue;
                  const uint32_t* tmc = tokens + code[k].start;
                  if (!IsTemp(tmc + 1) || !IsTemp(tmc + 3) || tmc[4] != cond_r || ((tmc[3] >> 4) & 0xFFu) != ReplicateComp(cond_c)) continue;
                  if (!IsTemp(tmc + 5) || tmc[6] != tmul[2] || !IsTemp(tmc + 7)) continue;
                  const uint32_t dm = (tmc[1] >> 4) & 0xFu;
                  if (!Is3Mask(dm)) continue;
                  rr_ge_idx = i;
                  rr_mul_idx = j;
                  rr_movc_idx = k;
                  rr_cond_reg = cond_r;
                  rr_cond_comp = cond_c;
                  rr_val_reg = tge[4];
                  rr_val_comp = (tge[3] >> 4) & 3u;
                  rr_mask_reg = mask_r;
                  rr_mask_comp = mask_c;
                  rr_vin_reg = tlt[6];
                  rr_vin_comp = (tlt[5] >> 4) & 3u;
                  rr_tint_reg = tmul[2];
                  rr_tint_mask = tm;
                  rr_base_reg = tmad[8];
                  rr_base_swiz = (tmad[7] >> 4) & 0xFFu;
                  rr_base_log_swiz = ExtractLogicalSwizzle(rr_base_swiz, tm);
                  rr_dst_reg = tmc[2];
                  rr_dst_mask = dm;
                  rr_movc_t_swiz = (tmc[5] >> 4) & 0xFFu;
                  rr_false_reg = tmc[8];
                  rr_false_swiz = (tmc[7] >> 4) & 0xFFu;
                  found_tail = true;
                  break;
               }
               if (found_tail) break;
            }
            if (found_tail) break;
         }
      }

      if (alr_idx == SIZE_MAX && rr_ge_idx == SIZE_MAX) return {};

      std::vector<Edit> edits;
      if (cb_slot != UINT32_MAX && cb_dcl_idx != SIZE_MAX)
      {
         const uint32_t cur_cb_elems = tokens[code[cb_dcl_idx].start + 3];
         if (cur_cb_elems < enable_elem + 1u)
            edits.push_back({ code[cb_dcl_idx].start + 3, 1, { enable_elem + 1u } });
      }
      uint32_t rS = 0;
      const uint32_t need_temps = (rr_ge_idx != SIZE_MAX) ? 3u : 2u;
      if (!AddTemps(tokens, code, edits, need_temps, rS)) return {};
      const uint32_t rT = rS + 1u, rW = rS + 2u;

      if (alr_idx != SIZE_MAX)
      {
         Tokens alr_tame;
         Add(alr_tame, op_mul, { Write(temp, rS, mask_xyz), Read(temp, alr_rim_reg, alr_rim_swiz), Buffer(0u, uint32_t(alr_reg + 3), xyzx) });
         if (cb_slot != UINT32_MAX)
            Add(alr_tame, op_mov, { Write(temp, rT, mask_xyz), Read(temp, rS, xyzx) });
         EmitSoftDeOilRim(alr_tame, rS, rT, 0.06f, 6.5f, 2.2f, 0.50f);
         if (cb_slot != UINT32_MAX)
         {
            Add(alr_tame, op_add, { Write(temp, rS, mask_xyz), Read(temp, rS, xyzx), ReadNegate(temp, rT, xyzx) });
            Add(alr_tame, op_mad, { Write(temp, rS, mask_xyz), Read(temp, rS, xyzx), Buffer(cb_slot, enable_elem, ReplicateComp(enable_comp)), Read(temp, rT, xyzx) });
         }
         Add(alr_tame, op_mov, { Write(temp, alr_tmp_reg, alr_tmp_mask), Read(temp, rS, PackSwizzle(alr_tmp_mask)) });
         edits.push_back({ code[alr_idx].start, code[alr_idx].length, std::move(alr_tame) });

         Tokens alr_add;
         Add(alr_add, op_add | alr_sat_bit, { Write(temp, alr_out_reg, alr_out_mask), Read(temp, rS, PackSwizzle(alr_out_mask)), Read(temp, alr_base_reg, alr_base_swiz) });
         edits.push_back({ code[alr_idx + 2].start, code[alr_idx + 2].length, std::move(alr_add) });
      }

      if (rr_ge_idx != SIZE_MAX)
      {
         // Before ge: compute smooth weight rW.w = saturate((rVal - (th - 0.04)) * 5.0)
         Tokens pre_ge;
         Add(pre_ge, op_add, { Write(temp, rW, mask_w), ReadOne(temp, rr_val_reg, rr_val_comp), BufferOneNegate(0u, uint32_t(ramp_rim_thres_reg), uint32_t(ramp_rim_thres_comp)) });
         Add(pre_ge, op_mad | saturate_bit, { Write(temp, rW, mask_w), ReadOne(temp, rW, 3), Number(5.f), Number(0.20f) });
         edits.push_back({ code[rr_ge_idx].start, 0, std::move(pre_ge) });

         // After and (rr_ge_idx + 2): gate smooth weight by vIn > 0 (rr_mask), and lerp with hard vanilla rCond if cb-gated
         Tokens post_and;
         Add(post_and, op_movc, { Write(temp, rW, mask_w), ReadOne(temp, rr_mask_reg, rr_mask_comp), ReadOne(temp, rW, 3), Number(0.f) });
         if (cb_slot != UINT32_MAX)
         {
            Add(post_and, op_movc, { Write(temp, rW, mask_x), ReadOne(temp, rr_cond_reg, rr_cond_comp), Number(1.f), Number(0.f) });
            Add(post_and, op_add, { Write(temp, rW, mask_w), ReadOne(temp, rW, 3), ReadOneNegate(temp, rW, 0) });
            Add(post_and, op_mad, { Write(temp, rW, mask_w), ReadOne(temp, rW, 3), BufferOne(cb_slot, enable_elem, enable_comp), ReadOne(temp, rW, 0) });
         }
         edits.push_back({ code[rr_ge_idx + 2].start + code[rr_ge_idx + 2].length, 0, std::move(post_and) });

         // Replace rr_mul_idx + 1 (mad rTint, vIn, rTint, rBase): tame vIn * rTint (soft knee + dark-albedo guard + de-oil desat) then add rBase
         Tokens rr_tame;
         Add(rr_tame, op_mul, { Write(temp, rS, mask_xyz), Read(input, rr_vin_reg, ReplicateComp(rr_vin_comp)), Read(temp, rr_tint_reg, UnpackSwizzle(rr_tint_mask)) });
         if (cb_slot != UINT32_MAX)
            Add(rr_tame, op_mov, { Write(temp, rT, mask_xyz), Read(temp, rS, xyzx) });
         // Gently damp forced Y=0.5 rim on very dark albedos so dark navy skirts don't turn neon (lerp(0.55, 1.0, saturate(baseLuma * 2.5)))
         Add(rr_tame, op_dp3, { Write(temp, rS, mask_w), Read(temp, rr_base_reg, rr_base_log_swiz), Vec4(0.299f, 0.587f, 0.114f, 0.f) });
         Add(rr_tame, op_mul | saturate_bit, { Write(temp, rS, mask_w), ReadOne(temp, rS, 3), Number(2.5f) });
         Add(rr_tame, op_mad, { Write(temp, rS, mask_w), ReadOne(temp, rS, 3), Number(0.45f), Number(0.55f) });
         Add(rr_tame, op_mul, { Write(temp, rS, mask_xyz), Read(temp, rS, xyzx), Read(temp, rS, wwww) });
         EmitSoftDeOilRim(rr_tame, rS, rT, 0.06f, 6.5f, 2.4f, 0.52f);
         if (cb_slot != UINT32_MAX)
         {
            Add(rr_tame, op_add, { Write(temp, rS, mask_xyz), Read(temp, rS, xyzx), ReadNegate(temp, rT, xyzx) });
            Add(rr_tame, op_mad, { Write(temp, rS, mask_xyz), Read(temp, rS, xyzx), Buffer(cb_slot, enable_elem, ReplicateComp(enable_comp)), Read(temp, rT, xyzx) });
         }
         Add(rr_tame, op_add, { Write(temp, rr_tint_reg, rr_tint_mask), Read(temp, rS, PackSwizzle(rr_tint_mask)), Read(temp, rr_base_reg, rr_base_swiz) });
         edits.push_back({ code[rr_mul_idx + 1].start, code[rr_mul_idx + 1].length, std::move(rr_tame) });

         // Replace rr_movc_idx (movc rDst, rCond, rTint, rFalse) with smooth lerp(rFalse, rTint, rW.w)
         Tokens rr_blend;
         const uint32_t log_t = ExtractLogicalSwizzle(rr_movc_t_swiz, rr_dst_mask);
         const uint32_t log_f = ExtractLogicalSwizzle(rr_false_swiz, rr_dst_mask);
         Add(rr_blend, op_add, { Write(temp, rS, mask_xyz), Read(temp, rr_tint_reg, log_t), ReadNegate(temp, rr_false_reg, log_f) });
         Add(rr_blend, op_mad, { Write(temp, rr_dst_reg, rr_dst_mask), Read(temp, rW, wwww), Read(temp, rS, PackSwizzle(rr_dst_mask)), Read(temp, rr_false_reg, rr_false_swiz) });
         edits.push_back({ code[rr_movc_idx].start, code[rr_movc_idx].length, std::move(rr_blend) });
      }

      std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.start < b.start; });
      return Apply(tokens, count, edits);
   }

   // Soft-compresses extreme cRimTbl[idx].x backlit rim spikes (> 0.35) in deferred character lighting (0x6BBA544A cloth, 0x7F0FD154 skin)
   // and all 24 forward hair shaders, leaving subtle backlit rim (<= 0.35) 100% untouched.
   inline Tokens TameBacklitRim(const uint32_t* tokens, size_t count, int crim_reg, uint32_t cb_slot = UINT32_MAX, uint32_t enable_elem = 20u, uint32_t enable_comp = 3u)
   {
      if (crim_reg < 0) return {};
      std::vector<Instruction> code;
      if (!Parse(tokens, count, code)) return {};

      size_t cb_dcl_idx = SIZE_MAX;
      if (cb_slot != UINT32_MAX)
      {
         for (size_t i = 0; i < code.size(); i++)
         {
            const uint32_t* t = tokens + code[i].start;
            if (code[i].opcode == op_dcl_constant_buffer && code[i].length == 4 && t[2] == cb_slot)
            {
               cb_dcl_idx = i;
               break;
            }
         }
         if (cb_dcl_idx == SIZE_MAX) return {};
      }

      // Match: mul rDst.<c>, rPow.<pc>, cb0[rIdx.<ic> + crim_reg].x (exact 10-token indexed cb0 read)
      size_t mul_idx = SIZE_MAX;
      uint32_t dst_reg = 0, dst_mask = 0, dst_comp = 0;
      for (size_t i = 0; i < code.size(); i++)
      {
         if (code[i].opcode != op_mul || code[i].length != 10) continue;
         const uint32_t* t = tokens + code[i].start;
         if (!IsTemp(t + 1) || !IsTemp(t + 3)) continue;
         if (t[5] != 0x0620800Au || t[6] != 0u || t[7] != uint32_t(crim_reg)) continue;
         const uint32_t dm = (t[1] >> 4) & 0xFu;
         if (!Is1Mask(dm)) continue;
         mul_idx = i;
         dst_reg = t[2];
         dst_mask = dm;
         dst_comp = MaskToComp(dm);
         break;
      }
      if (mul_idx == SIZE_MAX) return {};

      std::vector<Edit> edits;
      if (cb_slot != UINT32_MAX && cb_dcl_idx != SIZE_MAX)
      {
         const uint32_t cur_cb_elems = tokens[code[cb_dcl_idx].start + 3];
         if (cur_cb_elems < enable_elem + 1u)
            edits.push_back({ code[cb_dcl_idx].start + 3, 1, { enable_elem + 1u } });
      }
      uint32_t rS = 0;
      if (!AddTemp(tokens, code, edits, rS)) return {};

      Tokens tame;
      // over = max(rDst - 0.18, 0); tamed = min(rDst, 0.18) + over / (1 + over * 3.5)
      Add(tame, op_add, { Write(temp, rS, mask_x), ReadOne(temp, dst_reg, dst_comp), Number(-0.18f) });
      Add(tame, op_max, { Write(temp, rS, mask_x), ReadOne(temp, rS, 0), Number(0.f) });
      Add(tame, op_mad, { Write(temp, rS, mask_y), ReadOne(temp, rS, 0), Number(3.5f), Number(1.f) });
      Add(tame, op_div, { Write(temp, rS, mask_x), ReadOne(temp, rS, 0), ReadOne(temp, rS, 1) });
      Add(tame, op_min, { Write(temp, rS, mask_y), ReadOne(temp, dst_reg, dst_comp), Number(0.18f) });
      Add(tame, op_add, { Write(temp, rS, mask_x), ReadOne(temp, rS, 0), ReadOne(temp, rS, 1) });
      if (cb_slot != UINT32_MAX)
      {
         Add(tame, op_add, { Write(temp, rS, mask_x), ReadOne(temp, rS, 0), ReadOneNegate(temp, dst_reg, dst_comp) });
         Add(tame, op_mad, { Write(temp, dst_reg, dst_mask), ReadOne(temp, rS, 0), BufferOne(cb_slot, enable_elem, enable_comp), ReadOne(temp, dst_reg, dst_comp) });
      }
      else
      {
         Add(tame, op_mov, { Write(temp, dst_reg, dst_mask), ReadOne(temp, rS, 0) });
      }
      edits.push_back({ code[mul_idx].start + code[mul_idx].length, 0, std::move(tame) });
      std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.start < b.start; });
      return Apply(tokens, count, edits);
   }

   // Refines hair specular (all 24 "pbs-*hh2*_cll" shaders) to integrate into RTGI & balanced character rim lighting
   // without altering Blue Reflection's iconic Kajiya-Kay hair sheen:
   //  1. Attenuates ambient cubemap specular (sAmbSpc0) on the camera-facing hair body/bulk/core (0.40x) while smoothly
   //     restoring it to 1.0x along the grazing rim (smoothstep(0.30, 0.82, 1 - NdotV)).
   //  2. Applies a hue-preserving C1 soft-knee roll-off to combined specular + ambient rim (knee 0.38, rate 1.6 -> ~1.0 ceiling)
   //     so low and medium specular remain 100% identical while extreme specular/rim peaks become milder.
   // When cb_slot != UINT32_MAX, blends via cb[cb_slot][enable_elem][enable_comp] (0 = bit-exact vanilla, 1 = active).
   inline Tokens RefineHairSpecular(const uint32_t* tokens, size_t count, int vamb_param_reg, int vamb_spc_wgt_reg, int vamb_spc_scl_reg, uint32_t cb_slot = UINT32_MAX, uint32_t enable_elem = 20u, uint32_t enable_comp = 3u, float core_amb_scale = 0.40f, float spec_knee = 0.38f, float spec_rate = 1.60f)
   {
      if (vamb_param_reg < 0 || vamb_spc_wgt_reg < 0 || vamb_spc_scl_reg < 0) return {};
      std::vector<Instruction> code;
      if (!Parse(tokens, count, code) || code.size() < 20) return {};

      size_t cb_dcl_idx = SIZE_MAX;
      if (cb_slot != UINT32_MAX)
      {
         for (size_t i = 0; i < code.size(); i++)
         {
            const uint32_t* t = tokens + code[i].start;
            if (code[i].opcode == op_dcl_constant_buffer && code[i].length == 4 && t[2] == cb_slot)
            {
               cb_dcl_idx = i;
               break;
            }
         }
         if (cb_dcl_idx == SIZE_MAX) return {};
      }

      auto is_cb0_swiz = [](const uint32_t* op, uint32_t reg, uint32_t swiz) {
         return op[0] == (0x00208006u | (swiz << 4)) && op[1] == 0u && op[2] == reg;
      };

      size_t cube_idx = SIZE_MAX;
      uint32_t spec_reg = 0, fres_reg = 0, fres_comp = 0;
      for (size_t i = 8; i + 10 < code.size(); i++)
      {
         if (code[i].opcode != op_sample_l) continue;
         if (code[i + 1].opcode != op_mul || code[i + 1].length != 8) continue;
         if (code[i + 2].opcode != op_mul || code[i + 2].length != 8) continue;
         if (code[i + 3].opcode != op_mul || code[i + 3].length != 8) continue;
         const uint32_t* tm1 = tokens + code[i + 1].start;
         const uint32_t* tm2 = tokens + code[i + 2].start;
         const uint32_t* tm3 = tokens + code[i + 3].start;
         if (!IsWrite(tm1 + 1, temp, mask_xyz) || !IsTemp(tm1 + 3) || tm1[4] != tm1[2] || !is_cb0_swiz(tm1 + 5, uint32_t(vamb_spc_wgt_reg), xxxx)) continue;
         const uint32_t rSpec = tm1[2];
         if (!IsWrite(tm2 + 1, temp, mask_xyz) || tm2[2] != rSpec || !IsTemp(tm2 + 3) || tm2[4] != rSpec || !is_cb0_swiz(tm2 + 5, uint32_t(vamb_param_reg), yyyy)) continue;
         if (!IsWrite(tm3 + 1, temp, mask_xyz) || tm3[2] != rSpec || !IsTemp(tm3 + 3) || tm3[4] != rSpec || !is_cb0_swiz(tm3 + 5, uint32_t(vamb_spc_scl_reg), xyzx)) continue;

         // Verify Fresnel (1 - NdotV)^5 chain at [i - 8 .. i - 6] and recover (fres_reg, fres_comp) = (1 - NdotV)
         if (code[i - 8].opcode != op_mul || code[i - 8].length != 7 || code[i - 6].opcode != op_mul || code[i - 6].length != 7) continue;
         const uint32_t* tf1 = tokens + code[i - 8].start;
         const uint32_t* tf3 = tokens + code[i - 6].start;
         if (!IsTemp(tf1 + 1) || !IsTemp(tf1 + 3) || !IsTemp(tf1 + 5)) continue;
         const uint32_t fm = (tf1[1] >> 4) & 0xFu;
         if (!Is1Mask(fm) || tf1[3] != tf1[5] || tf1[4] != tf1[6]) continue;
         const uint32_t ftmp_r = tf1[2], ftmp_c = MaskToComp(fm);
         const uint32_t fr_r = tf1[4], fr_c = (tf1[3] >> 4) & 3u;
         if (!IsTemp(tf3 + 1) || tf3[2] != ftmp_r || ((tf3[1] >> 4) & 0xFu) != fm) continue;
         if (!IsTemp(tf3 + 3) || tf3[4] != ftmp_r || ((tf3[3] >> 4) & 3u) != ftmp_c) continue;
         if (!IsTemp(tf3 + 5) || tf3[6] != fr_r || ((tf3[5] >> 4) & 3u) != fr_c) continue;

         // Verify ambSpec combine [i + 8], totalSpec combine [i + 9], and final diffuse+spec combine [i + 10]
         if (code[i + 8].opcode != op_mad || code[i + 8].length != 9) continue;
         if (code[i + 9].opcode != op_mad || code[i + 9].length != 9) continue;
         if (code[i + 10].opcode != op_mad || code[i + 10].length != 9) continue;
         const uint32_t* ta8 = tokens + code[i + 8].start;
         const uint32_t* ta9 = tokens + code[i + 9].start;
         const uint32_t* ta10 = tokens + code[i + 10].start;
         if (!IsWrite(ta8 + 1, temp, mask_xyz) || ta8[2] != rSpec) continue;
         if (!IsWrite(ta9 + 1, temp, mask_xyz) || ta9[2] != rSpec || !IsTemp(ta9 + 3) || ta9[4] != rSpec) continue;
         if (!IsWrite(ta10 + 1, temp, mask_xyz) || !IsTemp(ta10 + 7) || ta10[8] != rSpec) continue;

         cube_idx = i;
         spec_reg = rSpec;
         fres_reg = fr_r;
         fres_comp = fr_c;
         break;
      }
      if (cube_idx == SIZE_MAX) return {};

      std::vector<Edit> edits;
      if (cb_slot != UINT32_MAX && cb_dcl_idx != SIZE_MAX)
      {
         const uint32_t cur_cb_elems = tokens[code[cb_dcl_idx].start + 3];
         if (cur_cb_elems < enable_elem + 1u)
            edits.push_back({ code[cb_dcl_idx].start + 3, 1, { enable_elem + 1u } });
      }
      uint32_t rS = 0;
      if (!AddTemp(tokens, code, edits, rS)) return {};

      // 1. After code[cube_idx + 8] (on ambSpec_pre, before occSpec * ambSpec + directSpec):
      //    rimMask = smoothstep(0.30, 0.82, 1 - NdotV)
      //    ambMul  = lerp(1.0, lerp(core_amb_scale, 1.0, rimMask), enable)
      constexpr float rim_lo = 0.30f, rim_hi = 0.82f;
      constexpr float rim_inv_span = 1.f / (rim_hi - rim_lo);
      constexpr float rim_bias = -rim_lo * rim_inv_span;
      Tokens amb_edit;
      Add(amb_edit, op_mad | saturate_bit, { Write(temp, rS, mask_x), ReadOne(temp, fres_reg, fres_comp), Number(rim_inv_span), Number(rim_bias) });
      Add(amb_edit, op_mad, { Write(temp, rS, mask_y), ReadOne(temp, rS, 0), Number(-2.f), Number(3.f) });
      Add(amb_edit, op_mul, { Write(temp, rS, mask_x), ReadOne(temp, rS, 0), ReadOne(temp, rS, 0) });
      Add(amb_edit, op_mul, { Write(temp, rS, mask_x), ReadOne(temp, rS, 0), ReadOne(temp, rS, 1) });
      Add(amb_edit, op_mad, { Write(temp, rS, mask_x), ReadOne(temp, rS, 0), Number(1.f - core_amb_scale), Number(core_amb_scale - 1.f) });
      if (cb_slot != UINT32_MAX)
         Add(amb_edit, op_mad, { Write(temp, rS, mask_x), ReadOne(temp, rS, 0), BufferOne(cb_slot, enable_elem, enable_comp), Number(1.f) });
      else
         Add(amb_edit, op_add, { Write(temp, rS, mask_x), ReadOne(temp, rS, 0), Number(1.f) });
      Add(amb_edit, op_mul, { Write(temp, spec_reg, mask_xyz), Read(temp, spec_reg, xyzx), Read(temp, rS, xxxx) });
      edits.push_back({ code[cube_idx + 8].start + code[cube_idx + 8].length, 0, std::move(amb_edit) });

      // 2. After code[cube_idx + 9] (on totalSpec = ambSpec + directSpec, before adding to diffuse * albedo):
      //    Hue-preserving C1 soft-knee compression: exact 1.0 for peak <= spec_knee, smooth mild shoulder above.
      Tokens spec_edit;
      Add(spec_edit, op_max, { Write(temp, rS, mask_x), ReadOne(temp, spec_reg, 0), ReadOne(temp, spec_reg, 1) });
      Add(spec_edit, op_max, { Write(temp, rS, mask_x), ReadOne(temp, rS, 0), ReadOne(temp, spec_reg, 2) });
      Add(spec_edit, op_add, { Write(temp, rS, mask_y), ReadOne(temp, rS, 0), Number(-spec_knee) });
      Add(spec_edit, op_max, { Write(temp, rS, mask_y), ReadOne(temp, rS, 1), Number(0.f) });
      Add(spec_edit, op_mad, { Write(temp, rS, mask_z), ReadOne(temp, rS, 1), Number(spec_rate), Number(1.f) });
      Add(spec_edit, op_div, { Write(temp, rS, mask_z), ReadOne(temp, rS, 1), ReadOne(temp, rS, 2) });
      Add(spec_edit, op_add, { Write(temp, rS, mask_z), ReadOne(temp, rS, 2), Number(spec_knee) });
      Add(spec_edit, op_add, { Write(temp, rS, mask_w), ReadOne(temp, rS, 1), Number(spec_knee) });
      Add(spec_edit, op_div, { Write(temp, rS, mask_x), ReadOne(temp, rS, 2), ReadOne(temp, rS, 3) });
      if (cb_slot != UINT32_MAX)
      {
         Add(spec_edit, op_add, { Write(temp, rS, mask_x), ReadOne(temp, rS, 0), Number(-1.f) });
         Add(spec_edit, op_mad, { Write(temp, rS, mask_x), ReadOne(temp, rS, 0), BufferOne(cb_slot, enable_elem, enable_comp), Number(1.f) });
      }
      Add(spec_edit, op_mul, { Write(temp, spec_reg, mask_xyz), Read(temp, spec_reg, xyzx), Read(temp, rS, xxxx) });
      edits.push_back({ code[cube_idx + 9].start + code[cube_idx + 9].length, 0, std::move(spec_edit) });

      std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.start < b.start; });
      return Apply(tokens, count, edits);
   }

   // Lightweight zero-dependency DXBC RDEF chunk reader (avoids importing d3dcompiler_47.dll for D3DReflect)
   struct RdefInfo
   {
      int vsmof_reg = -1, scsmd_reg = -1, scsm2d_reg = -1;
      int vamb_param_reg = -1, vamb_spc_wgt_reg = -1, vamb_spc_scl_reg = -1, ramp_index_reg = -1, rm_index_reg = -1;
      int veye_reg = -1, atcolor_reg = -1, amb_lit_reg = -1;
      int alr_reg = -1, ramp_rim_reg = -1, ramp_rim_thres_reg = -1, ramp_rim_thres_comp = -1, crim_reg = -1;
      int amb_dif_slot = -1;
      bool has_hair_highlight = false;
      int shadow_slots[4] = { -1, -1, -1, -1 };
   };

   inline bool ParseRdef(const std::byte* container, size_t size, RdefInfo& info)
   {
      info = {};
      if (!container || size < 32) return false;
      auto read = [&](size_t offset) -> uint32_t
      {
         uint32_t v = 0;
         if (offset + 4 <= size) std::memcpy(&v, container + offset, 4);
         return v;
      };
      auto eq_name = [&](size_t offset, const char* target) -> bool
      {
         const size_t len = std::strlen(target);
         if (offset + len >= size) return false;
         return std::memcmp(container + offset, target, len) == 0 && container[offset + len] == std::byte{};
      };
      const uint32_t chunks = read(28);
      for (uint32_t i = 0; i < chunks && i < 32; i++)
      {
         const size_t chunk = read(32 + i * 4);
         if (chunk + 8 > size || read(chunk) != 0x46454452u) continue; // "RDEF"
         const size_t body = chunk + 8;
         const uint32_t cb_count = read(body);
         const uint32_t cb_off = read(body + 4);
         const uint32_t rb_count = read(body + 8);
         const uint32_t rb_off = read(body + 12);
         const uint32_t major = (read(body + 16) >> 8) & 0xFFu;
         const size_t var_stride = major >= 5u ? 40u : 24u;

         if (cb_count > 0)
         {
            const size_t cb = body + cb_off;
            const uint32_t vars = read(cb + 4);
            const uint32_t var_off = read(cb + 8);
            for (uint32_t j = 0; j < vars && j < 512; j++)
            {
               const size_t v = body + var_off + size_t(j) * var_stride;
               if (v + 16 > size) break;
               const size_t name_off = body + read(v);
               const uint32_t start = read(v + 4);
               const uint32_t bytes = read(v + 8);
               const int reg = int(start / 16u);
               const int comp = int((start & 15u) / 4u);
               // Scalar / sub-vector fields may sit at any 4-byte lane inside a cb0 float4
               if (eq_name(name_off, "rampIndex")) { info.ramp_index_reg = reg; continue; }
               if (eq_name(name_off, "rmIndex")) { info.rm_index_reg = reg; continue; }
               if (eq_name(name_off, "rampRimThres")) { info.ramp_rim_thres_reg = reg; info.ramp_rim_thres_comp = comp; continue; }
               if ((start & 15u) != 0) continue;
               if (eq_name(name_off, "vAmbParam")) info.vamb_param_reg = reg;
               else if (eq_name(name_off, "vAmbSpcWgt")) info.vamb_spc_wgt_reg = reg;
               else if (eq_name(name_off, "vAmbSpcScl")) info.vamb_spc_scl_reg = reg;
               else if (eq_name(name_off, "vEye")) info.veye_reg = reg;
               else if (eq_name(name_off, "atColor")) info.atcolor_reg = reg;
               else if (eq_name(name_off, "ambLit")) info.amb_lit_reg = reg;
               else if (bytes >= 64u && eq_name(name_off, "vSMOf")) info.vsmof_reg = reg;
               else if (bytes >= 64u && eq_name(name_off, "scSMD")) info.scsmd_reg = reg;
               else if (bytes >= 64u && eq_name(name_off, "scSM2D")) info.scsm2d_reg = reg;
               else if (bytes >= 64u && eq_name(name_off, "alrPrms")) info.alr_reg = reg;
               else if (bytes >= 32u && eq_name(name_off, "rampRimPackedParams")) info.ramp_rim_reg = reg;
               else if (bytes >= 256u && eq_name(name_off, "cRimTbl")) info.crim_reg = reg;
            }
         }
         static constexpr const char* s_names[4] = { "sShadow", "sShadow2", "sShadow3", "sShadow4" };
         for (uint32_t k = 0; k < rb_count && k < 256; k++)
         {
            const size_t r = body + rb_off + size_t(k) * 32u;
            if (r + 32 > size) break;
            const uint32_t type = read(r + 4);
            const uint32_t dim = read(r + 12);
            if (type != 2u) continue; // D3D_SIT_TEXTURE
            const size_t name_off = body + read(r);
            const int slot = int(read(r + 20));
            if (dim == 9u && eq_name(name_off, "sAmbDif")) { info.amb_dif_slot = slot; continue; } // D3D_SRV_DIMENSION_TEXTURECUBE
            if (dim != 4u) continue; // D3D_SRV_DIMENSION_TEXTURE2D
            if (eq_name(name_off, "sHairHighlight")) info.has_hair_highlight = true;
            for (int m = 0; m < 4; m++)
               if (eq_name(name_off, s_names[m])) info.shadow_slots[m] = slot;
         }
         return true;
      }
      return false;
   }
}
