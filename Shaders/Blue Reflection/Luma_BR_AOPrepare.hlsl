// First step of our ambient occlusion: the scene at half the resolution, and smaller versions of it for samples that are further away.
//  FROM_SCENE: from the GBuffer. Each pixel takes the nearest one of four real pixels, so there are no positions in between two surfaces.
//  (Near and far ones in turn left rows of dots along edges, which jumped whenever the picture moved by two pixels)
//  Otherwise: the next smaller version.
#include "Includes/AmbientOcclusion.hlsl"

RWTexture2D<float> outDistance : register(u0);   // 1 / distance
RWTexture2D<float4> outNormal : register(u1);    // In view space
RWTexture2D<float4> outLight : register(u2);     // What the surface sends out, as seen from all directions

#if FROM_SCENE

Texture2D<float4> sDepth : register(t4);
Texture2D<float4> sGBuf0 : register(t5); // Albedo, occlusion of the material
Texture2D<float4> sGBuf1 : register(t6); // Reflectance, flags
Texture2D<float4> sGBuf2 : register(t7); // Normal
Texture2D<float4> sGBuf3 : register(t8); // Emission
Texture2D<float4> sGBuf5 : register(t9); // Ambient light, shadow of the main light
Texture2D<uint2> sStencil : register(t10); // Scene 1, characters 2, their skin 66

float LoadDepth(int2 at) { return sDepth.Load(int3(clamp(at, 0, int2(fullSize) - 1), 0)).x; }

// The GBuffer normal of the scene carries the normal map, with which flat floors would shade themselves. This is the normal of the geometry.
// Characters keep theirs: it is smooth where the polygons have edges. "slope" is the change of the depth per pixel
float3 SurfaceNormal(int2 at, float depth, float3 shadingNormal, out float2 slope)
{
  float3 edge[2];
  const float3 here = ViewPosition((at + 0.5) / fullSize, InverseDistance(depth));
  [unroll] for (int i = 0; i < 2; i++)
  {
    const int2 o = int2(1 - i, i);
    const float4 d = float4(LoadDepth(at - o * 2), LoadDepth(at - o), LoadDepth(at + o), LoadDepth(at + o * 2));
    // Depth is linear along a flat surface: take the side that continues in a straight line
    const bool after = abs(d.w - 2.0 * d.z + depth) < abs(d.x - 2.0 * d.y + depth);
    const float3 other = ViewPosition((at + (after ? o : -o) + 0.5) / fullSize, InverseDistance(after ? d.z : d.y));
    edge[i] = after ? other - here : here - other;
    slope[i] = after ? d.z - depth : depth - d.y;
  }
  const float3 n = normalize(cross(edge[1], edge[0])); // y runs downwards on screen
  const bool measurable = dot(n, shadingNormal) > 0.3; // Thin things have no surface
  if (!measurable) slope = 0.0;
  return measurable ? n : shadingNormal;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (any(id.xy >= uint2(size))) return;
  const int2 corner = min(int2(id.xy) * 2, int2(fullSize) - 2);
  int2 at = corner;
  float best = sDepth.Load(int3(corner, 0)).x;
  [unroll] for (int i = 1; i < 4; i++)
  {
    const int2 p = corner + int2(i & 1, i >> 1);
    const float depth = sDepth.Load(int3(p, 0)).x;
    if (depth < best) { best = depth; at = p; }
  }
  const float3 shadingNormal = DecodeNormal(sGBuf2.Load(int3(at, 0)).xy);
  const bool character = (sStencil.Load(int3(at, 0)).y & 2) != 0;
  // Leaves and nets are drawn from both sides with one normal: the side that we see is the one that faces us.
  // At outlines the normal only turns away a little, because it is smoothed or comes from a normal map
  const float3 ray = normalize(ViewPosition((at + 0.5) / fullSize, 1.0));
  const float away = dot(shadingNormal, ray);
  const float3 facingNormal = away > 0.5 ? -shadingNormal : normalize(shadingNormal - ray * max(away + 0.05, 0.0));
  float2 slope;
  const float3 normal = SurfaceNormal(at, best, facingNormal, slope);
  // The depth where the middle of the four pixels would be on this surface. Otherwise flat surfaces would look rough, as each pixel takes another corner
  outDistance[id.xy] = best < 1.0 ? InverseDistance(min(best + dot(slope, corner + 0.5 - at), 0.9999999)) : kSky;
  outNormal[id.xy] = float4(character ? facingNormal : normal, 0.0);

  float3 light = 0.0;
  [branch] if (best < 1.0 && bounce > 0.0)
  {
    // The same sum as the game's, without the reflecting part and without the small lamps
    const float4 albedo = sGBuf0.Load(int3(at, 0));
    const float4 reflectance = sGBuf1.Load(int3(at, 0));
    const float4 ambient = sGBuf5.Load(int3(at, 0));
    const float3 world = mul(shadingNormal, (float3x3)mV2W);
    light = litCol[0].rgb * saturate(-dot(world, litDir[0].xyz)) * saturate(ambient.a) + litCol[1].rgb * saturate(-dot(world, litDir[1].xyz)) + max(ambient.rgb, 0.0);
    const float4 emission = (uint(reflectance.a * 255.0 + 0.5) & 1) != 0 ? sGBuf3.Load(int3(at, 0)) : 0.0;
    const float3 glow = max(emission.rgb, 0.0) * emission.a * 32.0;
    if (emScl >= 0.0) light += glow; // Was 1 in all saved frames
    light *= albedo.rgb * (1.0 - reflectance.rgb) * lerp(albedo.rgb, 1.0, albedo.a);
    if (emScl < 0.0) light += glow;
    // Allow vibrant sunlit surfaces (wooden desks, brick paths, sunlit walls & grass) to cast natural pastel bounce light without blowing out
    const float most = Luminance(litCol[0].rgb) * 0.78 + Luminance(litCol[1].rgb) + 0.015;
    light *= min(1.0, most / max(Luminance(light), 1e-6)) * (character ? 0.62 : 1.0);
  }
  outLight[id.xy] = float4(light, 0.0);
}

#else

Texture2D<float> inDistance : register(t0);
Texture2D<float4> inNormal : register(t1);
Texture2D<float4> inLight : register(t2);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  uint2 last;
  inDistance.GetDimensions(last.x, last.y);
  if (any(id.xy >= max(last >> 1, 1))) return;
  last -= 1;
  float4 w;
  uint2 p[4];
  [unroll] for (int i = 0; i < 4; i++)
  {
    p[i] = min(id.xy * 2 + uint2(i & 1, i >> 1), last);
    w[i] = inDistance.Load(int3(p[i], 0));
  }
  // Pixels of another surface don't count. The further one wins, so that thin things disappear instead of growing
  const float farthest = min(min(w.x, w.y), min(w.z, w.w));
  const float4 gap = 1.0 / farthest - 1.0 / w; // World units
  const float reach = vRadiusParam2[0].x;
  const float4 weight = saturate(2.0 - abs(gap) / (reach * 0.15)) + 1e-4;
  float3 normal = 0.0, light = 0.0;
  [unroll] for (int j = 0; j < 4; j++)
  {
    normal += inNormal.Load(int3(p[j], 0)).xyz * weight[j];
    light += inLight.Load(int3(p[j], 0)).rgb * weight[j];
  }
  const float total = dot(weight, 1.0);
  outDistance[id.xy] = dot(w, weight) / total;
  outNormal[id.xy] = float4(normal / max(length(normal), 1e-4), 0.0);
  outLight[id.xy] = float4(light / total, 0.0);
}

#endif
