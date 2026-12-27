// Draws right after the game's shadow mask pass (0x2E6CAA73, package "wid"), over its alpha only: the ambient light in rgb stays the game's. See "shadows.h".
//  - The filter follows the receiver's surface, so nothing shades itself in stripes or triangles.
//  - On the scene, the constant that the casters add is taken back out: shadows start at the soles.
//  - The cascades blend into each other, and have the same softness in world units where their resolution allows it.
//  - Distance blur: shadows get softer with the distance to what casts them.
//  - What lies right in front of the camera has its own map with smaller texels, see "ShadowWindow::Enlarge".
// Lengths are world units (a character is about 155 high) unless the name says texels. Measurements are in "prototypes/shadows/NOTES.md".

// Filter
static const float kRadiusSkin = 2.2;        // Filter radius on skin (soft, Mel Kishida watercolour self-shadows)
static const float kRadiusCloth = 1.45;      // On cloth and hair (smooth, avoiding blocky texel steps)
static const float kRadiusScene = 1.1;       // On everything else without distance blur. Same spread as the game's filter in the first cascade
static const float kMinRadiusTexels = 2.5;    // Below this the shadow map's own steps show in Cascade 0
static const float kMinRadiusFarTexels = 1.85; // Keep distant 4K cascades smoothly filtered without doubling penumbra across C0->C1
static const float kMinRadiusCharTexels = 3.0; // Smoother penumbra on close-up character self-shadows
static const float kMaxRadiusTexels = 7.5;    // Widest filter for fixed non-PCSS mode
static const float kExactGridMaxTexels = 3.5; // Above 3.5 texels (>4x4 gathers), switch to smoother IGN-rotated Vogel disk (cuts 64 gathers -> 16!)
static const float kRadiusGrazing = 1.8;      // At least this much on surfaces of the scene that the light only grazes, like the sides of trunks: there, one texel covers so much of the surface that it shows as a step
// Distance blur
static const float kContactRadius = 0.3;      // Radius at distance 0 on scene, in practice limited by kMinRadiusTexels
static const float kContactSkin = 1.65;       // Near self-shadow floor on skin (soft Kishida watercolour face/neck shadows)
static const float kContactCloth = 1.15;      // Near self-shadow floor on cloth/hair (crisp creases, softens smoothly for distant trees/windows)
static const float kLightSize = 0.005;        // Radius gained per unit of distance to the caster: 2.0 at 150 units, today's softness
static const float kMaxRadius = 3.4;          // Cap, also the radius of the blocker search (smooth distant tree/window penumbra)
static const int kCoarseSearchGathers = 3;    // Stage 1: 3 x 3 coarse probe (9 gathers = 36 texels) for early sunlit/shadowed reject
static const int kRefineSceneGathers = 3;     // Stage 2 (scene penumbra edges): +3 x 3 interleaved gathers (18 total = 72 texels)
static const int kRefineCharGathers = 2;      // Stage 2 (character penumbra edges): +2 x 2 inner ring gathers (13 total = 52 texels)
static const int kFilterGathers = 8;          // At most 8 x 8
// Bias
static const float kNormalOffsetTexels = 1.0; // Multiplied by the sine of the light angle, capped tightly in world units across cascades
static const float kMaxNormalOffsetScene = 0.15; // Tight world cap eliminates shadow position jump across nearWindow -> Cascade 0 -> Cascade 1
static const float kMaxNormalOffsetChar = 0.14;  // Tighter world-space offset on characters for clean self-shadows
static const float kDepthEpsilon = 0.1;
static const float kMaxSlope = 4.0;           // Tangent of the steepest receiver that still gets the full plane bias. On characters, whose normals are smoother than their triangles
static const float kMaxSlopeScene = 7.0;      // The evening sun stands 10 degrees high: 5.7 on every floor. With less than the full bias there, each row of texels leaves a step. With 10 and more, the rounding errors of the normal hatch the sides of trunks
// Cascades
static const float kBlendBandNear = 0.20;     // Wide smooth feather across Cascade 0 -> 1 split so long hallway floor shadows never seam
static const float kBlendBandFar = 0.22;      // Smooth transition across far cascade splits (1 -> 2, 2 -> 3)
static const float kNearBorder = 448.0;       // Wide texel feather over which zoomed nearWindow blends seamlessly into Cascade 0 (~40-80 cm instead of a hard 11 cm seam)

cbuffer _Globals : register(b0)
{
  float4 ambLit;
  row_major float4x4 mW2S[4];
  float4 vSMOf[4];   // zw is half a texel and moves the game's lookup by one whole texel. Not used here: "shift" below has the real position
  float4 vS2VZ;
  float4 vSMDF;
  float4 scSMD[4];
  float4 scSM2D[4];
  float4 sdplane;
  row_major float4x4 mTrsW2LPV[4];
  row_major float4x4 mTrsW2LPVSR[4];
  int nLPV3DDepth;
  float fDiffuseScale;
  float fNormalDir;
  int nNumCascadeLevels;
  float4 fSHBlendRegion;
  float3 vAmdLerpParam;
  float4 vAmbParam;
  float4 vAmbDifScl;
  row_major float4x4 mV2W;
  row_major float4x4 mP2W;
}

// The constants that each shadow map was drawn with. "sbias" is in the first register, or in the second in one of the shaders. Its y is the constant that they add to the depth
cbuffer Caster0 : register(b2) { float4 caster0[2]; }
cbuffer Caster1 : register(b3) { float4 caster1[2]; }
cbuffer Caster2 : register(b4) { float4 caster2[2]; }
cbuffer Caster3 : register(b5) { float4 caster3[2]; }
cbuffer ShadowSettings : register(b6)
{
  float4 window[4];    // Where each map lies in its texture, in texels: size, then left and top
  float4 mapSize;      // Texels of each map. Ours lie next to others in a larger texture
  int4 biasRegister;
  float distanceBlur;  // 0 = same width everywhere
  float softness;      // Factor for every radius
  float2 jitter;       // Full-resolution DLAA viewport jitter in pixels (0 when DLAA is off)
  float4 nearWindow;   // Of the enlarged part. Size 0 if there is none
  float4 textureScale[4]; // xy = 1 / size of each whole texture
  float4 nearTexture;  // The same for the enlarged part, then where it starts
}

SamplerState __smpsShadow : register(s0);
Texture2D<float4> sShadow : register(t0);
Texture2D<float4> sShadow2 : register(t1);
Texture2D<float4> sShadow3 : register(t2);
Texture2D<float4> sShadow4 : register(t3);
Texture2D<float4> sDepth : register(t5);
Texture2D<float4> sGBuf0 : register(t6);       // GBuffer 2: normal + gloss
Texture2D<uint2> sStencil : register(t9);      // Stencil of the depth buffer: scene 1, characters 2, their skin 66
Texture2D<float4> sShadowNear : register(t10);

static const uint SCENE = 0, CLOTH = 1, SKIN = 2;

bool IsCharacter(uint stencil) { return (stencil & 2) != 0; }

float CasterConstant(int cascade)
{
  switch (cascade)
  {
    case 0: return caster0[biasRegister.x].y;
    case 1: return caster1[biasRegister.y].y;
    case 2: return caster2[biasRegister.z].y;
    default: return caster3[biasRegister.w].y;
  }
}

struct Receiver
{
  float3 position;
  float3 normal;      // Geometric on the scene (its GBuffer normal carries the normal map), GBuffer normal on characters
  float3 gbufNormal;  // Raw GBuffer normal used by ds-cll for N.L (lets strictly back-facing scene pixels early-out!)
  uint material;
};

float4 GatherCascade(int cascade, bool enlarged, float2 position) // In texels
{
  const float2 inside = clamp(position, 1.0, mapSize[cascade] - 1.0);
  [branch] if (enlarged) return sShadowNear.GatherRed(__smpsShadow, (inside + nearTexture.zw) * nearTexture.xy);
  const float2 uv = inside * textureScale[cascade].xy;
  [branch] switch (cascade)
  {
    case 0: return sShadow.GatherRed(__smpsShadow, uv);
    case 1: return sShadow2.GatherRed(__smpsShadow, uv);
    case 2: return sShadow3.GatherRed(__smpsShadow, uv);
    default: return sShadow4.GatherRed(__smpsShadow, uv);
  }
}

// Gather returns the texels (0,1) (1,1) (1,0) (0,0)
static const float4 kGatherX = float4(0, 1, 1, 0);
static const float4 kGatherY = float4(1, 1, 0, 0);

float4 Falloff(float4 x)
{
  const float4 s = saturate(1.0 - x * x);
  return s * s * (3.0 - 2.0 * s);
}

static const float kMaxSearchTexels = 28.0; // Prevents coarse tap gaps on ultra-fine indoor shadow maps (e.g. bathroom 0.055 texel)
static const int kWideVogelSceneTaps = 16;  // 16 gathers = 64 texels on rotated Vogel disk (zero banding + 4x faster than 8x8 grid)
static const int kWideVogelCharTaps  = 20;  // 20 gathers = 80 texels for silky close-up character self-shadows

float ShadowIGN(float2 p)
{
  return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

// Share of the light that is blocked (0 to 1). "inside" is the distance to the border of the map in texels
float CascadeShadow(int cascade, bool enlarged, Receiver receiver, float2 screenPixel, out float inside)
{
  const float4x4 m = mW2S[cascade];
  float3 axisU = m._11_21_31, axisV = m._12_22_32, axisZ = m._13_23_33;
  const float scaleU = length(axisU), scaleV = length(axisV), scaleZ = length(axisZ); // Shadow space per world unit
  const float4 area = enlarged ? nearWindow : window[cascade];
  if (scaleU <= 1e-8 || scaleV <= 1e-8 || scaleZ <= 1e-8 || area.x <= 0.0 || area.y <= 0.0)
  {
    inside = -1.0;
    return 0.0;
  }
  axisU /= scaleU; axisV /= scaleV; axisZ /= scaleZ;
  const float2 texel = 1.0 / (float2(scaleU, scaleV) * area.xy);                       // World units per texel

  const bool scene = receiver.material == SCENE;
  const float nl = -dot(receiver.normal, axisZ);
  // Strictly back-facing scene surfaces (both geometric and normal-mapped GBuffer normals face away from the sun)
  // have saturate(N.L) == 0 in ds-cll, so shadow mask alpha is multiplied by 0: skip all 20-35 shadow gathers!
  if (scene && nl < -0.10 && -dot(receiver.gbufNormal, axisZ) <= -0.02)
  {
    inside = 1000.0;
    return 1.0;
  }
  const float grazing = scene ? smoothstep(-0.4, -0.2, nl) * (1.0 - smoothstep(0.05, 0.15, nl)) : 0.0; // Floors stay above that: 0.17 in the lowest sun
  const float baseMinTex = scene ? (cascade > 0 ? kMinRadiusFarTexels : kMinRadiusTexels) : kMinRadiusCharTexels;
  const float2 minRadius = max(baseMinTex, min(kRadiusGrazing * grazing * softness / texel, kMaxRadiusTexels));
  float worldRadius = scene ? kRadiusScene : (receiver.material == SKIN ? kRadiusSkin : kRadiusCloth);
  float2 radius = clamp(worldRadius * softness / texel, minRadius, kMaxRadiusTexels);

  const float sine = sqrt(saturate(1.0 - nl * nl));
  // Cap world-space normal offset consistently across cascades so coarse distant cascades don't displace shadows
  // relative to Cascade 0 (receiver-plane gradient bias already handles texel footprint depth variation)
  const float normalOffset = min(kNormalOffsetTexels * max(texel.x, texel.y), scene ? kMaxNormalOffsetScene : kMaxNormalOffsetChar);
  const float3 position = receiver.position + receiver.normal * (normalOffset * sine);
  float3 shadowPos = mul(float4(position, 1.0), m).xyz;
  const float2 center = shadowPos.xy * area.xy + area.zw;
  const float2 border = enlarged ? min(center, mapSize.x - center) : min(shadowPos.xy, 1.0 - shadowPos.xy) * area.xy;
  inside = min(border.x, border.y);

  // The casters wrote depth + constant. On the scene take the constant back out, so shadows reach the soles.
  // On characters it stays: the ramp multiplies (half N.L) by this mask, and the constant is what keeps hair and hands from blackening faces.
  float depth = max(shadowPos.z, 0.0) + (scene ? CasterConstant(cascade) : 0.0) - kDepthEpsilon * scaleZ;

  // Depth of the receiver's own plane per texel: no self-shadowing however wide the filter is
  const float slopeScale = rcp(max(nl, 0.05));
  const float limit = min(1.0, (scene ? kMaxSlopeScene : kMaxSlope) / max(sine * slopeScale, 1e-6)) * saturate(1.0 + nl * 4.0);
  const float2 gradient = float2(dot(receiver.normal, axisU), dot(receiver.normal, axisV)) * slopeScale * limit * texel * scaleZ;

  float result = -1.0; // Decided by the search: 0 or 1
  const float ign = ShadowIGN(screenPixel);
  // Distant Cascades 2 & 3 (>20-100m away) skip expensive 2-stage PCSS blocker search and use clean fixed-radius rotated Vogel PCF!
  [branch] if (distanceBlur > 0.0 && cascade < 2)
  {
    const float2 search = min(max(kMaxRadius * softness / texel, 2.0), kMaxSearchTexels);
    float blockers = 0.0, distances = 0.0, total = 0.0;
    // Stage 1: Fast 3x3 coarse probe (9 gathers = 36 texels covering the full search box)
    [loop] for (int sy = 0; sy < kCoarseSearchGathers; sy++)
    [loop] for (int sx = 0; sx < kCoarseSearchGathers; sx++)
    {
      const float2 jitterCell = float2(frac(ign + (sx * 0.61803399 + sy * 0.32471796)) - 0.5, frac(ign * 1.37 + (sx * 0.32471796 + sy * 0.75487767)) - 0.5) * 0.55;
      const float2 offset = ((float2(sx, sy) + 0.5 + jitterCell) / float(kCoarseSearchGathers) * 2.0 - 1.0) * search;
      const float2 corner = floor(center + offset - 0.5);
      const float2 f = center + offset - 0.5 - corner;
      const float2 w0 = saturate(1.0 - (offset / search) * (offset / search));
      const float4 w = w0.x * w0.y * (kGatherX * f.x + (1.0 - kGatherX) * (1.0 - f.x)) * (kGatherY * f.y + (1.0 - kGatherY) * (1.0 - f.y));
      const float4 plane = depth + gradient.x * (corner.x + kGatherX + 0.5 - center.x) + gradient.y * (corner.y + kGatherY + 0.5 - center.y);
      // 1.0 is an empty texel: never a blocker, also for receivers beyond the far plane
      const float4 gap = min(plane, 1.0) - GatherCascade(cascade, enlarged, corner + 1.0);
      const float4 hit = w * (gap > 0.0);
      blockers += dot(hit, 1.0); distances += dot(hit, gap); total += dot(w, 1.0);
    }
    if (blockers <= 0.0) result = 0.0;
    else if (blockers >= total * 0.99999) result = 1.0;

    // Thin-caster hardening: before accepting an all-lit or all-shadowed early-out, verify with an unjittered
    // 2x2 gather block (4x4 texel footprint centered on receiver, ~kMinRadiusTexels). Only accept early-out
    // if all 16 center texels agree 100% with the 3x3 coarse probe; otherwise fall through to Stage 2.
    float centerBlocked = 0.0, centerDistances = 0.0;
    [branch] if (result >= 0.0)
    {
      const float2 baseCorner = floor(center - 1.5);
      [unroll] for (int cy = 0; cy < 2; cy++)
      [unroll] for (int cx = 0; cx < 2; cx++)
      {
        const float2 corner = baseCorner + 2.0 * float2(cx, cy);
        const float4 plane = depth + gradient.x * (corner.x + kGatherX + 0.5 - center.x) + gradient.y * (corner.y + kGatherY + 0.5 - center.y);
        const float4 gap = min(plane, 1.0) - GatherCascade(cascade, enlarged, corner + 1.0);
        const float4 hit = float4(gap > 0.0);
        centerBlocked += dot(hit, 1.0);
        centerDistances += dot(hit, gap);
      }
      if ((result == 0.0 && centerBlocked > 0.0) || (result == 1.0 && centerBlocked < 16.0))
        result = -1.0;
    }

    // Stage 2: Refined interleaved blocker search ONLY for penumbra edge pixels
    [branch] if (result < 0.0)
    {
      const int refineCount = scene ? kRefineSceneGathers : kRefineCharGathers;
      const float refineOffset = scene ? 0.5 : 1.0;
      const float refineScale = scene ? (1.0 / float(kRefineSceneGathers)) : (1.0 / float(kCoarseSearchGathers));
      [loop] for (int ry = 0; ry < refineCount; ry++)
      [loop] for (int rx = 0; rx < refineCount; rx++)
      {
        const float2 jitterCell = float2(frac(ign + ((rx + kCoarseSearchGathers) * 0.61803399 + (ry + kCoarseSearchGathers) * 0.32471796)) - 0.5, frac(ign * 1.37 + ((rx + kCoarseSearchGathers) * 0.32471796 + (ry + kCoarseSearchGathers) * 0.75487767)) - 0.5) * 0.55;
        const float2 offset = ((float2(rx, ry) + refineOffset + jitterCell) * refineScale * 2.0 - 1.0) * search;
        const float2 corner = floor(center + offset - 0.5);
        const float2 f = center + offset - 0.5 - corner;
        const float2 w0 = saturate(1.0 - (offset / search) * (offset / search));
        const float4 w = w0.x * w0.y * (kGatherX * f.x + (1.0 - kGatherX) * (1.0 - f.x)) * (kGatherY * f.y + (1.0 - kGatherY) * (1.0 - f.y));
        const float4 plane = depth + gradient.x * (corner.x + kGatherX + 0.5 - center.x) + gradient.y * (corner.y + kGatherY + 0.5 - center.y);
        // 1.0 is an empty texel: never a blocker, also for receivers beyond the far plane
        const float4 gap = min(plane, 1.0) - GatherCascade(cascade, enlarged, corner + 1.0);
        const float4 hit = w * (gap > 0.0);
        blockers += dot(hit, 1.0); distances += dot(hit, gap); total += dot(w, 1.0);
      }
      // Fall back to center-block blocker distance only if a thin caster was caught solely by the 2x2 center check
      const float avgDist = (blockers > 0.0)
        ? (distances / (blockers * scaleZ))
        : (centerBlocked > 0.0 ? (centerDistances / (centerBlocked * scaleZ)) : 0.0);
      if (scene)
        worldRadius = min(kContactRadius + kLightSize * avgDist, kMaxRadius);
      else
      {
        // On characters: keep near self-shadows (hair/collar/chin) clean at kContactSkin/Cloth,
        // while distant blockers (trees, window blinds, roof beams) soften smoothly just like the environment!
        const float baseChar = receiver.material == SKIN ? kContactSkin : kContactCloth;
        worldRadius = clamp(max(baseChar, kContactRadius + kLightSize * max(avgDist - 12.0, 0.0)), baseChar, kMaxRadius);
      }
      radius = min(max(worldRadius * softness / texel, minRadius), kMaxSearchTexels);
    }
  }

  [branch] if (result < 0.0)
  {
    float blocked = 0.0, weight = 0.0;
    const bool exact = (cascade < 2) && (max(radius.x, radius.y) <= kExactGridMaxTexels);
    if (exact) // Every texel under tight contact filters (<= 4x4 gathers)
    {
      const float2 first = floor(center - radius);
      const int2 count = int2(ceil((floor(center + radius) - first + 1.0) * 0.5));
      [loop] for (int y = 0; y < count.y; y++)
      [loop] for (int x = 0; x < count.x; x++)
      {
        const float2 corner = first + 2.0 * float2(x, y);
        const float4 w = Falloff((corner.x + kGatherX + 0.5 - center.x) / radius.x) * Falloff((corner.y + kGatherY + 0.5 - center.y) / radius.y);
        const float4 plane = depth + gradient.x * (corner.x + kGatherX + 0.5 - center.x) + gradient.y * (corner.y + kGatherY + 0.5 - center.y);
        blocked += dot(w, GatherCascade(cascade, enlarged, corner + 1.0) < min(plane, 1.0));
        weight += dot(w, 1.0);
      }
    }
    else // Wide penumbra & distant cascades: IGN-rotated Vogel spiral disk (zero grid banding + 4x fewer gathers!)
    {
      const int vogelTaps = (cascade >= 3) ? 9 : ((cascade == 2) ? 12 : (scene ? kWideVogelSceneTaps : kWideVogelCharTaps));
      const float invVogelTaps = rcp(float(vogelTaps));
      const float angle0 = ign * 6.2831853;
      [loop] for (int i = 0; i < vogelTaps; i++)
      {
        const float r = sqrt((float(i) + 0.5) * invVogelTaps);
        const float theta = float(i) * 2.39996323 + angle0;
        float s, c;
        sincos(theta, s, c);
        const float2 offset = float2(c, s) * (r * radius);
        const float2 corner = floor(center + offset - 0.5);
        const float2 f = center + offset - 0.5 - corner;
        const float wRadial = saturate(1.0 - r * r);
        const float wSmooth = wRadial * wRadial * (3.0 - 2.0 * wRadial);
        const float4 w = wSmooth * (kGatherX * f.x + (1.0 - kGatherX) * (1.0 - f.x)) * (kGatherY * f.y + (1.0 - kGatherY) * (1.0 - f.y));
        const float4 plane = depth + gradient.x * (corner.x + kGatherX + 0.5 - center.x) + gradient.y * (corner.y + kGatherY + 0.5 - center.y);
        blocked += dot(w, GatherCascade(cascade, enlarged, corner + 1.0) < min(plane, 1.0));
        weight += dot(w, 1.0);
      }
    }
    result = blocked / max(weight, 1e-6);
  }
  return result;
}

// Normal of the triangle under the pixel, from the neighbour closest in depth on each axis.
// Uses raw depth differences, which are exact. Subtracting two reconstructed positions is too noisy far away.
// Neighbours on a character don't count: right next to a shoe they can be closer in depth than the floor's own, and the wrong normal shades the pixel
float3 GeometricNormal(int2 pixel, float depth, float3 position, float2 size, float3 gbufferNormal)
{
  static const int2 offsets[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
  float neighbour[4], gap[4];
  [unroll] for (int i = 0; i < 4; i++)
  {
    const int2 p = pixel + offsets[i];
    const bool valid = all(p >= 0) && all(p < int2(size)) && !IsCharacter(sStencil.Load(int3(p, 0)).g);
    neighbour[i] = sDepth.Load(int3(p, 0)).x;
    gap[i] = valid ? abs(depth - neighbour[i]) : 2.0;
  }
  const float l = neighbour[0], r = neighbour[1], t = neighbour[2], b = neighbour[3];
  const bool useL = gap[0] < gap[1], useT = gap[2] < gap[3];
  if (min(gap[0], gap[1]) > 1.0 || min(gap[2], gap[3]) > 1.0) return gbufferNormal;
  const float slopeX = (useL ? depth - l : r - depth) * size.x * 0.5;  // Depth per unit of clip space
  const float slopeY = (useT ? t - depth : depth - b) * size.y * 0.5;  // Clip space y points up
  // Derivatives of the world position along clip space x and y, without their common scale
  const float4 x = mP2W[0] + mP2W[2] * slopeX, y = mP2W[1] + mP2W[2] * slopeY;
  float3 n = cross(normalize(x.xyz - position * x.w), normalize(y.xyz - position * y.w));
  const float len = length(n);
  if (!(len > 1e-6)) return gbufferNormal;
  n /= len;
  // Same side as the one that gets lit: thin surfaces like the fences on the roof are lit from behind too, and would shade themselves otherwise
  return dot(n, gbufferNormal) >= 0.0 ? n : -n;
}

// Between the meshes of a character (hair, skin, clothes) the floor far behind can show through gaps of one pixel, which turn into black dots when it lies in shadow.
// Such a pixel gets the shade of the character next to it
int2 SkipGap(int2 pixel, int2 size, out uint stencil)
{
  stencil = sStencil.Load(int3(pixel, 0)).g;
  if (IsCharacter(stencil)) return pixel;
  static const int2 steps[2] = { int2(1, 0), int2(0, 1) };
  [unroll] for (int i = 0; i < 2; i++)
  {
    const int2 a = pixel - steps[i], b = pixel + steps[i];
    if (all(a >= 0) && all(b < size))
    {
      const uint sa = sStencil.Load(int3(a, 0)).g;
      if (IsCharacter(sa) && IsCharacter(sStencil.Load(int3(b, 0)).g))
      {
        stencil = sa;
        return a;
      }
    }
  }
  return pixel;
}

float ShadowAmount(int2 pixel, uint stencil, float depth, float3 position, float3 gbufferNormal, float2 size)
{
  Receiver receiver;
  receiver.position = position;
  receiver.material = !IsCharacter(stencil) ? SCENE : ((stencil & 64) != 0 ? SKIN : CLOTH);
  receiver.normal = gbufferNormal;
  receiver.gbufNormal = gbufferNormal;
  if (receiver.material == SCENE) receiver.normal = GeometricNormal(pixel, depth, position, size, gbufferNormal);

  // Same cascade choice as the game: distance along the view axis past the first split
  const float4 inFirst = mul(float4(position, 1.0), mW2S[0]);
  const float past = dot(vS2VZ, inFirst);
  int cascade = 0; float split = 0.0;
  if (past > 0.0) { cascade = 1; split = vSMDF.x; }
  if (past > vSMDF.x) { cascade = 2; split = vSMDF.y; }
  if (past > vSMDF.y) cascade = 3;

  float inside;
  float shadow = 0.0, close = 0.0;
  [branch] if (cascade == 0 && nearWindow.x > 0.0)
  {
    const float2 center = inFirst.xy * nearWindow.xy + nearWindow.zw, border = min(center, mapSize.x - center);
    close = saturate((min(border.x, border.y) - 32.0) / kNearBorder); // The widest filter stays inside
  }
  [branch] if (close < 1.0) shadow = CascadeShadow(cascade, false, receiver, float2(pixel), inside);
  [branch] if (close > 0.0)
  {
    const float finer = CascadeShadow(0, true, receiver, float2(pixel), inside);
    shadow = close < 1.0 ? lerp(shadow, finer, smoothstep(0.0, 1.0, close)) : finer;
  }
  // Always check all 4 shadow cascades (nNumCascadeLevels in _Globals is an unused LPV count that equals 1 indoors!).
  // CascadeShadow(cascade + 1, ...) returns inside = -1 if the next cascade is unpopulated, gating blendW to 0 cleanly.
  if (cascade < 3)
  {
    const float firstSplit = -dot(vS2VZ, mul(float4(mV2W[3].xyz, 1.0), mW2S[0]));
    const float blendBand = cascade == 0 ? kBlendBandNear : kBlendBandFar;
    const float denom = blendBand * (split + firstSplit);
    const float t = denom > 1e-5 ? (1.0 - (split - past) / denom) : 0.0;
    [branch] if (t > 0.0)
    {
      const float next = CascadeShadow(cascade + 1, false, receiver, float2(pixel), inside);
      const float blendW = smoothstep(0.0, 1.0, t) * saturate((inside - 4.0) / 32.0);
      if (blendW > 0.0)
        shadow = lerp(shadow, next, blendW); // Not every map reaches across its split
    }
  }
  return shadow * saturate(dot(sdplane, inFirst));
}

float4 main(float4 svPosition : SV_Position, float4 clip : TEXCOORD0) : SV_Target
{
  const int2 origPixel = int2(svPosition.xy);
  float depth = sDepth.Load(int3(origPixel, 0)).x;
  if (depth == 1.0) discard;
  float2 size;
  sDepth.GetDimensions(size.x, size.y);
  uint stencil;
  const int2 pixel = SkipGap(origPixel, int2(size), stencil);
  if (any(pixel != origPixel)) depth = sDepth.Load(int3(pixel, 0)).x;
  clip.xy += (float2(pixel - origPixel) - jitter) * float2(2.0, -2.0) / size;
  const float4 p = mul(float4(clip.xy, depth, 1.0), mP2W);
  const float3 position = p.xyz / p.w;

  const float2 oct = sGBuf0.Load(int3(pixel, 0)).xy * 2.0 - 1.0;
  float3 n = float3(oct, 1.0 - abs(oct.x) - abs(oct.y));
  if (n.z < 0.0) n.xy = (1.0 - abs(oct.yx)) * (oct >= 0.0 ? 1.0 : -1.0);
  n = mul(normalize(n), (float3x3)mV2W);

  return float4(0.0, 0.0, 0.0, 1.0 - ShadowAmount(pixel, stencil, depth, position, n, size));
}
