#pragma once
#include "draw_targets.h"
#include "constant_watch.h"
#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

// HDR: the finished SDR image stays exactly as it is, and the light above SDR white goes into a sidecar highlight texture next to it ("highlights", see "HDRHighlights.hlsl"), in the same gamma encoding.
//  - The final composite writes both (and acquires a sidecar slot in the 4-slot pool for its target RT).
//  - Post-composite fullscreen effects (CrossFade, Wave, Blur, Screen Shake, Color, Monotone, Hue, Fade, Sepia, capture copies) propagate the sidecar highlights through the exact same shader/geometry into the destination RT's sidecar (or additively onto the scRGB back buffer), keeping capture buffers persistent across frames.
//    That only works for shaders that are linear in the image. The others get a shader of ours on the same geometry, and shaders that we don't know leave the highlights as they are, see "Effect".
//  - Whatever the game draws over any tracked HDR image afterwards (interface, fades) covers its sidecar highlights with the background-keeping part of the blend.
//  - The copy to the screen adds SDR + sidecar highlights.
// Any frame that doesn't go through all of this (menus without a scene, the "sbg" composite) simply is SDR.
namespace HDROutput
{
   constexpr uint32_t composite_hash = 0x72486A64, copy_hash = 0xBB055A34;
   constexpr UINT core_scale = 8; // Same in the shader
   constexpr UINT core_slot = 13; // The composite uses 0 to 12
   constexpr UINT trilinear_slot = 15; // Same for its samplers
   constexpr UINT max_slots = 6;

   // Our versions of effects that aren't linear in the image, for the highlights. "h" is the highlight texture, "c0" the start of the game's own constants, "luma" the weights of the game: float3(0.29891, 0.58661, 0.11448)
   // MonotoneSrgb and MonotoneSrgbLight, full: "float4 v = h.Sample(s, uv); return float4(dot(v.rgb, luma).xxx, v.a);", ps_4_0. The game's pow(x, 2.2) keeps white as it is, but would turn a highlight of 2 into 4.6
   constexpr uint8_t monotone_code[] = {
      0x44, 0x58, 0x42, 0x43, 0x65, 0x3F, 0xF4, 0x5C, 0xD0, 0xA4, 0x51, 0x65, 0xFD, 0xCB, 0x3B, 0xE7, 0x56, 0xF4, 0x29, 0x4D, 0x01, 0x00, 0x00, 0x00,
      0x68, 0x01, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x84, 0x00, 0x00, 0x00, 0xB8, 0x00, 0x00, 0x00, 0x49, 0x53, 0x47, 0x4E,
      0x50, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x38, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0F, 0x00, 0x00, 0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x03, 0x03, 0x00, 0x00, 0x53, 0x56, 0x5F, 0x50, 0x6F, 0x73, 0x69, 0x74, 0x69, 0x6F, 0x6E, 0x00,
      0x54, 0x45, 0x58, 0x43, 0x4F, 0x4F, 0x52, 0x44, 0x00, 0xAB, 0xAB, 0xAB, 0x4F, 0x53, 0x47, 0x4E, 0x2C, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x08, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x0F, 0x00, 0x00, 0x00, 0x53, 0x56, 0x5F, 0x54, 0x61, 0x72, 0x67, 0x65, 0x74, 0x00, 0xAB, 0xAB, 0x53, 0x48, 0x44, 0x52, 0xA8, 0x00, 0x00, 0x00,
      0x40, 0x00, 0x00, 0x00, 0x2A, 0x00, 0x00, 0x00, 0x5A, 0x00, 0x00, 0x03, 0x00, 0x60, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x58, 0x18, 0x00, 0x04,
      0x00, 0x70, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x55, 0x55, 0x00, 0x00, 0x62, 0x10, 0x00, 0x03, 0x32, 0x10, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x65, 0x00, 0x00, 0x03, 0xF2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x68, 0x00, 0x00, 0x02, 0x01, 0x00, 0x00, 0x00, 0x45, 0x00, 0x00, 0x09,
      0xF2, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0x10, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0xC6, 0x79, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x60, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x0A, 0x12, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x86, 0x03, 0x10, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x02, 0x40, 0x00, 0x00, 0xBB, 0x0A, 0x99, 0x3E, 0x13, 0x2C, 0x16, 0x3F, 0x7E, 0x74, 0xEA, 0x3D, 0x00, 0x00, 0x00, 0x00,
      0x36, 0x00, 0x00, 0x05, 0xF2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x04, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3E, 0x00, 0x00, 0x01
   };
   // The same by "fWeight": "return float4(lerp(v.rgb, dot(v.rgb, luma), saturate(c0.x)), v.a);", ps_4_0
   constexpr uint8_t monotone_weighted_code[] = {
      0x44, 0x58, 0x42, 0x43, 0x66, 0xE1, 0xA0, 0xCC, 0xB1, 0x1A, 0x55, 0x03, 0x34, 0xB0, 0x5B, 0x09, 0x0A, 0x73, 0x38, 0x57, 0x01, 0x00, 0x00, 0x00,
      0xD4, 0x01, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x84, 0x00, 0x00, 0x00, 0xB8, 0x00, 0x00, 0x00, 0x49, 0x53, 0x47, 0x4E,
      0x50, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x38, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0F, 0x00, 0x00, 0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x03, 0x03, 0x00, 0x00, 0x53, 0x56, 0x5F, 0x50, 0x6F, 0x73, 0x69, 0x74, 0x69, 0x6F, 0x6E, 0x00,
      0x54, 0x45, 0x58, 0x43, 0x4F, 0x4F, 0x52, 0x44, 0x00, 0xAB, 0xAB, 0xAB, 0x4F, 0x53, 0x47, 0x4E, 0x2C, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x08, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x0F, 0x00, 0x00, 0x00, 0x53, 0x56, 0x5F, 0x54, 0x61, 0x72, 0x67, 0x65, 0x74, 0x00, 0xAB, 0xAB, 0x53, 0x48, 0x44, 0x52, 0x14, 0x01, 0x00, 0x00,
      0x40, 0x00, 0x00, 0x00, 0x45, 0x00, 0x00, 0x00, 0x59, 0x00, 0x00, 0x04, 0x46, 0x8E, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x5A, 0x00, 0x00, 0x03, 0x00, 0x60, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x58, 0x18, 0x00, 0x04, 0x00, 0x70, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x55, 0x55, 0x00, 0x00, 0x62, 0x10, 0x00, 0x03, 0x32, 0x10, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x03, 0xF2, 0x20, 0x10, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x68, 0x00, 0x00, 0x02, 0x02, 0x00, 0x00, 0x00, 0x36, 0x20, 0x00, 0x06, 0x12, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x0A, 0x80, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x45, 0x00, 0x00, 0x09, 0xF2, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x46, 0x10, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x46, 0x7E, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x60, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x10, 0x00, 0x00, 0x0A, 0x22, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0x02, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x40, 0x00, 0x00,
      0xBB, 0x0A, 0x99, 0x3E, 0x13, 0x2C, 0x16, 0x3F, 0x7E, 0x74, 0xEA, 0x3D, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0xE2, 0x00, 0x10, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x06, 0x09, 0x10, 0x80, 0x41, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x56, 0x05, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x32, 0x00, 0x00, 0x09, 0x72, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x96, 0x07, 0x10, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x46, 0x02, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x36, 0x00, 0x00, 0x05, 0x82, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x3A, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3E, 0x00, 0x00, 0x01
   };
   // Negative by "fWeight", x + w * (1 - 2 * x): "return float4(v.rgb * saturate(1.0 - 2.0 * c0.x), v.a);", ps_4_0. The part of it that depends on x. The rest is in the SDR image
   constexpr uint8_t negative_weighted_code[] = {
      0x44, 0x58, 0x42, 0x43, 0x57, 0x4F, 0x35, 0xBE, 0x88, 0x4C, 0x54, 0x6A, 0x24, 0x0F, 0x5C, 0x52, 0x71, 0x14, 0xA4, 0x03, 0x01, 0x00, 0x00, 0x00,
      0x98, 0x01, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x84, 0x00, 0x00, 0x00, 0xB8, 0x00, 0x00, 0x00, 0x49, 0x53, 0x47, 0x4E,
      0x50, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x38, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0F, 0x00, 0x00, 0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x03, 0x03, 0x00, 0x00, 0x53, 0x56, 0x5F, 0x50, 0x6F, 0x73, 0x69, 0x74, 0x69, 0x6F, 0x6E, 0x00,
      0x54, 0x45, 0x58, 0x43, 0x4F, 0x4F, 0x52, 0x44, 0x00, 0xAB, 0xAB, 0xAB, 0x4F, 0x53, 0x47, 0x4E, 0x2C, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x08, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x0F, 0x00, 0x00, 0x00, 0x53, 0x56, 0x5F, 0x54, 0x61, 0x72, 0x67, 0x65, 0x74, 0x00, 0xAB, 0xAB, 0x53, 0x48, 0x44, 0x52, 0xD8, 0x00, 0x00, 0x00,
      0x40, 0x00, 0x00, 0x00, 0x36, 0x00, 0x00, 0x00, 0x59, 0x00, 0x00, 0x04, 0x46, 0x8E, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x5A, 0x00, 0x00, 0x03, 0x00, 0x60, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x58, 0x18, 0x00, 0x04, 0x00, 0x70, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x55, 0x55, 0x00, 0x00, 0x62, 0x10, 0x00, 0x03, 0x32, 0x10, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x03, 0xF2, 0x20, 0x10, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x68, 0x00, 0x00, 0x02, 0x02, 0x00, 0x00, 0x00, 0x32, 0x20, 0x00, 0x0B, 0x12, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x0A, 0x80, 0x20, 0x80, 0x41, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40,
      0x01, 0x40, 0x00, 0x00, 0x00, 0x00, 0x80, 0x3F, 0x45, 0x00, 0x00, 0x09, 0xF2, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x46, 0x10, 0x10, 0x00,
      0x01, 0x00, 0x00, 0x00, 0x46, 0x7E, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x60, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x38, 0x00, 0x00, 0x07,
      0x72, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0x02, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x36, 0x00, 0x00, 0x05, 0x82, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3A, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3E, 0x00, 0x00, 0x01
   };
   // Any other: "return float4(h.Load(int3(pos.xy * c0.xy, 0)).rgb, 1.0);", ps_4_0. Only needs the position, which every vertex shader has. "c0" is ours here
   constexpr uint8_t keep_code[] = {
      0x44, 0x58, 0x42, 0x43, 0x14, 0x65, 0xBA, 0xE6, 0x08, 0xE7, 0xB5, 0xEC, 0x5D, 0x1B, 0xCB, 0x21, 0x43, 0x38, 0x19, 0x2D, 0x01, 0x00, 0x00, 0x00,
      0x84, 0x01, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x60, 0x00, 0x00, 0x00, 0x94, 0x00, 0x00, 0x00, 0x49, 0x53, 0x47, 0x4E,
      0x2C, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0F, 0x03, 0x00, 0x00, 0x53, 0x56, 0x5F, 0x50, 0x6F, 0x73, 0x69, 0x74, 0x69, 0x6F, 0x6E, 0x00,
      0x4F, 0x53, 0x47, 0x4E, 0x2C, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0F, 0x00, 0x00, 0x00, 0x53, 0x56, 0x5F, 0x54, 0x61, 0x72, 0x67, 0x65,
      0x74, 0x00, 0xAB, 0xAB, 0x53, 0x48, 0x44, 0x52, 0xE8, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x3A, 0x00, 0x00, 0x00, 0x59, 0x00, 0x00, 0x04,
      0x46, 0x8E, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x58, 0x18, 0x00, 0x04, 0x00, 0x70, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x55, 0x55, 0x00, 0x00, 0x64, 0x20, 0x00, 0x04, 0x32, 0x10, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x03,
      0xF2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x68, 0x00, 0x00, 0x02, 0x01, 0x00, 0x00, 0x00, 0x38, 0x00, 0x00, 0x08, 0x32, 0x00, 0x10, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x46, 0x10, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0x80, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x1B, 0x00, 0x00, 0x05, 0x32, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x36, 0x00, 0x00, 0x08,
      0xC2, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x2D, 0x00, 0x00, 0x07, 0xF2, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0x0E, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x46, 0x7E, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x36, 0x00, 0x00, 0x05, 0x72, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0x02, 0x10, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x36, 0x00, 0x00, 0x05, 0x82, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x40, 0x00, 0x00, 0x00, 0x00, 0x80, 0x3F,
      0x3E, 0x00, 0x00, 0x01
   };

   inline bool enabled = false;
   inline std::atomic<uint32_t> composites = 0, covers = 0, copies = 0, propagations = 0;
   inline std::atomic<uint64_t> record_frame_counter = 0;

   using Emission::Texture;

   struct DeviceState;

   struct DeviceRegistry
   {
      std::mutex mutex;
      std::unordered_map<ID3D11Device*, DeviceState*> by_device;
   };

   // Heap-allocated so CRT atexit never races with DeviceState destruction
   inline DeviceRegistry& GetRegistry()
   {
      static DeviceRegistry* reg = new DeviceRegistry();
      return *reg;
   }

   // Belongs to the device, see "GameDeviceData".
   struct DeviceState
   {
      struct CoverState
      {
         com_ptr<ID3D11BlendState> original; // Keeps the key's address from being reused
         com_ptr<ID3D11BlendState> ours;     // Null if the highlights don't change
      };
      struct Slot
      {
         com_ptr<ID3D11Resource> owner; // The game RT this sidecar belongs to (null = free)
         Texture texture;
         uint64_t last_used = 0;
         uint64_t last_frame = 0;
         bool persistent = false; // Captured buffers kept across frames for CrossFade / Wave transitions
         bool alpha_dirty = true; // True until alpha channel has been cleared to 1.0
      };
      Slot slots[max_slots];
      Texture core[2], black_dummy;
      Emission::DeviceState emission;
      com_ptr<ID3D11BlendState> add_rgb, add_src_alpha_rgb, add_inv_src_alpha_rgb, add_factor_rgb, write_factor_rgb, max_rgb, composite_blend;
      com_ptr<ID3D11PixelShader> monotone, monotone_weighted, negative_weighted, keep;
      com_ptr<ID3D11Buffer> keep_constants;
      std::unordered_set<uint32_t> unknown_shaders; // Only so that each one is in the log once
      std::map<ID3D11BlendState*, CoverState> cover_states; // By the game's blend state
      std::map<ID3D11DepthStencilState*, std::pair<com_ptr<ID3D11DepthStencilState>, com_ptr<ID3D11DepthStencilState>>> depth_states; // The game's, then the same without writing
      uint64_t generation = 0;
      uint64_t frame_index = 0;
      uint64_t core_last_frame = 0;
      ID3D11Device* registered_device = nullptr;
      std::atomic<DWORD> record_thread = 0;

      ~DeviceState()
      {
         if (registered_device)
         {
            auto& reg = GetRegistry();
            const std::lock_guard lock(reg.mutex);
            if (auto it = reg.by_device.find(registered_device); it != reg.by_device.end() && it->second == this)
               reg.by_device.erase(it);
         }
      }
   };

   inline void RegisterDeviceState(ID3D11Device* device, DeviceState& state)
   {
      if (!device || state.registered_device == device) return;
      auto& reg = GetRegistry();
      const std::lock_guard lock(reg.mutex);
      if (state.registered_device)
      {
         if (auto it = reg.by_device.find(state.registered_device); it != reg.by_device.end() && it->second == &state)
            reg.by_device.erase(it);
      }
      state.registered_device = device;
      reg.by_device[device] = &state;
   }

   inline DeviceState* FindDeviceState(ID3D11Device* device)
   {
      if (!device) return nullptr;
      auto& reg = GetRegistry();
      const std::lock_guard lock(reg.mutex);
      const auto it = reg.by_device.find(device);
      return it != reg.by_device.end() ? it->second : nullptr;
   }

   inline bool HasAny(const DeviceState& state)
   {
      for (const auto& s : state.slots)
         if (s.owner) return true;
      return false;
   }

   inline DeviceState::Slot* FindSlot(DeviceState& state, const ID3D11Resource* owner)
   {
      if (!owner) return nullptr;
      for (auto& s : state.slots)
         if (s.owner.get() == owner) return &s;
      return nullptr;
   }

   inline DeviceState::Slot* AcquireSlot(ID3D11Device* device, DeviceState& state, ID3D11Resource* owner, UINT width, UINT height, bool persistent, const ID3D11Resource* avoid_a = nullptr, const ID3D11Resource* avoid_b = nullptr)
   {
      if (!owner || width == 0 || height == 0) return nullptr;
      state.record_thread.store(GetCurrentThreadId(), std::memory_order_release);
      RegisterDeviceState(device, state);
      if (auto* existing = FindSlot(state, owner))
      {
         const bool same_tex = existing->texture.srv && existing->texture.width == width && existing->texture.height == height;
         if (!existing->texture.Resize(device, width, height)) return nullptr;
         if (!same_tex) existing->alpha_dirty = true;
         existing->last_used = ++state.generation;
         existing->last_frame = state.frame_index;
         existing->persistent = persistent;
         return existing;
      }
      DeviceState::Slot* chosen = nullptr;
      for (auto& s : state.slots)
      {
         if (!s.owner) { chosen = &s; break; }
      }
      if (!chosen)
      {
         // Evict oldest slot that isn't currently being read as source (prefer evicting non-persistent before persistent)
         for (int pass = 0; pass < 2 && !chosen; pass++)
         {
            for (auto& s : state.slots)
            {
               if (s.owner.get() == avoid_a || s.owner.get() == avoid_b) continue;
               if (pass == 0 && s.persistent) continue;
               if (!chosen || s.last_used < chosen->last_used) chosen = &s;
            }
         }
      }
      if (!chosen) return nullptr;
      const bool same_tex = chosen->texture.srv && chosen->texture.width == width && chosen->texture.height == height;
      if (!chosen->texture.Resize(device, width, height)) return nullptr;
      if (!same_tex) chosen->alpha_dirty = true;
      chosen->owner = owner;
      chosen->last_used = ++state.generation;
      chosen->last_frame = state.frame_index;
      chosen->persistent = persistent;
      return chosen;
   }

   inline bool EnsureHelpers(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state)
   {
      if (!state.black_dummy.srv)
      {
         if (!state.black_dummy.Resize(device, 1, 1)) return false;
         constexpr FLOAT black_opaque[4] = { 0.f, 0.f, 0.f, 1.f };
         context->ClearRenderTargetView(state.black_dummy.rtv.get(), black_opaque);
      }
      auto create_rgb_blend = [&](com_ptr<ID3D11BlendState>& dst, D3D11_BLEND src_b, D3D11_BLEND dst_b, D3D11_BLEND_OP op = D3D11_BLEND_OP_ADD) -> bool
      {
         if (dst) return true;
         CD3D11_BLEND_DESC blend{ CD3D11_DEFAULT() };
         blend.RenderTarget[0] = { TRUE, src_b, dst_b, op, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE };
         return SUCCEEDED(device->CreateBlendState(&blend, &dst));
      };
      if (!create_rgb_blend(state.add_rgb, D3D11_BLEND_ONE, D3D11_BLEND_ONE)
          || !create_rgb_blend(state.add_src_alpha_rgb, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_ONE)
          || !create_rgb_blend(state.add_inv_src_alpha_rgb, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_ONE)
          || !create_rgb_blend(state.add_factor_rgb, D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_ONE)
          || !create_rgb_blend(state.write_factor_rgb, D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_ZERO)
          || !create_rgb_blend(state.max_rgb, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MAX))
         return false;
      const auto create_shader = [&](com_ptr<ID3D11PixelShader>& dst, const auto& code) { return dst || SUCCEEDED(device->CreatePixelShader(code, sizeof(code), nullptr, &dst)); };
      if (!create_shader(state.monotone, monotone_code) || !create_shader(state.monotone_weighted, monotone_weighted_code) || !create_shader(state.negative_weighted, negative_weighted_code) || !create_shader(state.keep, keep_code))
         return false;
      if (!state.keep_constants)
      {
         const CD3D11_BUFFER_DESC desc(16, D3D11_BIND_CONSTANT_BUFFER);
         if (FAILED(device->CreateBuffer(&desc, nullptr, &state.keep_constants))) return false;
      }
      if (!state.composite_blend)
      {
         CD3D11_BLEND_DESC blend{ CD3D11_DEFAULT() };
         blend.IndependentBlendEnable = TRUE;
         // Keep RT0 alpha = 1.0 (like vanilla R11G11B10_FLOAT) AND sidecar RT1 alpha = 1.0 so downstream copies
         // and external RGBA/HDR capture tools (Afterburner/RTSS/OBS) never see DoF CoC alpha == 0.0 as black!
         blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
         blend.RenderTarget[1].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
         if (FAILED(device->CreateBlendState(&blend, &state.composite_blend))) return false;
      }
      return true;
   }

   // Copies source's HDR sidecar (if present) to dest's sidecar slot; if source has no sidecar, frees dest's slot.
   inline bool CopySidecar(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Resource* source, ID3D11Resource* dest, bool keep_alive = false)
   {
      if (!device || !context || !source || !dest || source == dest) return false;
      DeviceState* const state = FindDeviceState(device);
      if (!state || !HasAny(*state)) return false;
      if (state->record_thread.load(std::memory_order_acquire) != GetCurrentThreadId()) return false;
      auto* const src_slot = FindSlot(*state, source);
      if (!src_slot || !src_slot->texture.texture)
      {
         if (auto* const dst_slot = FindSlot(*state, dest)) dst_slot->owner = nullptr;
         return false;
      }
      const UINT w = src_slot->texture.width;
      const UINT h = src_slot->texture.height;
      com_ptr<ID3D11Texture2D> dst_tex;
      D3D11_TEXTURE2D_DESC dst_desc = {};
      if (w == 0 || h == 0 || FAILED(dest->QueryInterface(&dst_tex))) return false;
      dst_tex->GetDesc(&dst_desc);
      if (dst_desc.SampleDesc.Count != 1 || dst_desc.Width != w || dst_desc.Height != h)
      {
         if (auto* const dst_slot = FindSlot(*state, dest)) dst_slot->owner = nullptr;
         return false;
      }
      auto* const dst_slot = AcquireSlot(device, *state, dest, w, h, keep_alive, source);
      if (!dst_slot || !dst_slot->texture.texture) return false;
      context->CopyResource(dst_slot->texture.texture.get(), src_slot->texture.texture.get());
      dst_slot->alpha_dirty = src_slot->alpha_dirty;
      if (keep_alive) dst_slot->persistent = true;
      return true;
   }

   // Refreshes last_frame on a persistent sidecar so long-lived menus never expire it
   inline void TouchSidecar(ID3D11Device* device, ID3D11Resource* owner)
   {
      if (!device || !owner) return;
      DeviceState* const state = FindDeviceState(device);
      if (!state || state->record_thread.load(std::memory_order_acquire) != GetCurrentThreadId()) return;
      if (auto* const slot = FindSlot(*state, owner))
      {
         slot->last_frame = state->frame_index;
         slot->last_used = ++state->generation;
      }
   }

   // Frees any sidecar slot owned by the given resource (e.g. before releasing a cached texture)
   inline void ReleaseSidecar(ID3D11Device* device, ID3D11Resource* owner)
   {
      if (!device || !owner) return;
      DeviceState* const state = FindDeviceState(device);
      if (!state) return;
      if (auto* const slot = FindSlot(*state, owner))
      {
         slot->owner = nullptr;
         slot->texture = {};
         slot->alpha_dirty = true;
      }
   }

   inline void OnClearRenderTargetView(ID3D11Device* device, ID3D11DeviceContext*, ID3D11Resource* resource)
   {
      DeviceState* const state = FindDeviceState(device);
      if (!state || !HasAny(*state)) return;
      if (state->record_thread.load(std::memory_order_acquire) != GetCurrentThreadId()) return;
      if (auto* const slot = FindSlot(*state, resource)) slot->owner = nullptr;
   }

   inline void OnCopyResource(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& device_data, ID3D11Resource* source, ID3D11Resource* dest)
   {
      DeviceState* const state = FindDeviceState(device);
      if (!state || !HasAny(*state)) return;
      if (state->record_thread.load(std::memory_order_acquire) != GetCurrentThreadId()) return;
      {
         const std::shared_lock lock(device_data.mutex);
         if (device_data.back_buffers.contains(reinterpret_cast<uintptr_t>(dest))) return;
      }
      CopySidecar(device, context, source, dest, true);
   }

   // Ensures a sidecar exists for VideoHDR (clearing it to black only if the target wasn't already HDR)
   inline ID3D11RenderTargetView* AcquireVideoSidecar(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state, ID3D11Resource* target, UINT width, UINT height)
   {
      const bool already = FindSlot(state, target) != nullptr;
      auto* slot = AcquireSlot(device, state, target, width, height, false);
      if (!slot) return nullptr;
      if (!already)
      {
         constexpr FLOAT black_opaque[4] = { 0.f, 0.f, 0.f, 1.f };
         context->ClearRenderTargetView(slot->texture.rtv.get(), black_opaque);
         slot->alpha_dirty = false;
      }
      return slot->texture.rtv.get();
   }

   inline bool IsLinear1(uint32_t hash)
   {
      switch (hash)
      {
      case copy_hash:    // 0xBB055A34 PostEffectSimHDR copy / screen shake
      case 0x5D15CFEEu:  // BLUE_REFLECTION ps#2 (2D copy / capture)
      case 0xF169ED6Cu:  // BLUE_REFLECTION ps#3 (2D / battle transition)
      case 0x987DC89Cu:  // BLUE_REFLECTION ps#4 (2D copy / capture)
      case 0x9C6A6911u:  // BLUE_REFLECTION ps#5 (2D / battle transition)
      case 0xC08AEF45u:  // BLUE_REFLECTION ps#6 (2D copy / capture)
      case 0x639234B9u:  // ipu ps#1 (2D copy / capture)
      case 0xA679E920u:  // vertexcolormodtex, vertexcolormodtexhdroff (textured quads and triangles)
      case 0xECB3BF43u:  // vertexcolormodtex2d
      case 0xA254AC39u:  // vertexcolormodtexhdroff2d
      case 0xC470F509u:  // layout ps#33 (texture * color)
      case 0xEF34DEF9u:  // layout ps#35 (texture * color)
      case 0xE2A52FDEu:  // layout ps#34 (the same between two colors, the first is black for images)
      case 0xD701336Bu:  // PostEffectBlur (radial zoom blur)
      case 0x46E7631Au:  // PostEffectBlurOld
      case 0x5F60B7C7u:  // PostEffectWaveOutside (outer ripple)
      case 0xA7838016u:  // PostEffectColor (tint / dim)
      case 0x60CE6F46u:  // ipushading (7x7 Gaussian menu bg blur)
      case 0xBFA9A843u:  // PostEffectMonotone (full)
      case 0x794A5AD0u:  // PostEffectMonotone (weighted)
         return true;
      default: return false;
      }
   }

   inline bool IsLinear2(uint32_t hash)
   {
      return hash == 0xC0F1085Bu /* PostEffectCrossFade */ || hash == 0xBF0D8DF0u /* PostEffectWave */;
   }

   inline bool IsPassthrough1(uint32_t hash)
   {
      switch (hash)
      {
      case 0x20A31303u: // PostEffectFade (additive color offset)
      case 0x1C92202Bu: // PostEffectSepia
      case 0x1C2438E9u: // PostEffectSepia weighted
      case 0x893C5548u: // PostEffectSepiaOld
      case 0xE04C71AEu: // PostEffectTexFilter (overlay texture)
      case 0x857D9C94u: // PostEffectHue (nonlinear HSV rotation)
      case 0x87D8D283u: // Standalone FXAA
      case 0x7894FC68u: // Standalone Gamma
      case 0xFE8EB355u: // PostEffectVitaHDR (gamma)
         return true;
      default: return false;
      }
   }

   // What the highlights need from a draw that reads the image
   enum class Effect
   {
      Linear,           // The game's own shader, with the highlights in place of the image
      LinearTwo,        // The same with two images
      Glow,             // The same, with black in place of the blur: that is made from the SDR image, and the SDR draw adds it already
      Passthrough,      // Unchanged (or faded), for the shape of post effects
      Monotone, MonotoneWeighted, NegativeWeighted, // A shader of ours
      Drop,             // Nothing is left of them, or the result isn't an image
      NoTexture,        // Doesn't read the image at all, whatever is bound there is left over from an earlier draw. Goes to "Cover"
      Unknown           // Unchanged, where the draw is
   };

   inline Effect Classify(uint32_t hash)
   {
      switch (hash)
      {
      case 0x92F1307Cu: // BLUE_REFLECTION ps#1 (vertex color only)
      case 0xA9C27F9Au: // vertexcoloronly2d
      case 0x9458C19Au: // layout ps#32 (vertex color only)
         return Effect::NoTexture;
      case 0x36852C37u: // PostEffectGlow and GlowLight: bright parts, that are blurred next
      case 0x0FBE551Cu: // PostEffectNegative (1 - x: the brightest is black)
         return Effect::Drop;
      case 0x391D0F58u: // PostEffectGlow (2 * image + blur)
      case 0x4BFA6437u: // PostEffectGlowLight (image * rate + blur * rate)
         return Effect::Glow;
      case 0x4B9A6A31u: // PostEffectMonotoneSRGBToLinear
      case 0xF69A131Au: // PostEffectMonotoneSRGBToLinearLight, battle: waiting for a turn
         return Effect::Monotone;
      case 0x55C547FAu: // PostEffectMonotoneSRGBToLinear weighted
      case 0x8D81F3FFu: // PostEffectMonotoneSRGBToLinearLight weighted
         return Effect::MonotoneWeighted;
      case 0x194DCDA6u: // PostEffectNegative weighted
         return Effect::NegativeWeighted;
      }
      return IsLinear1(hash) ? Effect::Linear : IsLinear2(hash) ? Effect::LinearTwo : IsPassthrough1(hash) ? Effect::Passthrough : Effect::Unknown;
   }

   inline bool IsActive()
   {
      if (!enabled || cb_luma_global_settings.DisplayMode != DisplayModeType::HDR) return false;
      return cb_luma_global_settings.GameSettings.HDRHighlights > 0.f
         || std::fabs(cb_luma_global_settings.ScenePaperWhite - cb_luma_global_settings.UIPaperWhite) > 0.5f;
   }

   // Light sources glow
   inline bool HasGlow()
   {
      return IsActive() && cb_luma_global_settings.GameSettings.HDRHighlights > 0.f && cb_luma_global_settings.GameSettings.HDREffects > 0.f;
   }

   inline void RegisterShaders()
   {
      Emission::RegisterShaders();
      constexpr auto type = reshade::api::pipeline_subobject_type::pixel_shader;
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Effects Core Reduce"), ShaderDefinition{ "Luma_BR_EffectsCore", type, nullptr, "reduce_ps" });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Effects Core Blur X"), ShaderDefinition{ "Luma_BR_EffectsCore", type, nullptr, "blur_x_ps" });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Effects Core Blur Y"), ShaderDefinition{ "Luma_BR_EffectsCore", type, nullptr, "blur_y_ps" });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR HDR Copy"), ShaderDefinition{ "Luma_BR_HDRCopy", type });
      OpaqueAlpha::on_clear_rtv = &OnClearRenderTargetView;
      OpaqueAlpha::on_copy_resource = &OnCopyResource;
   }

   inline com_ptr<ID3D11Resource> GetTarget(ID3D11DeviceContext* context, com_ptr<ID3D11RenderTargetView>& rtv, com_ptr<ID3D11DepthStencilView>& dsv)
   {
      com_ptr<ID3D11RenderTargetView> rtvs[2];
      context->OMGetRenderTargets(2, &rtvs[0], &dsv);
      com_ptr<ID3D11Resource> resource;
      if (!rtvs[0] || rtvs[1]) return resource;
      rtv = rtvs[0];
      rtv->GetResource(&resource);
      return resource;
   }

   // Only looks at the first target. The engine sets "IndependentBlendEnable" on its states, so that flag says nothing by itself
   inline bool IsBlending(ID3D11DeviceContext* context)
   {
      com_ptr<ID3D11BlendState> blend;
      context->OMGetBlendState(&blend, nullptr, nullptr);
      if (!blend) return false;
      D3D11_BLEND_DESC desc;
      blend->GetDesc(&desc);
      return desc.RenderTarget[0].BlendEnable || desc.RenderTarget[0].RenderTargetWriteMask != D3D11_COLOR_WRITE_ENABLE_ALL;
   }

   // The final composite, with our version of its shader bound. Draws in place of the game
   inline bool DrawComposite(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& device_data, DeviceState& state, bool is_custom_pass, std::function<void()>* original_draw)
   {
      // If DrawComposite falls back to SDR for any reason, free the bound RT0's sidecar slot so stale highlights never persist
      struct FallbackSlotGuard
      {
         ID3D11DeviceContext* context;
         DeviceState& state;
         com_ptr<ID3D11Resource> known_resource;
         bool succeeded = false;
         ~FallbackSlotGuard()
         {
            if (succeeded || !HasAny(state)) return;
            com_ptr<ID3D11Resource> res = known_resource;
            if (!res && context)
            {
               com_ptr<ID3D11RenderTargetView> bound_rtv;
               com_ptr<ID3D11DepthStencilView> bound_dsv;
               res = GetTarget(context, bound_rtv, bound_dsv);
            }
            if (auto* const existing = FindSlot(state, res.get())) existing->owner = nullptr;
         }
      } slot_guard{ context, state };

      if (!original_draw || !is_custom_pass || !IsActive()) return false;
      com_ptr<ID3D11RenderTargetView> rtv;
      com_ptr<ID3D11DepthStencilView> dsv;
      const com_ptr<ID3D11Resource> resource = GetTarget(context, rtv, dsv);
      slot_guard.known_resource = resource;
      com_ptr<ID3D11Texture2D> texture;
      if (!resource || IsBlending(context) || FAILED(resource->QueryInterface(&texture))) return false;
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      if (desc.SampleDesc.Count != 1 || (desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT && desc.Format != DXGI_FORMAT_R16G16B16A16_TYPELESS)) return false; // Not upgraded
      ID3D11ShaderResourceView* emission = nullptr;
      const UINT core_width = (desc.Width + core_scale - 1) / core_scale, core_height = (desc.Height + core_scale - 1) / core_scale;
      auto* const slot = AcquireSlot(device, state, resource.get(), desc.Width, desc.Height, false);
      if (!slot || !EnsureHelpers(device, context, state) || !state.core[0].Resize(device, core_width, core_height) || !state.core[1].Resize(device, core_width, core_height)) return false;
      state.core_last_frame = state.frame_index;

      const com_ptr<ID3D11VertexShader> vs = FindVertexShader(device_data, CompileTimeStringHash("Copy VS"));
      const com_ptr<ID3D11PixelShader> reduce = FindPixelShader(device_data, CompileTimeStringHash("BR Effects Core Reduce"));
      const com_ptr<ID3D11PixelShader> blur_x = FindPixelShader(device_data, CompileTimeStringHash("BR Effects Core Blur X"));
      const com_ptr<ID3D11PixelShader> blur_y = FindPixelShader(device_data, CompileTimeStringHash("BR Effects Core Blur Y"));
      const com_ptr<ID3D11PixelShader> copy = FindPixelShader(device_data, CompileTimeStringHash("BR HDR Copy"));
      if (!vs || !reduce || !blur_x || !blur_y || !copy) return false; // Still compiling

      {
         DrawStateStack<DrawStateStackType::FullGraphics> draw_state;
         draw_state.Cache(context, device_data.uav_max_count);
         com_ptr<ID3D11ShaderResourceView> scene;
         context->PSGetShaderResources(0, 1, &scene);
         const auto pass = [&](ID3D11PixelShader* ps, ID3D11ShaderResourceView* source, const Texture& target, const char* name)
         {
            context->OMSetRenderTargets(0, nullptr, nullptr); // The source was the previous target
            DrawCustomPixelShader(context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), device_data.sampler_state_linear.get(), vs.get(), ps, source, target.rtv.get(), target.width, target.height, true, name);
         };
         pass(reduce.get(), scene.get(), state.core[0], "BR Effects Core Reduce");
         pass(blur_x.get(), state.core[0].srv.get(), state.core[1], "BR Effects Core Blur X");
         pass(blur_y.get(), state.core[1].srv.get(), state.core[0], "BR Effects Core Blur Y");
         draw_state.Restore(context); // For the textures of the composite
         emission = Emission::Resolve(device, context, device_data, state.emission, vs.get(), desc.Width, desc.Height);
         draw_state.Restore(context);
      }

      com_ptr<ID3D11ShaderResourceView> previous, previous_emission;
      com_ptr<ID3D11SamplerState> previous_sampler;
      context->PSGetSamplers(trilinear_slot, 1, &previous_sampler);
      ID3D11SamplerState* sampler = device_data.sampler_state_linear.get();
      context->PSSetSamplers(trilinear_slot, 1, &sampler);
      context->PSGetShaderResources(core_slot, 1, &previous);
      context->PSGetShaderResources(Emission::composite_slot, 1, &previous_emission);
      context->PSSetShaderResources(Emission::composite_slot, 1, &emission); // Also if it is null, the game leaves its own textures bound
      if (slot->alpha_dirty)
      {
         constexpr FLOAT black_opaque[4] = { 0.f, 0.f, 0.f, 1.f };
         context->ClearRenderTargetView(slot->texture.rtv.get(), black_opaque);
         slot->alpha_dirty = false;
      }
      ID3D11RenderTargetView* const targets[2] = { rtv.get(), slot->texture.rtv.get() };
      context->OMSetRenderTargets(2, targets, dsv.get());
      ID3D11ShaderResourceView* core = state.core[0].srv.get();
      context->PSSetShaderResources(core_slot, 1, &core);
      // The game's state can have other settings for the second target, such as no writing at all; preserve sidecar alpha = 1.0
      com_ptr<ID3D11BlendState> blend;
      FLOAT factor[4];
      UINT sample_mask;
      context->OMGetBlendState(&blend, factor, &sample_mask);
      context->OMSetBlendState(state.composite_blend.get(), nullptr, sample_mask);
      (*original_draw)();
      context->OMSetBlendState(blend.get(), factor, sample_mask);
      core = previous.get();
      context->PSSetShaderResources(core_slot, 1, &core);
      sampler = previous_sampler.get();
      context->PSSetSamplers(trilinear_slot, 1, &sampler);
      emission = previous_emission.get();
      context->PSSetShaderResources(Emission::composite_slot, 1, &emission);
      context->OMSetRenderTargets(1, targets, dsv.get());
      slot_guard.succeeded = true;
      composites++;
      return true;
   }

   inline DeviceState::Slot* GetTrackedTarget(ID3D11DeviceContext* context, DeviceState& state, DrawTargets* cached = nullptr)
   {
      if (!HasAny(state)) return nullptr;
      if (cached)
      {
         cached->Load(context);
         return cached->IsSingleTarget() ? FindSlot(state, cached->resources[0].get()) : nullptr;
      }
      com_ptr<ID3D11RenderTargetView> rtv;
      com_ptr<ID3D11DepthStencilView> dsv;
      const com_ptr<ID3D11Resource> res = GetTarget(context, rtv, dsv);
      return FindSlot(state, res.get());
   }

   inline bool IsImage(ID3D11DeviceContext* context, DeviceState& state, DrawTargets* cached = nullptr)
   {
      return GetTrackedTarget(context, state, cached) != nullptr;
   }

   // Blending for the highlights: what a draw leaves of the background, without what it adds
   inline ID3D11BlendState* GetCoverState(ID3D11Device* device, DeviceState& state, ID3D11BlendState* original)
   {
      const auto [entry, added] = state.cover_states.try_emplace(original);
      if (added)
      {
         entry->second.original = original;
         D3D11_BLEND_DESC desc = CD3D11_BLEND_DESC(CD3D11_DEFAULT());
         if (original) original->GetDesc(&desc);
         auto& target = desc.RenderTarget[0];
         if (!target.BlendEnable) target.DestBlend = D3D11_BLEND_ZERO, target.SrcBlend = D3D11_BLEND_ONE;
         const bool multiplies = target.BlendEnable && target.SrcBlend == D3D11_BLEND_DEST_COLOR;
         const bool min_max = target.BlendEnable && (target.BlendOp == D3D11_BLEND_OP_MIN || target.BlendOp == D3D11_BLEND_OP_MAX);
         target.BlendEnable = TRUE;
         target.SrcBlend = multiplies ? D3D11_BLEND_DEST_COLOR : D3D11_BLEND_ZERO;
         target.BlendOp = D3D11_BLEND_OP_ADD;
         target.SrcBlendAlpha = D3D11_BLEND_ZERO;
         target.DestBlendAlpha = D3D11_BLEND_ONE;
         target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
         target.RenderTargetWriteMask &= ~D3D11_COLOR_WRITE_ENABLE_ALPHA;
         const bool unchanged = min_max || target.RenderTargetWriteMask == 0 || (target.DestBlend == D3D11_BLEND_ONE && !multiplies);
         if (!unchanged) device->CreateBlendState(&desc, &entry->second.ours);
      }
      return entry->second.ours.get();
   }

   inline ID3D11DepthStencilState* GetReadOnlyDepth(ID3D11Device* device, DeviceState& state, ID3D11DepthStencilState* depth)
   {
      const auto [read_only, added] = state.depth_states.try_emplace(depth);
      if (added)
      {
         D3D11_DEPTH_STENCIL_DESC desc = CD3D11_DEPTH_STENCIL_DESC(CD3D11_DEFAULT());
         if (depth) depth->GetDesc(&desc);
         desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
         desc.StencilWriteMask = 0;
         read_only->second.first = depth;
         device->CreateDepthStencilState(&desc, &read_only->second.second);
      }
      return read_only->second.second.get();
   }

   // Right before a draw on a tracked HDR image, so that its depth test has the same result. "limited" is the game's shader with the output range of the original target, if there is one
   inline void Cover(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state, DeviceState::Slot* slot, ID3D11PixelShader* limited, std::function<void()>* original_draw)
   {
      if (!slot || !slot->texture.rtv) return;
      com_ptr<ID3D11BlendState> blend;
      FLOAT factor[4];
      UINT sample_mask;
      context->OMGetBlendState(&blend, factor, &sample_mask);
      ID3D11BlendState* const cover = GetCoverState(device, state, blend.get());
      if (!cover) return;
      com_ptr<ID3D11RenderTargetView> rtv;
      com_ptr<ID3D11DepthStencilView> dsv;
      GetTarget(context, rtv, dsv);
      com_ptr<ID3D11DepthStencilState> depth;
      UINT stencil_ref;
      context->OMGetDepthStencilState(&depth, &stencil_ref);
      ID3D11DepthStencilState* const ro_depth = GetReadOnlyDepth(device, state, depth.get());
      com_ptr<ID3D11PixelShader> shader;
      context->PSGetShader(&shader, nullptr, nullptr);

      ID3D11RenderTargetView* target = slot->texture.rtv.get();
      context->OMSetRenderTargets(1, &target, dsv.get());
      context->OMSetDepthStencilState(ro_depth, stencil_ref);
      context->OMSetBlendState(cover, factor, sample_mask);
      if (limited) context->PSSetShader(limited, nullptr, 0);
      (*original_draw)();
      if (limited) context->PSSetShader(shader.get(), nullptr, 0);
      context->OMSetBlendState(blend.get(), factor, sample_mask);
      context->OMSetDepthStencilState(depth.get(), stencil_ref);
      target = rtv.get();
      context->OMSetRenderTargets(1, &target, dsv.get());
      covers++;
   }

   // Propagates HDR highlights across post-composite fullscreen effects (CrossFade, Wave, Blur, Screen Shake, Color, Monotone, Hue, Fade, Sepia, capture copies), see "Effect" for how
   // into either an offscreen destination sidecar or directly onto the scRGB back buffer (additive RGB after SDR draw).
   // Returns true if this function executed the draw (caller should return Replaced).
   inline bool PropagateFullscreen(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& device_data, DeviceState& state, uint32_t shader_hash, std::function<void()>* sdr_draw, std::function<void()>* raw_draw, DrawTargets* cached = nullptr)
   {
      if (!sdr_draw || !raw_draw || !HasAny(state) || shader_hash == composite_hash) return false;
      const Effect effect = Classify(shader_hash);
      if (effect == Effect::NoTexture) return false;
      if (effect == Effect::Drop)
      {
         // Doesn't take a slot from the images. If the target had one it is free again, as nothing of it is left
         if (auto* const replaced = GetTrackedTarget(context, state, cached); replaced && !IsBlending(context)) replaced->owner = nullptr;
         return false;
      }
      const bool linear2 = effect == Effect::LinearTwo;
      const bool passthrough1 = effect == Effect::Passthrough;
      const UINT srv_count = linear2 || effect == Effect::Glow ? 2u : 1u;

      com_ptr<ID3D11ShaderResourceView> srvs[2];
      context->PSGetShaderResources(0, srv_count, &srvs[0]);
      com_ptr<ID3D11Resource> res0, res1;
      if (srvs[0]) srvs[0]->GetResource(&res0);
      if (linear2 && srvs[1]) srvs[1]->GetResource(&res1);
      auto* const s0 = FindSlot(state, res0.get());
      auto* const s1 = linear2 ? FindSlot(state, res1.get()) : nullptr;
      if (!s0 && !s1) return false;

      DrawTargets local;
      DrawTargets& targets = cached ? *cached : local;
      targets.Load(context);
      if (!targets.IsSingleTarget() || !targets.resources[0]) return false;
      if (targets.resources[0].get() == res0.get() || (res1 && targets.resources[0].get() == res1.get())) return false;

      bool is_back_buffer = false;
      {
         const std::shared_lock lock(device_data.mutex);
         is_back_buffer = device_data.back_buffers.contains(reinterpret_cast<uintptr_t>(targets.resources[0].get()));
      }
      // Let DrawCopy handle standard unblended copy_hash -> back_buffer in a single optimal pass
      if (is_back_buffer && shader_hash == copy_hash && !IsBlending(context)) return false;

      com_ptr<ID3D11Texture2D> dst_tex;
      if (FAILED(targets.resources[0]->QueryInterface(&dst_tex))) return false;
      D3D11_TEXTURE2D_DESC dst_desc = {};
      dst_tex->GetDesc(&dst_desc);
      if (dst_desc.SampleDesc.Count != 1 || dst_desc.Width < 320 || dst_desc.Height < 180) return false;
      if (!EnsureHelpers(device, context, state)) return false;

      if (effect == Effect::Unknown && state.unknown_shaders.size() < 64 && state.unknown_shaders.insert(shader_hash).second)
      {
         char message[160];
         snprintf(message, sizeof(message), "Blue Reflection HDR: unknown pixel shader 0x%08X reads the finished image, its highlights are passed on unchanged", shader_hash);
         reshade::log::message(reshade::log::level::warning, message);
      }

      // For PostEffectFade (0x20A31303): read cb0 fade offset c = lerp(Start, End, Rate).rgb * a; attenuate highlights for both fade-to-black (c < 0) and fade-to-white (c > 0)
      bool fade_attenuates = false;
      bool fade_is_opaque = false;
      FLOAT fade_factor[4] = { 1.f, 1.f, 1.f, 1.f };
      if (shader_hash == 0x20A31303u)
      {
         com_ptr<ID3D11Buffer> ps_cb0;
         context->PSGetConstantBuffers(0, 1, &ps_cb0);
         float cb[9] = {}; // f4StartColor (0..3), f4EndColor (4..7), fColorRate (8)
         if (ps_cb0 && ConstantWatch::Get(ps_cb0.get(), sizeof(cb), cb))
         {
            float f[4];
            for (int i = 0; i < 4; i++) f[i] = cb[i] + cb[8] * (cb[4 + i] - cb[i]);
            const float c0 = f[0] * f[3], c1 = f[1] * f[3], c2 = f[2] * f[3];
            if (std::fabs(c0) > 1e-4f || std::fabs(c1) > 1e-4f || std::fabs(c2) > 1e-4f)
            {
               fade_attenuates = true;
               fade_factor[0] = std::clamp(1.f - std::fabs(c0), 0.f, 1.f);
               fade_factor[1] = std::clamp(1.f - std::fabs(c1), 0.f, 1.f);
               fade_factor[2] = std::clamp(1.f - std::fabs(c2), 0.f, 1.f);
               fade_is_opaque = (fade_factor[0] <= 1e-4f && fade_factor[1] <= 1e-4f && fade_factor[2] <= 1e-4f);
            }
         }
      }

      // Save source pointers before AcquireSlot (which will avoid evicting res0/res1)
      ID3D11ShaderResourceView* const h0 = s0 ? s0->texture.srv.get() : state.black_dummy.srv.get();
      ID3D11ShaderResourceView* const h1 = s1 ? s1->texture.srv.get() : state.black_dummy.srv.get();

      // The game's draw once more, from the highlights of its image. To the target and blending that are set
      const auto draw_highlights = [&]
      {
         ID3D11PixelShader* ours = nullptr;
         if (effect == Effect::Monotone) ours = state.monotone.get();
         else if (effect == Effect::MonotoneWeighted) ours = state.monotone_weighted.get();
         else if (effect == Effect::NegativeWeighted) ours = state.negative_weighted.get();
         else if (effect == Effect::Unknown) ours = state.keep.get();
         com_ptr<ID3D11PixelShader> original;
         com_ptr<ID3D11Buffer> constants;
         if (ours)
         {
            context->PSGetShader(&original, nullptr, nullptr);
            context->PSSetShader(ours, nullptr, 0);
         }
         if (effect == Effect::Unknown)
         {
            const FLOAT scale[4] = { FLOAT(s0->texture.width) / FLOAT(dst_desc.Width), FLOAT(s0->texture.height) / FLOAT(dst_desc.Height) };
            context->UpdateSubresource(state.keep_constants.get(), 0, nullptr, scale, 0, 0);
            context->PSGetConstantBuffers(0, 1, &constants);
            ID3D11Buffer* const buffer = state.keep_constants.get();
            context->PSSetConstantBuffers(0, 1, &buffer);
         }
         ID3D11ShaderResourceView* const swapped[2] = { h0, h1 };
         context->PSSetShaderResources(0, srv_count, swapped);
         (*raw_draw)();
         ID3D11ShaderResourceView* const restore[2] = { srvs[0].get(), srvs[1].get() };
         context->PSSetShaderResources(0, srv_count, restore);
         if (effect == Effect::Unknown)
         {
            ID3D11Buffer* const buffer = constants.get();
            context->PSSetConstantBuffers(0, 1, &buffer);
         }
         if (ours) context->PSSetShader(original.get(), nullptr, 0);
      };

      if (is_back_buffer)
      {
         if (s0) { s0->last_frame = state.frame_index; s0->persistent = true; }
         if (s1) { s1->last_frame = state.frame_index; s1->persistent = true; }
         // 1) Draw SDR result into back buffer
         (*sdr_draw)();
         // 2) Add HDR highlights onto back buffer (additive RGB scaled by source blend factor when blending, read-only depth)
         com_ptr<ID3D11BlendState> blend;
         FLOAT factor[4];
         UINT sample_mask;
         context->OMGetBlendState(&blend, factor, &sample_mask);
         D3D11_BLEND_DESC bdesc = CD3D11_BLEND_DESC(CD3D11_DEFAULT());
         if (blend) blend->GetDesc(&bdesc);
         ID3D11BlendState* add_state = state.add_rgb.get();
         if (bdesc.RenderTarget[0].BlendEnable)
         {
            const D3D11_BLEND sb = bdesc.RenderTarget[0].SrcBlend;
            if (sb == D3D11_BLEND_SRC_ALPHA && state.add_src_alpha_rgb)
               add_state = state.add_src_alpha_rgb.get();
            else if (sb == D3D11_BLEND_INV_SRC_ALPHA && state.add_inv_src_alpha_rgb)
               add_state = state.add_inv_src_alpha_rgb.get();
            else if (sb == D3D11_BLEND_BLEND_FACTOR && state.add_factor_rgb)
               add_state = state.add_factor_rgb.get();
         }
         com_ptr<ID3D11DepthStencilState> depth;
         UINT stencil_ref;
         context->OMGetDepthStencilState(&depth, &stencil_ref);
         ID3D11DepthStencilState* const ro_depth = GetReadOnlyDepth(device, state, depth.get());

         context->OMSetBlendState(add_state, factor, sample_mask);
         context->OMSetDepthStencilState(ro_depth, stencil_ref);
         if (!passthrough1) draw_highlights();
         else if (s0 && !fade_is_opaque)
         {
            // Passthrough onto back buffer: use BR HDR Copy with t0=black, t1=highlights -> outputs max(highlights, 0) added to BB
            const com_ptr<ID3D11PixelShader> hdr_copy = FindPixelShader(device_data, CompileTimeStringHash("BR HDR Copy"));
            if (hdr_copy)
            {
               if (fade_attenuates && state.add_factor_rgb)
                  context->OMSetBlendState(state.add_factor_rgb.get(), fade_factor, sample_mask);
               com_ptr<ID3D11ShaderResourceView> orig_t1;
               com_ptr<ID3D11PixelShader> orig_ps;
               context->PSGetShaderResources(1, 1, &orig_t1);
               context->PSGetShader(&orig_ps, nullptr, nullptr);
               ID3D11ShaderResourceView* pair[2] = { state.black_dummy.srv.get(), h0 };
               context->PSSetShaderResources(0, 2, pair);
               context->PSSetShader(hdr_copy.get(), nullptr, 0);
               (*raw_draw)();
               context->PSSetShader(orig_ps.get(), nullptr, 0);
               ID3D11ShaderResourceView* restore[2] = { srvs[0].get(), orig_t1.get() };
               context->PSSetShaderResources(0, 2, restore);
            }
         }
         context->OMSetBlendState(blend.get(), factor, sample_mask);
         context->OMSetDepthStencilState(depth.get(), stencil_ref);
         propagations++;
         return true;
      }

      // Offscreen RT propagation: mark capture copies and transition targets persistent so CrossFade/Wave/Battle Shatter survive across frames
      const bool is_capture_copy = true;
      const bool dst_existed = FindSlot(state, targets.resources[0].get()) != nullptr;
      auto* const dst_slot = AcquireSlot(device, state, targets.resources[0].get(), dst_desc.Width, dst_desc.Height, is_capture_copy, res0.get(), res1.get());
      if (s0) { s0->last_frame = state.frame_index; s0->persistent = true; }
      if (s1) { s1->last_frame = state.frame_index; s1->persistent = true; }
      if (!dst_slot) return false;
      if (!dst_existed)
      {
         constexpr FLOAT black_opaque[4] = { 0.f, 0.f, 0.f, 1.f };
         context->ClearRenderTargetView(dst_slot->texture.rtv.get(), black_opaque);
         dst_slot->alpha_dirty = false;
      }

      if (passthrough1 && s0)
      {
         if (fade_is_opaque)
         {
            if (dst_existed)
            {
               constexpr FLOAT black_opaque[4] = { 0.f, 0.f, 0.f, 1.f };
               context->ClearRenderTargetView(dst_slot->texture.rtv.get(), black_opaque);
               dst_slot->alpha_dirty = false;
            }
         }
         else if (!fade_attenuates && dst_slot->texture.width == s0->texture.width && dst_slot->texture.height == s0->texture.height)
         {
            context->CopyResource(dst_slot->texture.texture.get(), s0->texture.texture.get());
            dst_slot->alpha_dirty = s0->alpha_dirty;
         }
         else
         {
            const com_ptr<ID3D11PixelShader> hdr_copy = FindPixelShader(device_data, CompileTimeStringHash("BR HDR Copy"));
            if (hdr_copy)
            {
               com_ptr<ID3D11ShaderResourceView> orig_t1;
               com_ptr<ID3D11PixelShader> orig_ps;
               com_ptr<ID3D11BlendState> orig_blend;
               FLOAT orig_factor[4];
               UINT orig_mask = 0xFFFFFFFFu;
               if (fade_attenuates && state.write_factor_rgb)
               {
                  context->OMGetBlendState(&orig_blend, orig_factor, &orig_mask);
                  context->OMSetBlendState(state.write_factor_rgb.get(), fade_factor, orig_mask);
               }
               context->PSGetShaderResources(1, 1, &orig_t1);
               context->PSGetShader(&orig_ps, nullptr, nullptr);
               ID3D11RenderTargetView* side_rtv = dst_slot->texture.rtv.get();
               context->OMSetRenderTargets(1, &side_rtv, nullptr);
               ID3D11ShaderResourceView* pair[2] = { state.black_dummy.srv.get(), h0 };
               context->PSSetShaderResources(0, 2, pair);
               context->PSSetShader(hdr_copy.get(), nullptr, 0);
               (*raw_draw)();
               context->PSSetShader(orig_ps.get(), nullptr, 0);
               ID3D11ShaderResourceView* restore[2] = { srvs[0].get(), orig_t1.get() };
               context->PSSetShaderResources(0, 2, restore);
               ID3D11RenderTargetView* orig_rtv = targets.rtvs[0].get();
               context->OMSetRenderTargets(1, &orig_rtv, targets.dsv.get());
               if (fade_attenuates && state.write_factor_rgb)
                  context->OMSetBlendState(orig_blend.get(), orig_factor, orig_mask);
            }
         }
      }
      else
      {
         com_ptr<ID3D11DepthStencilState> depth;
         UINT stencil_ref;
         context->OMGetDepthStencilState(&depth, &stencil_ref);
         ID3D11DepthStencilState* const ro_depth = GetReadOnlyDepth(device, state, depth.get());

         ID3D11RenderTargetView* side_rtv = dst_slot->texture.rtv.get();
         context->OMSetRenderTargets(1, &side_rtv, targets.dsv.get());
         context->OMSetDepthStencilState(ro_depth, stencil_ref);
         if (effect == Effect::Unknown && IsBlending(context))
         {
            // How much of the image stays is up to a shader that we don't know: the brighter of both highlights, which never adds light that wasn't there
            com_ptr<ID3D11BlendState> blend;
            FLOAT factor[4];
            UINT sample_mask;
            context->OMGetBlendState(&blend, factor, &sample_mask);
            context->OMSetBlendState(state.max_rgb.get(), nullptr, sample_mask);
            draw_highlights();
            context->OMSetBlendState(blend.get(), factor, sample_mask);
         }
         else draw_highlights();
         dst_slot->alpha_dirty = true;
         context->OMSetDepthStencilState(depth.get(), stencil_ref);
         ID3D11RenderTargetView* orig_rtv = targets.rtvs[0].get();
         context->OMSetRenderTargets(1, &orig_rtv, targets.dsv.get());
      }

      // Now execute the game's normal SDR draw into the actual RT
      (*sdr_draw)();
      propagations++;
      return true;
   }

   // The copy of the finished image to the screen. Draws in place of the game
   inline bool DrawCopy(ID3D11DeviceContext* context, DeviceData& device_data, DeviceState& state, std::function<void()>* original_draw)
   {
      if (!original_draw || !HasAny(state)) return false;
      com_ptr<ID3D11ShaderResourceView> srvs[2];
      context->PSGetShaderResources(0, 2, &srvs[0]);
      if (!srvs[0]) return false;
      com_ptr<ID3D11Resource> source;
      srvs[0]->GetResource(&source);
      auto* const slot = FindSlot(state, source.get());
      if (!slot || !slot->texture.srv) return false;
      com_ptr<ID3D11RenderTargetView> rtv;
      com_ptr<ID3D11DepthStencilView> dsv;
      const com_ptr<ID3D11Resource> target = GetTarget(context, rtv, dsv);
      {
         const std::shared_lock lock(device_data.mutex);
         if (!target || !device_data.back_buffers.contains(reinterpret_cast<uintptr_t>(target.get()))) return false;
      }
      if (IsBlending(context)) return false;
      const com_ptr<ID3D11PixelShader> ours = FindPixelShader(device_data, CompileTimeStringHash("BR HDR Copy"));
      com_ptr<ID3D11PixelShader> original;
      if (!ours) return false;
      context->PSGetShader(&original, nullptr, nullptr);
      ID3D11ShaderResourceView* highlights = slot->texture.srv.get();
      context->PSSetShaderResources(1, 1, &highlights);
      context->PSSetShader(ours.get(), nullptr, 0);
      (*original_draw)();
      context->PSSetShader(original.get(), nullptr, 0);
      highlights = srvs[1].get();
      context->PSSetShaderResources(1, 1, &highlights);
      copies++;
      return true;
   }

   inline void ResetFrameOnRecordThread(DeviceState& state)
   {
      Emission::OnPresent(state.emission);
      state.frame_index++;
      record_frame_counter.fetch_add(1, std::memory_order_relaxed);
      if (!IsActive())
      {
         for (auto& s : state.slots)
         {
            s.owner = nullptr;
            s.texture = {};
            s.alpha_dirty = true;
         }
         state.core[0] = {};
         state.core[1] = {};
         state.emission.surface = {};
         state.emission.fogged = {};
         state.emission.lights = {};
         return;
      }
      for (auto& s : state.slots)
      {
         if (s.owner)
         {
            // Keep normal FinalComposite slots alive 3 frames so frame-1 battle shatter transitions never lose their HDR sidecar
            if ((!s.persistent && state.frame_index - s.last_frame > 3) || state.frame_index - s.last_frame > 300)
               s.owner = nullptr;
         }
         if (!s.owner && s.texture.texture && state.frame_index - s.last_frame > 180)
         {
            s.texture = {};
            s.alpha_dirty = true;
         }
      }
      if (state.core[0].texture && state.frame_index - state.core_last_frame > 180)
      {
         state.core[0] = {};
         state.core[1] = {};
      }
   }

   inline void OnPresent(DeviceState& state)
   {
      ResetFrameOnRecordThread(state);
   }
}
