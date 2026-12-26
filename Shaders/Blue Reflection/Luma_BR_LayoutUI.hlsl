// Layout UI Polish shaders for Blue Reflection:
// 1. Compute shaders (mip_copy_cs / mip_down_cs) for runtime odd-NPOT-safe, linear-space alpha-weighted
//    mipmap generation on single-mip .kscl UI textures (eliminates loading-diamond flip specks & minification shimmer).
// 2. Pixel shader replacements for layout ps#33 (0xC470F509), ps#34 (0xE2A52FDE), ps#35 (0xEF34DEF9),
//    ps#36 (0x44DEA51B), and ps#37 (0x0EE451C3) adding analytical sub-pixel silhouette AA strictly on
//    rotated/skewed [0, 1] quads (leaves axis-aligned UI, 9-slices, tiled sprites, and vector_fonts untouched).

#ifndef SATURATE_OUT
#define SATURATE_OUT 0
#endif

#ifndef SRGB_ENCODE
#define SRGB_ENCODE 0
#endif

// -----------------------------------------------------------------------------
// sRGB <-> Linear helpers (exact IEC 61966-2-1 piecewise transfer)
// -----------------------------------------------------------------------------
float3 SrgbToLinear(float3 c)
{
   c = saturate(c);
   float3 lo = c / 12.92;
   float3 hi = pow((c + 0.055) / 1.055, 2.4);
   return (c <= 0.04045) ? lo : hi;
}

float3 LinearToSrgb(float3 c)
{
   c = saturate(c);
   float3 lo = c * 12.92;
   float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
   return (c <= 0.0031308) ? lo : hi;
}

// -----------------------------------------------------------------------------
// Compute shaders: GPU alpha-weighted mipchain builder (zero CBs, NPOT-exact)
// -----------------------------------------------------------------------------
Texture2D<float4> tMipSrc : register(t0);
RWTexture2D<unorm float4> uMipDst : register(u0);

[numthreads(8, 8, 1)]
void mip_copy_cs(uint3 tid : SV_DispatchThreadID)
{
   uint dst_w, dst_h;
   uMipDst.GetDimensions(dst_w, dst_h);
   if (tid.x >= dst_w || tid.y >= dst_h) return;

   float4 c = tMipSrc.Load(int3(tid.xy, 0));
#if SRGB_ENCODE
   c.rgb = LinearToSrgb(c.rgb);
#endif
   uMipDst[tid.xy] = saturate(c);
}

[numthreads(8, 8, 1)]
void mip_down_cs(uint3 tid : SV_DispatchThreadID)
{
   uint src_w, src_h, dst_w, dst_h;
   tMipSrc.GetDimensions(src_w, src_h);
   uMipDst.GetDimensions(dst_w, dst_h);
   if (tid.x >= dst_w || tid.y >= dst_h) return;

   uint sx0 = tid.x * 2u;
   uint sx1 = (tid.x + 1u == dst_w) ? src_w : min(sx0 + 2u, src_w);
   uint sy0 = tid.y * 2u;
   uint sy1 = (tid.y + 1u == dst_h) ? src_h : min(sy0 + 2u, src_h);

   float3 premul_sum = 0.0;
   float3 plain_sum = 0.0;
   float alpha_sum = 0.0;
   float count = 0.0;

   [loop]
   for (uint sy = sy0; sy < sy1; sy++)
   {
      [loop]
      for (uint sx = sx0; sx < sx1; sx++)
      {
         float4 s = tMipSrc.Load(int3(sx, sy, 0));
         float3 lin = SrgbToLinear(s.rgb);
         premul_sum += lin * s.a;
         plain_sum += lin;
         alpha_sum += s.a;
         count += 1.0;
      }
   }

   float3 out_lin = (alpha_sum > 1e-5) ? (premul_sum / alpha_sum) : (plain_sum / max(count, 1.0));
   float out_a = alpha_sum / max(count, 1.0);
   uMipDst[tid.xy] = float4(LinearToSrgb(out_lin), saturate(out_a));
}

// -----------------------------------------------------------------------------
// Analytical rotated/skewed quad silhouette coverage (strictly [0, 1] quads)
// -----------------------------------------------------------------------------
float ComputeTiltedQuadEdgeCoverage(float2 uv)
{
   // Safety guard: never touch pixels outside [0, 1] (wrapped/scrolled quads)
   if (any(uv < -1e-4) || any(uv > 1.0001))
      return 1.0;

   float2 du = float2(ddx_fine(uv.x), ddy_fine(uv.x));
   float2 dv = float2(ddx_fine(uv.y), ddy_fine(uv.y));
   float len_u = length(du);
   float len_v = length(dv);

   // Require sin(angle) > 0.01 (~0.57 deg) from BOTH screen axes so axis-aligned
   // and 90/180/270-deg rotated UI quads are 100% bit-exact untouched.
   const float tilt_thresh = 0.01;
   float cov = 1.0;

   if (len_u > 1e-6)
   {
      float min_du = min(abs(du.x), abs(du.y));
      if (min_du > len_u * tilt_thresh)
      {
         float dist_u_px = min(uv.x, 1.0 - uv.x) / len_u;
         cov *= saturate(dist_u_px);
      }
   }
   if (len_v > 1e-6)
   {
      float min_dv = min(abs(dv.x), abs(dv.y));
      if (min_dv > len_v * tilt_thresh)
      {
         float dist_v_px = min(uv.y, 1.0 - uv.y) / len_v;
         cov *= saturate(dist_v_px);
      }
   }
   return cov;
}

float4 FinishLayoutOut(float4 col)
{
#if SATURATE_OUT
   return saturate(col);
#else
   return col;
#endif
}

// Shared layout blend operator matching layout ps#36 (0x44DEA51B) and ps#37 (0x0EE451C3)
float3 BlendLayoutColor(float3 base_rgb, float base_a, float3 over_rgb, float over_a, int mode)
{
   if (mode == 2) return lerp(base_rgb, over_rgb, over_a);
   if (mode == 3) return over_rgb * base_rgb;
   if (mode == 1) return saturate(base_a * base_rgb + over_rgb * over_a);
   if (mode == 4) return over_rgb;
   if (mode == 5) return saturate(base_a * base_rgb - over_rgb * over_a);
   if (mode == 6) return saturate(2.0 * over_rgb * base_rgb);
   if (mode == 7) return saturate(base_rgb / (1.0 - over_rgb));
   if (mode == 8) return saturate(1.0 - (1.0 - base_rgb) / over_rgb);
   if (mode == 9) return saturate(base_rgb + over_rgb - 2.0 * over_rgb * base_rgb);
   return base_rgb;
}

float BlendLayoutAlpha(float base_a, float over_a, int alpha_mode)
{
   return (alpha_mode != 0) ? min(over_a, base_a) : max(over_a, base_a);
}

// -----------------------------------------------------------------------------
// layout ps#33 (0xC470F509) and layout ps#35 (0xEF34DEF9)
// -----------------------------------------------------------------------------
SamplerState __smpsStage0 : register(s0);
SamplerState __smpsStage1 : register(s1);
SamplerState __smpsStage2 : register(s2);
Texture2D<float4> sStage0 : register(t0);
Texture2D<float4> sStage1 : register(t1);
Texture2D<float4> sStage2 : register(t2);

cbuffer cbLayoutSimple : register(b0)
{
   float cbSimple_vATest;
};

float4 layout_ps33_aa(float4 pos : SV_Position, float4 v1 : TEXCOORD0, float2 v2 : TEXCOORD1) : SV_Target0
{
   float4 col = sStage0.Sample(__smpsStage0, v2) * v1;
   if (col.a < cbSimple_vATest) discard;
   col.a *= ComputeTiltedQuadEdgeCoverage(v2);
   return FinishLayoutOut(col);
}

float4 layout_ps35_aa(float4 pos : SV_Position, float4 v1 : TEXCOORD0, float4 v2 : TEXCOORD1) : SV_Target0
{
   float4 col = sStage0.Sample(__smpsStage0, v2.xy) * v1;
   if (col.a < cbSimple_vATest) discard;
   col.a *= ComputeTiltedQuadEdgeCoverage(v2.xy);
   return FinishLayoutOut(col);
}

// -----------------------------------------------------------------------------
// layout ps#34 (0xE2A52FDE)
// -----------------------------------------------------------------------------
cbuffer cbLayout34 : register(b0)
{
   float4 WhiteColorInterpolationRGBA;
   float4 BlackColorInterpolationRGBA;
   float cb34_vATest;
};

float4 layout_ps34_aa(float4 pos : SV_Position, float4 v1 : TEXCOORD0, float2 v2 : TEXCOORD1) : SV_Target0
{
   float4 tex = sStage0.Sample(__smpsStage0, v2);
   float4 col = tex * v1;
   if (col.a < cb34_vATest) discard;
   float3 w2 = WhiteColorInterpolationRGBA.rgb * WhiteColorInterpolationRGBA.rgb;
   float3 b2 = BlackColorInterpolationRGBA.rgb * BlackColorInterpolationRGBA.rgb;
   float3 rgb = w2 * col.rgb + (1.0 - col.rgb) * b2;
   float a = col.a * ComputeTiltedQuadEdgeCoverage(v2);
   return FinishLayoutOut(float4(rgb, a));
}

// -----------------------------------------------------------------------------
// layout ps#36 (0x44DEA51B)
// -----------------------------------------------------------------------------
cbuffer cbLayout36 : register(b0)
{
   int cb36_Blend1Color;
   int cb36_Blend1Alpha;
   int2 cb36_Pad0;
   float4 cb36_White;
   float4 cb36_Black;
   float2 cb36_IndirectScale;
   float cb36_vATest;
   float cb36_Pad1;
};

float4 layout_ps36_aa(float4 pos : SV_Position, float4 v1 : TEXCOORD0, float4 v2 : TEXCOORD1) : SV_Target0
{
   float4 base_col;
   if (cb36_Blend1Color >= 10)
   {
      float4 ind = sStage1.Sample(__smpsStage1, v2.wz);
      float2 off = (ind.xy - 0.5) * (2.0 * cb36_IndirectScale);
      base_col = sStage0.Sample(__smpsStage0, v2.xy + off);
      base_col.a = min(ind.a, base_col.a);
   }
   else
   {
      base_col = sStage0.Sample(__smpsStage0, v2.xy);
      float4 ov = sStage1.Sample(__smpsStage1, v2.wz);
      base_col.rgb = BlendLayoutColor(base_col.rgb, base_col.a, ov.rgb, ov.a, cb36_Blend1Color);
      base_col.a = BlendLayoutAlpha(base_col.a, ov.a, cb36_Blend1Alpha);
   }

   float4 col = base_col * v1;
   if (col.a < cb36_vATest) discard;
   float3 w2 = cb36_White.rgb * cb36_White.rgb;
   float3 b2 = cb36_Black.rgb * cb36_Black.rgb;
   float3 rgb = w2 * col.rgb + (1.0 - col.rgb) * b2;
   float a = col.a * ComputeTiltedQuadEdgeCoverage(v2.xy);
   return FinishLayoutOut(float4(rgb, a));
}

// -----------------------------------------------------------------------------
// layout ps#37 (0x0EE451C3)
// -----------------------------------------------------------------------------
cbuffer cbLayout37 : register(b0)
{
   int cb37_Blend1Color;
   int cb37_Blend1Alpha;
   int cb37_Blend2Color;
   int cb37_Blend2Alpha;
   float4 cb37_White;
   float4 cb37_Black;
   float2 cb37_IndirectScale;
   float cb37_vATest;
   float cb37_Pad1;
};

float4 layout_ps37_aa(float4 pos : SV_Position, float4 v1 : TEXCOORD0, float4 v2 : TEXCOORD1, float2 v3 : TEXCOORD2) : SV_Target0
{
   bool ind1 = (cb37_Blend1Color >= 10);
   bool ind2 = (cb37_Blend2Color >= 10);
   bool consumed2 = false;
   float4 base_col;

   if (ind1)
   {
      if (cb37_Blend1Color == 10)
      {
         float4 ind = sStage1.Sample(__smpsStage1, v2.wz);
         float2 off = (ind.xy - 0.5) * (2.0 * cb37_IndirectScale);
         base_col = sStage0.Sample(__smpsStage0, v2.xy + off);
         base_col.a = min(ind.a, base_col.a);
      }
      else if (cb37_Blend1Color == 11)
      {
         float4 s1 = sStage1.Sample(__smpsStage1, v2.wz);
         float4 s2 = sStage2.Sample(__smpsStage2, v3.xy);
         float2 blended_xy = BlendLayoutColor(float3(s2.xy, 0.5), s2.a, float3(s1.xy, 0.5), s1.a, cb37_Blend2Color).xy;
         float blended_a = BlendLayoutAlpha(s2.a, s1.a, cb37_Blend2Alpha);
         float2 off = (blended_xy - 0.5) * (2.0 * cb37_IndirectScale);
         base_col = sStage0.Sample(__smpsStage0, v2.xy + off);
         base_col.a = min(blended_a, base_col.a);
         consumed2 = true;
      }
      else
      {
         float4 ind = sStage1.Sample(__smpsStage1, v2.wz);
         float2 off = (ind.xy - 0.5) * (2.0 * cb37_IndirectScale);
         base_col = sStage0.Sample(__smpsStage0, v2.xy + off);
         base_col.a = min(ind.a, base_col.a);
      }
   }
   else
   {
      base_col = sStage0.Sample(__smpsStage0, v2.xy);
      float4 ov1;
      if (ind2)
      {
         float4 ind = sStage2.Sample(__smpsStage2, v3.xy);
         float2 off = (ind.xy - 0.5) * (2.0 * cb37_IndirectScale);
         ov1 = sStage1.Sample(__smpsStage1, v2.wz + off);
         ov1.a = min(ind.a, ov1.a);
         consumed2 = true;
      }
      else
      {
         ov1 = sStage1.Sample(__smpsStage1, v2.wz);
      }
      base_col.rgb = BlendLayoutColor(base_col.rgb, base_col.a, ov1.rgb, ov1.a, cb37_Blend1Color);
      base_col.a = BlendLayoutAlpha(base_col.a, ov1.a, cb37_Blend1Alpha);
   }

   if (!consumed2)
   {
      float4 ov2 = sStage2.Sample(__smpsStage2, v3.xy);
      base_col.rgb = BlendLayoutColor(base_col.rgb, base_col.a, ov2.rgb, ov2.a, cb37_Blend2Color);
      base_col.a = BlendLayoutAlpha(base_col.a, ov2.a, cb37_Blend2Alpha);
   }

   float4 col = base_col * v1;
   if (col.a < cb37_vATest) discard;
   float3 w2 = cb37_White.rgb * cb37_White.rgb;
   float3 b2 = cb37_Black.rgb * cb37_Black.rgb;
   float3 rgb = w2 * col.rgb + (1.0 - col.rgb) * b2;
   float a = col.a * ComputeTiltedQuadEdgeCoverage(v2.xy);
   return FinishLayoutOut(float4(rgb, a));
}
