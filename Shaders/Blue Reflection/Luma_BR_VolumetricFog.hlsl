// Shadowed Volumetric Fog replacement for Blue Reflection's heightfog passes (0xF6D20502 / 0xFCBACB51).
//
// VOL_PASS:
//   0 = Half-res 32-step shadow-cascade volumetric raymarch (uses the game's own heightfog VS + cb0 + sSceneDepth)
//   1 = Half-res 5x5 depth-aware bilateral filter (silky noise-free volumetric sunbeams, razor-sharp on silhouettes)
//   2 = Full-res Apply A (replaces 0xF6D20502: C2-smooth onset eliminating the 9 m fog line + shadowed inscatter + sunbeams)
//   3 = Full-res Apply B (replaces 0xFCBACB51: sky heightfog pass with matching smooth onset & subtle volumetric glow)

#ifndef VOL_PASS
#define VOL_PASS 2
#endif

static const float PI = 3.14159265359;

// -----------------------------------------------------------------------------
// Shared C2-smooth fog onset (eliminates the hard C1 kink at startDist = -fog.y / fog.x)
// Local density rho(d) = smoothstep(t0, t1, d) with t0 = startDist - halfW, t1 = startDist + halfW.
// Its exact integral from 0 to d is:
//   0                                    for d <= t0
//   span * (u^3 - 0.5 * u^4)             for t0 < d < t1, u = (d - t0) / span
//   d - startDist                        for d >= t1  (EXACT vanilla far-distance optical depth!)
// -----------------------------------------------------------------------------
void GetSmoothRampBounds(float fogSlope, float fogOffset, out float startDist, out float t0, out float t1)
{
  if (fogSlope > 1e-9 && fogOffset < 0.0)
  {
    startDist = -fogOffset / fogSlope;
    const float halfW = min(startDist * 0.80, 750.0);
    t0 = startDist - halfW;
    t1 = startDist + halfW;
  }
  else
  {
    startDist = 0.0;
    t0 = 0.0;
    t1 = 0.0;
  }
}

float SmoothFogEffectiveDist(float viewDist, float fogSlope, float fogOffset)
{
  float res = max(viewDist, 0.0);
  if (fogSlope > 1e-9 && fogOffset < 0.0)
  {
    float startDist, t0, t1;
    GetSmoothRampBounds(fogSlope, fogOffset, startDist, t0, t1);
    const float span = max(t1 - t0, 1e-3);
    if (viewDist <= t0)
      res = 0.0;
    else if (viewDist < t1)
    {
      const float u = (viewDist - t0) / span;
      const float u2 = u * u;
      res = span * (u2 * u - 0.5 * u2 * u2);
    }
    else
      res = viewDist - startDist;
  }
  return res;
}

float SmoothFogDist(float viewDist, float fogSlope, float fogOffset)
{
  float res = max(viewDist * fogSlope + fogOffset, 0.0);
  if (fogSlope > 1e-9 && fogOffset < 0.0)
    res = SmoothFogEffectiveDist(viewDist, fogSlope, fogOffset) * fogSlope;
  return res;
}

float VolIGN(float2 p)
{
  return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

// =============================================================================
// PASS 1: Half-res separable 7-tap (H then V -> 7x7) depth-aware bilateral blur of volumetric buffer
// =============================================================================
#if VOL_PASS == 1

cbuffer VolBlurCB : register(b0)
{
  float4 blurInfo; // xy = halfSize, zw = axis direction (1,0) for H pass or (0,1) for V pass
};

Texture2D<float4> sVolRaw : register(t0);

float4 main(float4 pos : SV_Position) : SV_Target0
{
  const int2 center = int2(pos.xy);
  const int2 maxP = int2(blurInfo.xy) - 1;
  const int2 axis = int2(round(blurInfo.zw));
  const float4 c = sVolRaw.Load(int3(clamp(center, int2(0, 0), maxP), 0));
  const float z0 = c.z;
  const bool sky0 = (z0 > 40000.0);
  const float invZSigmaLog2 = -1.44269504 / max(z0 * 0.055, 10.0);

  float2 sum = c.xy;
  float wSum = 1.0;

  [unroll] for (int k = -3; k <= 3; k++)
  {
    if (k == 0) continue;
    const int2 sp = clamp(center + axis * k, int2(0, 0), maxP);
    const float4 s = sVolRaw.Load(int3(sp, 0));
    const bool skyS = (s.z > 40000.0);
    if (skyS != sky0) continue;
    const float d2 = float(k * k);
    const float wSpatial = exp2(d2 * (-0.16 * 1.44269504)); // sigma ~ 1.77 px at half-res (silky 7x7 support)
    const float wDepth = sky0 ? 1.0 : exp2(abs(s.z - z0) * invZSigmaLog2);
    const float w = wSpatial * wDepth;
    sum += s.xy * w;
    wSum += w;
  }

  return float4(sum / max(wSum, 1e-5), z0, 1.0);
}

#else

// =============================================================================
// Game's exact heightfog constant buffer layout (cb0)
//   0xF6D20502 (VOL_PASS 0 & 2): c72 = fog, c73..c76 = Scat[0..3]
//   0xFCBACB51 (VOL_PASS 3):     c72..c75 = Scat[0..3], c76 = fog
// =============================================================================
cbuffer _Globals : register(b0)
{
  float4 litDir             : packoffset(c0);
  float4 litCol             : packoffset(c1);
  float4 vEye               : packoffset(c2);
  int    hFogType[3]        : packoffset(c3);
  float4 cHFog[3]           : packoffset(c6);
  float4 hFogParam[3]       : packoffset(c9);
  float  hFogFlucPrms[60]   : packoffset(c12);
#if VOL_PASS == 3
  float4 Scat[4]            : packoffset(c72);
  float4 fog                : packoffset(c76);
#else
  float4 fog                : packoffset(c72);
  float4 Scat[4]            : packoffset(c73);
#endif
  float4 vP2V               : packoffset(c77);
  row_major float4x4 mV2W   : packoffset(c78);
};

cbuffer VolFogCB : register(b1)
{
  row_major float4x4 mW2S[4];
  float4 window[4];        // (w, h, left, top) in texels
  float4 textureScale[4];  // (1/texW, 1/texH, 0, 0)
  float4 mapSize;          // per-cascade map size
  float4 fullSizeAndInv;   // xy = fullSize, zw = 1 / fullSize
  float4 halfSizeAndInv;   // xy = halfSize, zw = 1 / halfSize
  float4 volParams;        // x = hasShadows (0/1), y = shaftStrength, z = shadowContrast, w = isVariantB
};

SamplerState __smpsSceneDepth : register(s0);
SamplerState __smpsSceneColor : register(s1);
Texture2D<float4> sSceneDepth : register(t0);
Texture2D<float4> sSceneColor : register(t1);

// =============================================================================
// PASS 0: Half-res 32-step shadow-cascade volumetric raymarch
// =============================================================================
#if VOL_PASS == 0

SamplerState sShadowPoint : register(s4);
Texture2D<float4> sShadow0 : register(t4);
Texture2D<float4> sShadow1 : register(t5);
Texture2D<float4> sShadow2 : register(t6);
Texture2D<float4> sShadow3 : register(t7);

float SampleCascadeDepth(int c, float2 uv)
{
  [branch] switch (c)
  {
    case 0: return sShadow0.SampleLevel(sShadowPoint, uv, 0).x;
    case 1: return sShadow1.SampleLevel(sShadowPoint, uv, 0).x;
    case 2: return sShadow2.SampleLevel(sShadowPoint, uv, 0).x;
    default: return sShadow3.SampleLevel(sShadowPoint, uv, 0).x;
  }
}

// The view ray in the space of each shadow cascade. The projections are orthographic, so a position on it is origin + dir * d there too
struct CascadeRays
{
  float3 origin[4];
  float3 dir[4];
};

CascadeRays GetCascadeRays(float3 rayOrigin, float3 rayDir)
{
  CascadeRays rays;
  [unroll] for (int c = 0; c < 4; c++)
  {
    const bool used = window[c].x > 0.0 && window[c].y > 0.0;
    rays.origin[c] = used ? mul(float4(rayOrigin, 1.0), mW2S[c]).xyz : -1.0; // Outside for every step
    rays.dir[c] = used ? mul(float4(rayDir, 0.0), mW2S[c]).xyz : 0.0;
  }
  return rays;
}

// Tests whether the point at distance d along the ray is directly sunlit using the tightest covering shadow cascade.
// Outside all 4 cascades returns 1.0 (open sky / distant unshadowed atmosphere).
float SampleShadowVisibility(CascadeRays rays, float d)
{
  float vis = 1.0;
  bool found = false;
  [unroll] for (int c = 0; c < 4; c++)
  {
    if (!found)
    {
      const float3 sp = rays.origin[c] + rays.dir[c] * d;
      if (sp.x > 0.015 && sp.x < 0.985 && sp.y > 0.015 && sp.y < 0.985 && sp.z > 0.0 && sp.z < 1.0)
      {
        const float2 uv = saturate((sp.xy * window[c].xy + window[c].zw) * textureScale[c].xy);
        const float smDepth = SampleCascadeDepth(c, uv);
        const float bias = (c == 0) ? 0.0005 : ((c == 1) ? 0.0009 : 0.0014);
        vis = (smDepth >= 0.9999 || sp.z <= smDepth + bias) ? 1.0 : 0.0;
        found = true;
      }
    }
  }
  return vis;
}

float4 main(float4 pos : SV_Position, float4 tc0 : TEXCOORD0) : SV_Target0
{
  // Sample full-res depth at exact 2x2 pixel center corresponding to this half-res pixel
  const float rawDepth = sSceneDepth.SampleLevel(__smpsSceneDepth, tc0.xy, 0).x;
  const float viewZ_neg = vP2V.y / (rawDepth + vP2V.x);
  const float viewDist = max(-viewZ_neg, 0.0);

  if (volParams.x < 0.5)
    return float4(1.0, 0.0, viewDist, 1.0);

  // World-space ray per 1 cm of view Z (exact match to 0xF6D20502 vertex/pixel math)
  const float3 camPos = mV2W[3].xyz;
  const float3 rayPerZ = tc0.z * mV2W[0].xyz + tc0.w * mV2W[1].xyz - mV2W[2].xyz;
  const float rayLenPerZ = max(length(rayPerZ), 1.0);

  float startDist, t0, t1;
  GetSmoothRampBounds(fog.x, fog.y, startDist, t0, t1);
  const bool hasSmoothRamp = (t1 > t0 + 1e-3);

  // March up to 48 m on a FIXED camera-space slice grid (independent of per-pixel viewDist!) with early exit at marchEnd:
  // eliminates depth-coupled banding/striations when wall depth varies smoothly behind window light shafts.
  static const float kMaxMarchDist = 4800.0;
  static const int kSteps = 32;
  const float marchEnd = min(viewDist, kMaxMarchDist);

  if (marchEnd < 20.0)
    return float4(1.0, 0.0, viewDist, 1.0);

  const float jitter = VolIGN(pos.xy);
  const float invSteps = 1.0 / float(kSteps);

  float litFogSum = 0.0;
  float totFogSum = 0.0;
  float beamLitSum = 0.0;
  float beamTotSum = 0.0;
  float prevD = 0.0;

  // Compute scene mean extinction rate per cm so volumetric beam attenuation tracks room haze
  const float extRate = clamp(fog.x * length(Scat[0].xyz) * 0.40, 0.0, 0.00045);
  const float negExtLog2 = -(extRate + 0.00028) * 1.44269504;

  const CascadeRays rays = GetCascadeRays(camPos, rayPerZ);

  [loop] for (int i = 0; i < kSteps; i++)
  {
    const float f1 = float(i + 1) * invSteps;
    const float sliceEnd = kMaxMarchDist * (0.28 * f1 + 0.72 * f1 * f1);
    const float nextD = min(sliceEnd, marchEnd);
    const float dt = nextD - prevD;
    const float d = prevD + dt * jitter;
    prevD = nextD;

    // 1) Base atmospheric fog density along ray (matches SmoothFogEffectiveDist exactly)
    const float rho = hasSmoothRamp ? smoothstep(t0, t1, d) : 1.0;
    const float wFog = rho * dt;

    // 2) Volumetric sunbeam air-dust integration (gently ramps in from 1.6 m so Hinako close-ups stay crystal clear)
    const float beamNear = smoothstep(160.0, 480.0, d);
    const float beamTrans = exp2(d * negExtLog2); // Soft attenuation across ~35 m
    const float wBeam = beamNear * beamTrans * dt * rayLenPerZ;

    // Steps close to the camera count for neither of the two
    [branch] if (wFog > 0.0 || wBeam > 0.0)
    {
      const float lit = SampleShadowVisibility(rays, d);
      litFogSum += lit * wFog;
      totFogSum += wFog;
      beamLitSum += lit * wBeam;
      beamTotSum += wBeam;
    }
    if (nextD >= marchEnd - 1e-3) break;
  }

  // Analytically fold remaining path beyond kMaxMarchDist (open distant sky/mountains -> sunlit)
  const float effTotal = SmoothFogEffectiveDist(viewDist, fog.x, fog.y);
  const float effMarch = SmoothFogEffectiveDist(marchEnd, fog.x, fog.y);
  const float remDist = max(effTotal - effMarch, 0.0);

  float sunVis = 1.0;
  if (totFogSum + remDist > 1.0)
    sunVis = saturate((litFogSum + remDist) / (totFogSum + remDist));
  else if (beamTotSum > 1.0)
    sunVis = saturate(beamLitSum / beamTotSum);

  // Normalized sunlit air-beam depth (0 = fully shadowed corridor/wall, ~0.25-0.65 = sunlit window shaft).
  // A shaft is only visible next to shadowed air: where the whole ray is lit (open air) it would be an even veil over the picture
  const float beamLit = saturate(beamLitSum / max(beamTotSum, 1e-4));
  const float shaftAmount = saturate(beamLitSum / 2200.0) * (4.0 * beamLit * (1.0 - beamLit));

  return float4(sunVis, shaftAmount, viewDist, 1.0);
}

#else

// =============================================================================
// PASS 2 (0xF6D20502) & PASS 3 (0xFCBACB51): Full-Res Volumetric Fog Apply
// =============================================================================
Texture2D<float4> sVolFog : register(t2);

float ComputeHeightFogFactor(float3 worldPos, float viewDist, int fogType, float4 fogColor, float4 fogParam, int flucBase)
{
  const float alpha = saturate(fogColor.w);
  if (alpha <= 0.0001 || fogType < 0 || fogType > 2) return 0.0;
  // Guard against game's unused inf/nan hFogParam.xy slots (e.g. rooftop heightfog2)
  if (!isfinite(fogParam.x) || !isfinite(fogParam.y) || !isfinite(fogParam.z) || !isfinite(fogParam.w)) return 0.0;
  const float distFactor = saturate(viewDist * fogParam.z + fogParam.w);
  if (distFactor <= 0.0001) return 0.0;

  float wave = 0.0;
  [unroll] for (int i = 0; i < 20; i += 5)
  {
    const float ax = (worldPos.x * hFogFlucPrms[flucBase + i + 1] + hFogFlucPrms[flucBase + i + 2]) * 6.283185;
    const float az = (worldPos.z * hFogFlucPrms[flucBase + i + 3] + hFogFlucPrms[flucBase + i + 4]) * 6.283185;
    wave += (cos(ax) + cos(az)) * hFogFlucPrms[flucBase + i];
  }
  float h = saturate((wave + worldPos.y) * fogParam.x + fogParam.y);
  if (fogType == 1)
    h = 1.0 - exp2(h * -1.442695);
  else if (fogType == 2)
    h = 1.0 - exp2(h * h * -1.442695);
  return h * alpha * distFactor;
}

// Depth-aware 2x2 bilateral upsample of half-res filtered volumetric fog
float2 SampleVolumetricBilateral(float2 screenPos, float viewDist)
{
  const float2 halfCoord = screenPos * 0.5 - 0.5;
  const int2 base = int2(floor(halfCoord));
  const float2 f = saturate(halfCoord - float2(base));
  const int2 maxP = int2(halfSizeAndInv.xy) - 1;
  const bool sky0 = (viewDist > 40000.0);
  const float invZSigmaLog2 = -1.44269504 / max(viewDist * 0.05, 8.0);

  float2 sum = 0.0;
  float wSum = 0.0;
  float2 nearest = float2(1.0, 0.0);
  float bestDz = 1e30;

  [unroll] for (int i = 0; i < 4; i++)
  {
    const int2 o = int2(i & 1, i >> 1);
    const int2 sp = clamp(base + o, int2(0, 0), maxP);
    const float4 v = sVolFog.Load(int3(sp, 0));
    const float dz = abs(v.z - viewDist);
    if (dz < bestDz) { bestDz = dz; nearest = v.xy; }
    const bool skyS = (v.z > 40000.0);
    const float wBilin = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
    const float wDepth = (skyS != sky0) ? 0.0 : (sky0 ? 1.0 : exp2(dz * invZSigmaLog2));
    const float w = wBilin * wDepth;
    sum += v.xy * w;
    wSum += w;
  }
  return (wSum > 0.01) ? (sum / wSum) : nearest;
}

float4 main(float4 pos : SV_Position, float4 tc0 : TEXCOORD0) : SV_Target0
{
  const float rawDepth = sSceneDepth.Sample(__smpsSceneDepth, tc0.xy).x;
  const float viewZ_neg = vP2V.y / (rawDepth + vP2V.x);
  const float viewDist = max(-viewZ_neg, 0.0);

  const float3 viewPos = float3(viewDist * tc0.z, viewDist * tc0.w, viewZ_neg);
  const float3 worldPos = viewPos.x * mV2W[0].xyz + viewPos.y * mV2W[1].xyz + viewPos.z * mV2W[2].xyz + mV2W[3].xyz;
  const float3 viewDir = normalize(vEye.xyz - worldPos);

  float3 col = sSceneColor.Sample(__smpsSceneColor, tc0.xy).rgb;

  // C2-smooth atmospheric fog distance (eliminates the sharp 9 m / 5 m horizontal kink!)
  const float fogDist = SmoothFogDist(viewDist, fog.x, fog.y);

  // Sample shadow-marched volumetric visibility + sunbeam air-dust integration
  float sunVis = 1.0;
  float shaftAmount = 0.0;
  if (volParams.x > 0.5)
  {
    const float2 vol = SampleVolumetricBilateral(pos.xy, viewDist);
    sunVis = saturate(vol.x);
    shaftAmount = saturate(vol.y);
  }

  // Exact vanilla Rayleigh + Mie atmospheric scattering, physically split by shadow visibility
  const float cosTheta = dot(viewDir, litDir.xyz);
  const float3 ext = saturate(exp2(fogDist * Scat[0].xyz));
  const float phaseDenom = max(Scat[2].w * cosTheta + Scat[3].w, 0.0001);
  const float invSqrtPhase = rsqrt(phaseDenom);
  const float miePhase = invSqrtPhase * invSqrtPhase * invSqrtPhase;
  const float rayleighPhase = cosTheta * cosTheta + 1.0;

  const float3 rayleighTerm = Scat[2].xyz * rayleighPhase;
  const float3 mieTerm = Scat[3].xyz * miePhase;
  const float3 baseTerm = Scat[1].xyz;

  // Shadowed air keeps soft ambient sky/room haze; sunlit air has exactly the fog that the artists set
  const float shadowC = (volParams.x > 0.5) ? saturate(volParams.z) : 0.0;
  const float rayMod = lerp(1.0, lerp(0.64, 1.0, sunVis), shadowC);
  const float mieMod = lerp(1.0, lerp(0.18, 1.0, sunVis), shadowC);
  const float3 inscatter = max(rayleighTerm * rayMod + mieTerm * mieMod + baseTerm, 0.0);

  // Subtle 3D volumetric sunbeam shafts (scales automatically with each scene's own haze density & palette!)
  float3 shaftAdd = 0.0;
  if (volParams.x > 0.5 && volParams.y > 0.001 && shaftAmount > 0.001)
  {
    // Balanced Tyndall phase: visible both for side-viewed corridor window shafts and forward-viewed outdoor god-rays
    const float g = 0.55;
    const float hgDenom = max(1.0 + g * g - 2.0 * g * cosTheta, 0.05);
    const float hgNorm = (1.0 - g * g) / (hgDenom * sqrt(hgDenom)); // ~0.46 at 90 deg, ~3.4 looking into sun
    const float beamPhase = lerp(0.45, min(hgNorm, 2.2), 0.55);

    // Automatically track the scene's own atmospheric density (high in sunlit school hallways, subtle outdoors)
    const float sceneHaze = saturate(fog.x * length(Scat[0].xyz) * 4200.0);
    // Warm sunlit palette derived directly from the scene's Rayleigh + Mie scattering colors
    float3 beamTint = Scat[2].xyz * 0.50 + Scat[3].xyz * 0.90 + Scat[1].xyz * 0.25;
    const float tintMax = max(beamTint.r, max(beamTint.g, beamTint.b));
    if (tintMax > 1.2) beamTint *= (1.2 / tintMax);

    // Keep additive shafts crisp and atmospheric without washing out highlights or crushing contrast
    const float skyScale = (VOL_PASS == 3) ? 0.30 : 1.0;
    const float shaftIntensity = shaftAmount * beamPhase * (0.20 + 0.80 * sceneHaze) * 0.125 * volParams.y * skyScale;
    shaftAdd = min(beamTint * shaftIntensity, float3(0.18, 0.18, 0.18));
  }

  // Exact 3-layer height fog (Common mist, low ground fog)
  const float f0 = ComputeHeightFogFactor(worldPos, viewDist, hFogType[0], cHFog[0], hFogParam[0], 0);
  const float f1 = ComputeHeightFogFactor(worldPos, viewDist, hFogType[1], cHFog[1], hFogParam[1], 20);
  const float f2 = ComputeHeightFogFactor(worldPos, viewDist, hFogType[2], cHFog[2], hFogParam[2], 40);

#if VOL_PASS == 3
  // 0xFCBACB51 sky height-fog variant: height fog layers themselves are scattered
  col = lerp(col, lerp(inscatter, cHFog[0].xyz, ext), f0);
  col = lerp(col, lerp(inscatter, cHFog[1].xyz, ext), f1);
  col = lerp(col, lerp(inscatter, cHFog[2].xyz, ext), f2);
  col += shaftAdd;
#else
  // 0xF6D20502 standard scene variant: 3-layer height fog followed by atmospheric scattering + volumetric shafts
  col = lerp(col, cHFog[0].xyz, f0);
  col = lerp(col, cHFog[1].xyz, f1);
  col = lerp(col, cHFog[2].xyz, f2);
  col = lerp(inscatter, col, ext) + shaftAdd;
#endif

  return float4(max(col, 0.0), 1.0);
}

#endif
#endif
