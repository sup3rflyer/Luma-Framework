// Brings our ambient occlusion, enriched bounce light, and tight full-res screen-space contact shadows to full resolution right before deferred lighting:
//  target 0 (albedo.a): multiplied into material occlusion (same place as the game's own AO)
//  target 1 (ambient.rgb + shadow.a): rgb added to ambient light (SSGI bounce), alpha multiplied into shadow mask (screen-space contact shadows)
// When CONTACT_ONLY == 1 (used with DXR RTGI + 4K raster shadows), renders ONLY full-res contact shadows directly into SV_Target0.a (ambient/shadow alpha)
// without running half-res AO Prepare/Gather/Filter or touching albedo.
#include "Includes/AmbientOcclusion.hlsl"

#ifndef CONTACT_ONLY
#define CONTACT_ONLY 0
#endif

#if CONTACT_ONLY
Texture2D<float4> sDepth : register(t4);
Texture2D<float4> sGBuf2 : register(t7);
Texture2D<uint2> sStencil : register(t8); // Scene 1, characters 2, their skin 66
#else
Texture2D<float> inDistance : register(t0);
Texture2D<float4> inNormal : register(t1);
Texture2D<float4> inLight : register(t2);
Texture2D<float4> sDepth : register(t4);
Texture2D<uint2> sStencil : register(t8); // Scene 1, characters 2, their skin 66
#endif

static const float kGain = 2.15;             // Crisp concave 45-90 deg corner darkening now that 0-angle flat papers/decals stay spotless
static const float kBounceBoost = 1.25;      // Richer Kishida pastel color bleed from sunlit floors/walls/grass
static const float kCharacterShade = 0.50;   // On characters, AO shifts cel-shading ramps so keep it gentle
static const float3 kCharacterLight = float3(0.72, 0.72, 0.72); // Sunlit floors & walls gently warm characters' skirts & skin

float ContactIGN(float2 p)
{
  return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

// Exact full-resolution geometric surface normal and depth-slope bias in view space from adjacent sDepth taps,
// preventing half-res normal bleed across sharp walls, pillars, desks, and furniture edges, with zero ddx/ddy divergence.
float3 FullResGeoNormal(int2 pixel, float depth, float3 hereView, float3 fallbackNormal, out float slopeBias)
{
  slopeBias = 0.0;
  const int2 maxP = int2(fullSize) - 1;
  const float dL = sDepth.Load(int3(max(pixel.x - 1, 0), pixel.y, 0)).x;
  const float dR = sDepth.Load(int3(min(pixel.x + 1, maxP.x), pixel.y, 0)).x;
  const float dU = sDepth.Load(int3(pixel.x, max(pixel.y - 1, 0), 0)).x;
  const float dD = sDepth.Load(int3(pixel.x, min(pixel.y + 1, maxP.y), 0)).x;

  // Prefer the non-sky neighbor with smallest depth jump on each axis
  const bool useR = (dL >= 1.0) || (dR < 1.0 && abs(dR - depth) < abs(dL - depth));
  const bool useD = (dU >= 1.0) || (dD < 1.0 && abs(dD - depth) < abs(dU - depth));
  const float dx = useR ? dR : dL;
  const float dy = useD ? dD : dU;
  if (dx >= 1.0 || dy >= 1.0) return fallbackNormal;

  const float3 pX = ViewPosition((float2(pixel + int2(useR ? 1 : -1, 0)) + 0.5) / fullSize, InverseDistance(dx));
  const float3 pY = ViewPosition((float2(pixel + int2(0, useD ? 1 : -1)) + 0.5) / fullSize, InverseDistance(dy));
  const float3 eX = useR ? (pX - hereView) : (hereView - pX);
  const float3 eY = useD ? (pY - hereView) : (hereView - pY);
  // Continuous-side depth slope bias prevents flat/sloped floor tiles from self-shadowing without collapsing the depth band
  slopeBias = clamp(max(abs(eX.z), abs(eY.z)) * 0.9, 0.0, 0.60);
  const float3 n = cross(eY, eX);
  const float len2 = dot(n, n);
  return len2 > 1e-12 ? n * rsqrt(len2) : fallbackNormal;
}

// Tight screen-space contact shadow raymarch toward the main light (-litDir[0]) on scene surfaces:
// grounds shoes, chair/desk legs, books, and props without harsh vertical pillar bars, comb striping,
// foliage speckles, or cel-ramp blotches on characters.
float ComputeContactShadowWithNormal(int2 pixel, float depth, float3 hereView, float3 smoothNormalView, float3 geoN, float slopeBias, float planarConf, bool character)
{
  // Never inject screen-space raymarch noise into characters' sharp cel-shading toon ramps
  if (character) return 1.0;

  const float viewDist = -hereView.z;
  const float distFade = 1.0 - smoothstep(1000.0, 1600.0, viewDist);
  if (distFade <= 0.001 || planarConf <= 0.001) return 1.0;

  // World-space sun direction (-litDir[0]) -> view space via orthonormal transpose of mV2W
  const float3 toLightWorld = -litDir[0].xyz;
  const float lLen = length(toLightWorld);
  if (lLen < 1e-4) return 1.0;
  const float3 Lworld = toLightWorld / lLen;
  const float3 Lview = normalize(float3(dot(Lworld, mV2W[0].xyz), dot(Lworld, mV2W[1].xyz), dot(Lworld, mV2W[2].xyz)));

  if (dot(smoothNormalView, Lview) <= 0.10) return 1.0;

  // Only cast contact shadows on surfaces clearly facing the light (prevents harsh dark stripes on grazing pillars/walls)
  const float ndotl = dot(geoN, Lview);
  if (ndotl <= 0.16) return 1.0;
  const float facingFade = smoothstep(0.16, 0.42, ndotl);

  // Physical contact reach (~24 cm), capped to <= 28 screen pixels (in 4K) with linear UV + perspective-correct 1/z march (up to 20 steps)
  const float worldReach = 24.0;
  const float normalBias = clamp(viewDist * 0.0012, 0.22, 1.0);
  const float3 startView = hereView + geoN * normalBias;
  if (startView.z >= -1.0) return 1.0;
  const float3 rawEndView = startView + Lview * worldReach;
  if (rawEndView.z >= -1.0) return 1.0;

  const float2 startUV = ProjectViewToUV(startView);
  const float2 rawEndUV = ProjectViewToUV(rawEndView);
  const float2 deltaPx = (rawEndUV - startUV) * fullSize;
  const float pxLen = length(deltaPx);
  if (pxLen < 0.75) return 1.0;
  const float pxFade = smoothstep(0.75, 2.5, pxLen);

  const float maxPx = 28.0 * (fullSize.y / 2160.0); // The same length in the world at every resolution
  const float rayScale = min(1.0, maxPx / pxLen);
  const float effectiveReach = worldReach * rayScale;
  const float3 endView = startView + Lview * effectiveReach;
  if (endView.z >= -1.0) return 1.0;

  const float2 endUV = ProjectViewToUV(endView);
  const float startInvZ = 1.0 / (-startView.z);
  const float endInvZ = 1.0 / (-endView.z);

  const float minDiff = 0.35 + slopeBias;
  // Scale slab thickness with slopeBias so steep/distant floor angles never collapse or invert the accepted depth band
  const float thickness = clamp(3.2 + slopeBias * 2.5 + viewDist * 0.0032, 3.2, 8.5);

  const float ign = ContactIGN(float2(pixel));
  const int steps = clamp(int(ceil(pxLen * 1.0)), 6, 20);
  const float invSteps = 1.0 / float(steps);
  float occluded = 0.0;
  float prevRayDist = -startView.z;
  [loop] for (int i = 0; i < steps; i++)
  {
    const float t = (float(i) + 0.5 + (ign - 0.5) * 0.40) * invSteps;
    const float2 suv = lerp(startUV, endUV, t);
    if (any(suv <= 0.001) || any(suv >= 0.999)) break;

    const int2 sp = clamp(int2(suv * fullSize), int2(0, 0), int2(fullSize) - 1);
    const float sd = sDepth.Load(int3(sp, 0)).x;
    const float rayDist = 1.0 / lerp(startInvZ, endInvZ, t);
    if (sd < 1.0)
    {
      const float sceneDist = 1.0 / InverseDistance(sd);
      const float diff = rayDist - sceneDist; // > 0 means ray is behind scene surface (occluded)
      // Require front-to-behind crossing (prevRayDist in front of or near occluder) to reject unrelated foreground surfaces
      if (diff > minDiff && diff < thickness && prevRayDist <= sceneDist + 1.8)
      {
        const float depthBand = smoothstep(minDiff, minDiff + 0.5, diff) * (1.0 - smoothstep(thickness * 0.50, thickness, diff));
        const float distFalloff = 1.0 - smoothstep(0.55, 1.0, t);
        occluded = max(occluded, depthBand * distFalloff);
        if (occluded > 0.96) break;
      }
    }
    prevRayDist = rayDist;
  }

  static const float kMaxStrength = 0.72;
  return 1.0 - occluded * pxFade * kMaxStrength * distFade * facingFade * planarConf * saturate(contactShadows);
}

float ComputeContactShadow(int2 pixel, float depth, float3 hereView, float3 smoothNormalView, bool character)
{
  if (character) return 1.0;
  float slopeBias;
  const float3 geoN = FullResGeoNormal(pixel, depth, hereView, smoothNormalView, slopeBias);
  const float planarConf = smoothstep(0.60, 0.88, dot(geoN, smoothNormalView));
  return ComputeContactShadowWithNormal(pixel, depth, hereView, smoothNormalView, geoN, slopeBias, planarConf, false);
}

// Tight full-resolution micro-contact crevice AO (~7.5 cm world radius, cubic falloff -> razor-tight seam grounding):
// Grounds thin metal desk/chair legs, shoe soles, books, bags, and skirting boards in shaded indoor rooms where
// half-res denoised DXR RTGI smooths over 2-4 cm micro-crevices.
float ComputeMicroContactAO(int2 pixel, float3 hereView, float3 geoN, float slopeBias, float planarConf)
{
  const float viewDist = -hereView.z;
  const float distFade = 1.0 - smoothstep(900.0, 1450.0, viewDist);
  if (distFade <= 0.001 || planarConf <= 0.001) return 1.0;

  static const float kWorldRadius = 7.5; // cm (7.5 cm reach; cubic falloff concentrates darkening tightly in 0-3.5 cm!)
  const float cmPerPx = max(abs(vViewParam.x) * viewDist / max(fullSize.x, 1.0), 1e-4);
  const float maxPx = 22.0 * (fullSize.y / 2160.0);
  const float pxRadius = clamp(kWorldRadius / cmPerPx, 2.5, maxPx);
  const int2 maxP = int2(fullSize) - 1;

  const float ignA = ContactIGN(float2(pixel));
  const float ignR = ContactIGN(float2(pixel) * 1.37 + float2(17.0, 31.0));
  const float minSin = 0.18 + slopeBias * 0.24;
  const float maxDist2 = kWorldRadius * kWorldRadius;

  // 8 directions 45 degrees apart from one sin and cos: every second one is an exact quarter turn of the one before last
  static const float c45 = 0.70710678;
  float2 dirPx, nextPx;
  sincos(ignA * (PI * 0.25), dirPx.y, dirPx.x);
  nextPx = float2(dirPx.x - dirPx.y, dirPx.x + dirPx.y) * c45;

  float occSum = 0.0;
  [unroll] for (int d = 0; d < 8; d++)
  {
    float dirOcc = 0.0;
    [unroll] for (int s = 0; s < 3; s++)
    {
      const float fracS = (float(s) + 0.35 + 0.55 * ignR) * (1.0 / 3.0);
      const float rPx = max(1.25, pxRadius * (fracS * fracS * 0.70 + fracS * 0.30));
      const int2 sp = clamp(int2(round(float2(pixel) + dirPx * rPx)), int2(0, 0), maxP);
      const float sd = sDepth.Load(int3(sp, 0)).x;
      if (sd < 1.0)
      {
        const float3 sPos = ViewPosition((float2(sp) + 0.5) / fullSize, InverseDistance(sd));
        const float3 delta = sPos - hereView;
        const float d2 = dot(delta, delta);
        if (d2 > 0.04 && d2 < maxDist2)
        {
          const float dist = sqrt(d2);
          const float sinElev = dot(delta, geoN) / dist;
          const float falloff = 1.0 - dist / kWorldRadius;
          const float h = smoothstep(minSin, minSin + 0.48, sinElev) * (falloff * falloff * falloff);
          dirOcc = max(dirOcc, h);
        }
      }
    }
    occSum += dirOcc;
    const float2 quarterTurn = float2(-dirPx.y, dirPx.x);
    dirPx = nextPx;
    nextPx = quarterTurn;
  }

  const float avgOcc = occSum * 0.125;
  const float shade = min(avgOcc * 1.90, 0.56);
  return 1.0 - shade * distFade * planarConf * saturate(contactShadows);
}

#if CONTACT_ONLY

void main(float4 position : SV_Position, out float4 outOcc : SV_Target0, out float4 outLight : SV_Target1)
{
  if (contactShadows <= 0.001) discard;
  const int2 pixel = int2(position.xy);
  const float depth = sDepth.Load(int3(pixel, 0)).x;
  if (depth >= 1.0) discard;
  const uint stencil = sStencil.Load(int3(pixel, 0)).y;
  if ((stencil & 2u) != 0u) discard;

  const float inverseDistance = InverseDistance(depth);
  const float3 here = ViewPosition(position.xy / fullSize, inverseDistance);
  if (-here.z >= 1600.0) discard;

  const float3 shadingNormal = DecodeNormal(sGBuf2.Load(int3(pixel, 0)).xy);
  const float3 ray = normalize(here);
  const float away = dot(shadingNormal, ray);
  const float3 facingNormal = away > 0.5 ? -shadingNormal : normalize(shadingNormal - ray * max(away + 0.05, 0.0));

  float slopeBias;
  const float3 geoN = FullResGeoNormal(pixel, depth, here, facingNormal, slopeBias);
  const float planarConf = smoothstep(0.60, 0.88, dot(geoN, facingNormal));

  const float microAO = ComputeMicroContactAO(pixel, here, geoN, slopeBias, planarConf);
  const float cs = (dlPad > 0.5) ? ComputeContactShadowWithNormal(pixel, depth, here, facingNormal, geoN, slopeBias, planarConf, false) : 1.0;
  outOcc = float4(1.0, 1.0, 1.0, microAO);
  outLight = float4(1.0, 1.0, 1.0, cs);
}

#else

void main(float4 position : SV_Position, out float4 occlusion : SV_Target0, out float4 light : SV_Target1)
{
  const int2 pixel = int2(position.xy);
  occlusion = 1.0;
  light = float4(0.0, 0.0, 0.0, 1.0);
  const float depth = sDepth.Load(int3(pixel, 0)).x;
  if (depth == 1.0) discard;

  const float inverseDistance = InverseDistance(depth);
  const float3 here = ViewPosition(position.xy / fullSize, inverseDistance);
  const float tolerance = 1.0 / (abs(vViewParam.x) / size.x / inverseDistance * 2.0 + 0.5);
  const float2 coord = position.xy * 0.5 - 0.5;
  const int2 corner = int2(floor(coord));
  const float2 f = coord - corner;

  const bool wantAO = (strength > 0.001 || bounce > 0.001);
  float4 sum = 0.0, nearest = 0.0;
  float3 normalSum = 0.0, nearestNormal = float3(0.0, 0.0, 1.0);
  float total = 0.0, least = 1e9;
  [unroll] for (int i = 0; i < 4; i++)
  {
    const int2 o = int2(i & 1, i >> 1);
    const int2 at = clamp(corner + o, 0, int2(size) - 1);
    const float3 nAt = inNormal.Load(int3(at, 0)).xyz;
    const float3 other = ViewPosition((at + 0.5) / size, inDistance.Load(int3(at, 0)));
    const float off = abs(dot(other - here, nAt));
    const float4 value = wantAO ? inLight.Load(int3(at, 0)) : float4(0.0, 0.0, 0.0, 0.0);
    const float weight = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y) * saturate(1.5 - off * tolerance);
    sum += value * weight;
    normalSum += nAt * weight;
    total += weight;
    if (off < least) { least = off; nearest = value; nearestNormal = nAt; }
  }
  // Thin things that half of the resolution missed: the neighbour that lies closest to this surface
  const float4 value = total > 0.02 ? sum / total : nearest;
  const float3 surfNormal = normalize(total > 0.02 ? normalSum : nearestNormal);

  const uint stencil = sStencil.Load(int3(pixel, 0)).y;
  const bool character = (stencil & 2) != 0;
  if (wantAO)
  {
    // Slightly deeper concave corner headroom (up to 1.4x game's flat clamp, max 0.68) now that 0-angle flat surfaces are clean
    const float most = min(vOccParam[0].y * 1.40, 0.68);
    const float shade = most * (1.0 - exp(-value.a * vOccParam[0].x * kGain / max(most, 1e-3)));
    occlusion.a = saturate(1.0 - shade * strength * (character ? kCharacterShade : 1.0));
    light.rgb = max(value.rgb, 0.0) * (bounce * kBounceBoost) * (character ? kCharacterLight : 1.0);
  }
  light.a = (contactShadows > 0.001 && dlPad > 0.5) ? ComputeContactShadow(pixel, depth, here, surfNormal, character) : 1.0;
}

#endif
