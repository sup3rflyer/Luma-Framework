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

   enum Opcode : uint32_t { op_add = 0, op_and = 1, op_discard = 13, op_div = 14, op_dp2 = 15, op_dp3 = 16, op_dp4 = 17, op_frc = 26, op_ftou = 28, op_if = 31, op_ine = 39, op_ld = 45, op_lt = 49, op_mad = 50, op_min = 51, op_max = 52, op_custom_data = 53, op_mov = 54, op_movc = 55, op_mul = 56, op_sample = 69, op_sqrt = 75, op_dcl_constant_buffer = 89, op_dcl_input = 95, op_dcl_input_ps = 98, op_dcl_input_ps_siv = 100, op_dcl_output = 101, op_dcl_temps = 104, op_rcp = 129 };
   enum Type : uint32_t { temp = 0, input = 1, output = 2 };
   constexpr uint32_t mask_x = 1, mask_y = 2, mask_z = 4, mask_w = 8, mask_xy = 3, mask_yz = 6, mask_xyz = 7, mask_yzw = 14, mask_xyzw = 15;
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

   // One more temporary register. Returns its index
   inline bool AddTemp(const uint32_t* tokens, const std::vector<Instruction>& code, std::vector<Edit>& edits, uint32_t& index)
   {
      for (const Instruction& i : code)
      {
         if (i.opcode != op_dcl_temps) continue;
         index = tokens[i.start + 1];
         edits.push_back({ i.start + 1, 1, { index + 1 } });
         return true;
      }
      return false;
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

   // Hair (all shaders with "sHairHighlight"):
   // 1. Fixes Gust's missing shader-parameter authoring bug on Yuzu's symmetrical ear-tuft submesh (Sub[24], sp=8 in both school and reflector models):
   //    every authored hair material in the game sets vHDifCtl.x >= 0.35 (sum >= 0.65), whereas sp=8 omits all hair params leaving vHDifCtl == (0,0,0,0).
   //    When vHDifCtl == (0,0,0,0), skips the broken Kajiya-Kay specular branch (regardless of KTGL's runtime default for v2ndRefColor) and scales
   //    pre-fog diffuse radiance by 0.72 to match neighboring sp[5]/sp[6] hair's vHDifCtl diffuse darkening seamlessly on both sides of Yuzu's face.
   // 2. Keeps a soft highlight roll-off ("knee" -> "top") on the final hair radiance before fog for any remaining extreme glints.
   inline Tokens HairLimit(const uint32_t* tokens, size_t count, float knee, float top, int bspec_reg = -1, int vhdif_reg = -1, int v2nd_reg = -1)
   {
      (void)v2nd_reg;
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
      // Operating directly on pre-fog rC.xyz before code[last - 5] avoids leaking +0.28*vFog onto Yuzu's Sub[24] ear-tuft
      // and keeps the highlight knee/top invariant to atmospheric Mie scattering.
      if (code[last - 5].opcode != op_add || code[last - 5].length != 8 || !IsWrite(sub + 1, temp, mask_xyz) || sub[2] != c || !IsTemp(sub + 3) || sub[4] != c) return {};
      if (!IsTemp(fog + 5) || fog[6] != c) return {};

      std::vector<Edit> edits;
      bool has_yuzu_guard = false;
      uint32_t guard_temp = 0;
      // Optional Yuzu sp=8 missing-parameter guard on "if_nz cb0[bspec_reg].x"
      if (bspec_reg >= 0 && vhdif_reg >= 0)
      {
         size_t if_idx = 0;
         for (size_t i = 0; i < code.size(); i++)
         {
            const uint32_t* t = tokens + code[i].start;
            if (code[i].opcode == op_if && code[i].length == 4 && (t[0] & 0x00040000u) != 0
                && t[1] == 0x0020800Au && t[2] == 0 && t[3] == uint32_t(bspec_reg))
            {
               if_idx = i;
               break;
            }
         }
         if (if_idx > 0 && code[if_idx].start < code[last - 5].start && AddTemp(tokens, code, edits, guard_temp))
         {
            has_yuzu_guard = true;
            Tokens guard;
            Add(guard, op_dp4, { Write(temp, guard_temp, mask_x), BufferAbsolute(0, uint32_t(vhdif_reg), xyzw), Vec4(1.f, 1.f, 1.f, 1.f) });
            Add(guard, op_lt, { Write(temp, guard_temp, mask_w), ReadOne(temp, guard_temp, 0), Number(0.001f) }); // guard_temp.w = true iff broken sp=8 (vHDifCtl == 0)
            Add(guard, op_lt, { Write(temp, guard_temp, mask_x), Number(0.001f), ReadOne(temp, guard_temp, 0) }); // guard_temp.x = true iff normal hair
            Add(guard, op_ine, { Write(temp, guard_temp, mask_y), BufferOne(0, uint32_t(bspec_reg), 0), IntNumber(0) });
            Add(guard, op_and, { Write(temp, guard_temp, mask_x), ReadOne(temp, guard_temp, 0), ReadOne(temp, guard_temp, 1) });
            Add(guard, op_if | 0x00040000u, { ReadOne(temp, guard_temp, 0) });
            edits.push_back({ code[if_idx].start, code[if_idx].length, std::move(guard) });
         }
      }

      // Directly before code[last - 5]: rC.xyz holds exact pre-fog hair radiance, and rB.xyzw is dead (overwritten at code[last - 2]).
      Tokens added;
      const float range = top - knee;
      if (has_yuzu_guard)
      {
         // Match neighboring hair's vHDifCtl diffuse darkening on broken sp=8 submesh directly on pre-fog radiance
         Add(added, op_mul, { Write(temp, b, mask_xyz), Read(temp, c, xyzx), Vec4(0.72f, 0.72f, 0.72f, 0.f) });
         Add(added, op_movc, { Write(temp, c, mask_xyz), Read(temp, guard_temp, wwww), Read(temp, b, xyzx), Read(temp, c, xyzx) });
      }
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

   // Lightweight zero-dependency DXBC RDEF chunk reader (avoids importing d3dcompiler_47.dll for D3DReflect)
   struct RdefInfo
   {
      int bspec_reg = -1, vhdif_reg = -1, v2nd_reg = -1;
      int vsmof_reg = -1, scsmd_reg = -1, scsm2d_reg = -1;
      int vamb_param_reg = -1, vamb_spc_wgt_reg = -1, vamb_spc_scl_reg = -1, ramp_index_reg = -1;
      int veye_reg = -1, atcolor_reg = -1;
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
               if ((start & 15u) != 0) continue;
               const int reg = int(start / 16u);
               if (eq_name(name_off, "bSpec")) info.bspec_reg = reg;
               else if (eq_name(name_off, "vHDifCtl")) info.vhdif_reg = reg;
               else if (eq_name(name_off, "v2ndRefColor")) info.v2nd_reg = reg;
               else if (eq_name(name_off, "vAmbParam")) info.vamb_param_reg = reg;
               else if (eq_name(name_off, "vAmbSpcWgt")) info.vamb_spc_wgt_reg = reg;
               else if (eq_name(name_off, "vAmbSpcScl")) info.vamb_spc_scl_reg = reg;
               else if (eq_name(name_off, "rampIndex")) info.ramp_index_reg = reg;
               else if (eq_name(name_off, "vEye")) info.veye_reg = reg;
               else if (eq_name(name_off, "atColor")) info.atcolor_reg = reg;
               else if (bytes >= 64u && eq_name(name_off, "vSMOf")) info.vsmof_reg = reg;
               else if (bytes >= 64u && eq_name(name_off, "scSMD")) info.scsmd_reg = reg;
               else if (bytes >= 64u && eq_name(name_off, "scSM2D")) info.scsm2d_reg = reg;
            }
         }
         static constexpr const char* s_names[4] = { "sShadow", "sShadow2", "sShadow3", "sShadow4" };
         for (uint32_t k = 0; k < rb_count && k < 256; k++)
         {
            const size_t r = body + rb_off + size_t(k) * 32u;
            if (r + 32 > size) break;
            const uint32_t type = read(r + 4);
            const uint32_t dim = read(r + 12);
            if (type != 2u || dim != 4u) continue; // D3D_SIT_TEXTURE && D3D_SRV_DIMENSION_TEXTURE2D
            const size_t name_off = body + read(r);
            const int slot = int(read(r + 20));
            for (int m = 0; m < 4; m++)
               if (eq_name(name_off, s_names[m])) info.shadow_slots[m] = slot;
         }
         return true;
      }
      return false;
   }
}
