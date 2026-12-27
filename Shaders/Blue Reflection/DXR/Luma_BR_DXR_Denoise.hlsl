// Fast Edge-Aware Spatiotemporal + A-Trous Bilateral Denoiser (SM 6.5) shared by RT Shadows, RT Reflections, and RTGI.
//  - Half-res guide textures (tHalfDepth, tHalfNormal) eliminate stride-2/stride-4 4K GBuffer cache thrashing
//  - Center-first jitter-tolerant 3x3 previous-depth disocclusion test (survives DLAA sub-pixel jitter on sloped floors!)
//  - 10x10 LDS tile cache in Step 0 (1.6 KB -> 100% SM occupancy, cuts 3x3 variance reads 5.76x!)
//  - Variance-guided (mean +/- k*sigma) temporal clamp eliminates static shadow boiling while reactive reflection mode kills moving-character ghosting!
#include "Luma_BR_DXR_Common.hlsli"

#ifndef DUAL_CHANNEL
#define DUAL_CHANNEL 0
#endif

Texture2D<float4> tCurrent    : register(t1);
Texture2D<float4> tHistory    : register(t2);
Texture2D<float>  tHalfDepth  : register(t3); // Half-res depth (1:1 with tCurrent)
Texture2D<float4> tHalfNormal : register(t4); // Half-res packed guide (octN.xy, f0Max+isChara, gloss)
// t5 is free
#if DUAL_CHANNEL
Texture2D<float4> tCurrent2   : register(t6);
Texture2D<float4> tHistory2   : register(t7);
Texture2D<float4> tPrevGiMeta     : register(t8);  // Step 0: prev GI meta; A-Trous: current GI meta (aoFast, sunAoFast, giLumFast, histLen)
Texture2D<float2> tCurDyn         : register(t9);  // Step 0: raw dyn mask; A-Trous: accumulated dyn mask (r=charInfl, g=whiteCharShare)
#else
Texture2D<float4> tCurHitT        : register(t8);  // Half-res reflection ReBLUR/SVGF metadata (hitT, histLen/hitMask, M1, M2)
Texture2D<float4> tPrevHitT       : register(t9);  // Half-res previous reflection ReBLUR/SVGF metadata (Step 0 refl mode)
#endif
Texture2D<float>  tPrevHalfDepth  : register(t10); // Half-res previous-frame depth for plane/normal/ID validation
Texture2D<float4> tPrevHalfNormal : register(t11); // Half-res previous-frame packed guide (octN.xy, f0Max+isChara, gloss)
#if DUAL_CHANNEL
Texture2D<float2> tPrevDyn        : register(t12); // Step 0: previous-frame accumulated dynamic-influence mask
#endif

RWTexture2D<float4> uOut      : register(u0);
#if DUAL_CHANNEL
RWTexture2D<float4> uOut2      : register(u1);
RWTexture2D<float4> uOutGiMeta : register(u2); // Step 0 GI fast/slow history metadata output
RWTexture2D<float2> uOutDyn    : register(u3); // Step 0 accumulated dynamic-influence mask output
#else
RWTexture2D<float4> uOutMeta  : register(u1); // Step 0 reflection mode: writes temporally accumulated (smoothHitT, histLen, M1, M2)
#endif

// Stands in for a value that isn't finite: no light. For GI the alpha is openness (RTAO), so 0 there would be a black spot
#if DUAL_CHANNEL
static const float4 kBadValue = float4(0.0, 0.0, 0.0, 1.0);
#else
#define kBadValue (ambCol.w > 0.5 ? float4(0.0, 0.0, 0.0, 0.0) : float4(0.0, 0.0, 0.0, 1.0)) // In reflection mode the alpha is the hit confidence
#endif

// Small 10x10 LDS tiles for Step 0 temporal variance AND Step 1 3x3 A-Trous (~4.4 KB/group in DUAL_CHANNEL -> 100% SM occupancy!)
groupshared float4 gsCur[10][10];
#if DUAL_CHANNEL
groupshared float4 gsCur2[10][10];
groupshared float2 gsDyn[10][10];   // Step 0: raw dyn mask; Step 1: packed octN (tHalfNormal.xy)
groupshared float  gsDepth[10][10]; // Step 1: half-res depth (tHalfDepth.x)

float3 DXR_RgbToYCoCg(float3 c)
{
   float Co = c.r - c.b;
   float t  = c.b + Co * 0.5;
   float Cg = c.g - t;
   float Y  = t + Cg * 0.5;
   return float3(Y, Co, Cg);
}

float3 DXR_YCoCgToRgb(float3 ycc)
{
   float t = ycc.x - ycc.z * 0.5;
   float g = ycc.z + t;
   float b = t - ycc.y * 0.5;
   float r = b + ycc.y;
   return max(float3(r, g, b), 0.0);
}

float2 DXR_LoadValidated4_RG(Texture2D<float2> tex, int2 b, float4 wNorm, float2 fallback)
{
   float2 s = 0.0;
   [unroll] for (int i = 0; i < 4; i++)
   {
      if (wNorm[i] > 0.0)
      {
         float2 v = tex.Load(int3(b + int2(i & 1, i >> 1), 0));
         s += (all(isfinite(v)) ? v : fallback) * wNorm[i];
      }
   }
   return s;
}
#endif

// The current surface, moved into the space of the previous frame's guides once per pixel, so that no history tap has to be moved into world space
struct DXR_PrevSurface
{
   float3 viewN;    // Normal in the previous view space
   float4 plane;    // dot(clip, plane) / dot(clip, clipW) = dot(previous position - camera, N)
   float4 clipW;
   float  dist;     // dot(P - camera, N), so the difference of the two is the distance from the plane of the surface
   float  planeTol;
   float  minNDot;
   bool   chara;
};

DXR_PrevSurface DXR_MakePrevSurface(float3 P, float3 N, bool chara, float planeTol, float minNDot)
{
   DXR_PrevSurface s;
   s.viewN = mul((float3x3)mPrevV2W, N); // Only a rotation: dot(mul(n, M), N) == dot(n, mul(M, N))
   // Relative to the camera and with the division per tap: as precise as world positions, also for surfaces that are very far away
   s.clipW = float4(mPrevP2W[0].w, mPrevP2W[1].w, mPrevP2W[2].w, mPrevP2W[3].w);
   [unroll] for (int i = 0; i < 4; i++) s.plane[i] = dot(mPrevP2W[i].xyz - vEye.xyz * s.clipW[i], N);
   s.dist = dot(P - vEye.xyz, N);
   s.planeTol = planeTol;
   s.minNDot = minNDot;
   s.chara = chara;
   return s;
}

// Single-tap plane-distance + normal-dot + character-ID validation against previous half-res guides
bool DXR_ValidatePrevTap(int2 q, int2 rtDim, DXR_PrevSurface s)
{
   // No early exits: neighbouring pixels leave at different ones, which costs far more than the two loads. Outside of the texture they give 0
   float z = tPrevHalfDepth.Load(int3(q, 0));
   float4 g = tPrevHalfNormal.Load(int3(q, 0));
   float2 uv = DXR_PixelUV(float2(q));
   float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0) - prevJitterMisc.xy * float2(2.0, -2.0) / screenSize.xy; // As in DXR_PrevWorldPos
   float4 clip = float4(ndc, z, 1.0);
   float w = dot(clip, s.clipW);
   float planeDist = abs(dot(clip, s.plane) / (max(abs(w), 1e-6) * (w >= 0.0 ? 1.0 : -1.0)) - s.dist);
   bool sameSurface = (z < 0.99999) & ((g.z >= 0.5) == s.chara) & (dot(DXR_DecodeNormal(g.xy), s.viewN) > s.minNDot) & (planeDist < s.planeTol);
   return all(q >= 0) & all(q < rtDim) & sameSurface;
}

// Per-tap bilinear validation for reprojected unjittered full-res UV. Returns sum of valid weights.
// "valid" has one bit per tap, also for taps with a weight of 0
float DXR_HistoryTaps(int2 rtDim, DXR_PrevSurface s, float2 prevUV, out int2 b, out float4 w, out uint valid)
{
   valid = 0u;
   float2 p = DXR_FullUVToRtUV(prevUV, prevJitterMisc.xy) * float2(rtDim) - 0.5;
   b = int2(floor(p));
   float2 f = p - floor(p);
   w = float4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y);
   [unroll] for (int i = 0; i < 4; i++)
   {
      int2 q = b + int2(i & 1, i >> 1);
      if (DXR_ValidatePrevTap(q, rtDim, s)) valid |= 1u << i;
      else w[i] = 0.0;
   }
   return dot(w, 1.0);
}

float4 DXR_LoadValidated4(Texture2D<float4> tex, int2 b, float4 wNorm, float4 fallback)
{
   float4 s = 0.0;
   [unroll] for (int i = 0; i < 4; i++)
   {
      if (wNorm[i] > 0.0)
      {
         float4 v = tex.Load(int3(b + int2(i & 1, i >> 1), 0));
         s += (all(isfinite(v)) ? v : fallback) * wNorm[i];
      }
   }
   return s;
}

// The plane through the surface of a pixel in the clip space of this frame, so that no tap of the filter has to be moved into world space.
// That pixel is on the plane, so only the steps from it to a tap count: as precise as world positions, also for surfaces that are very far away
struct DXR_ClipPlane
{
   float3 plane; // Homogeneous distance from the plane per pixel in x, in y, and per depth
   float3 clipW; // The same for the homogeneous w
   float  w;     // Of the pixel itself
   float  depth;
   int2   px;
};

DXR_ClipPlane DXR_MakeClipPlane(int2 px, float2 uv, float depth, float3 P, float3 N)
{
   DXR_ClipPlane s;
   float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0) - jitterAndMisc.xy * float2(2.0, -2.0) / screenSize.xy; // As in DXR_WorldPos
   float3 step = float3(float2(2.0, -2.0) / max(screenSize.zw, float2(1.0, 1.0)), 1.0); // Of DXR_PixelUV
   s.clipW = float3(mP2W[0].w, mP2W[1].w, mP2W[2].w);
   s.w = dot(float4(ndc, depth, 1.0), float4(s.clipW, mP2W[3].w));
   [unroll] for (int i = 0; i < 3; i++) s.plane[i] = dot(mP2W[i].xyz - P * s.clipW[i], N);
   s.plane *= step;
   s.clipW *= step;
   s.depth = depth;
   s.px = px;
   return s;
}

// Equals abs(dot(DXR_WorldPos(DXR_PixelUV(q), z) - P, N))
float DXR_ClipPlaneDist(int2 q, float z, DXR_ClipPlane s)
{
   float3 delta = float3(q - s.px, z - s.depth);
   return abs(dot(delta, s.plane)) / max(abs(dot(delta, s.clipW) + s.w), 1e-6);
}

// Pass selector in jitterAndMisc.w: 0 = temporal accumulate, 1..4 = A-Trous step size (1, 2, 4)
// Mode selector in ambCol.w: 0.0 = smooth Shadows/GI (boil-free variance clamp), 1.0 = reactive Reflections (zero ghosting)
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID)
{
   uint2 rtDim;
   tCurrent.GetDimensions(rtDim.x, rtDim.y);

   int stepSize = int(jitterAndMisc.w + 0.5);
#if DUAL_CHANNEL
   const bool useStep1LDS = (stepSize == 1);
   const bool useLDS = (stepSize == 0) || useStep1LDS;
#else
   const bool useLDS = (stepSize == 0);
#endif

   // Ahead of the tile, not where they are needed first: measured faster in every mode
   float centerDepth = tHalfDepth.Load(int3(id.xy, 0));
   float4 centerGB2 = tHalfNormal.Load(int3(id.xy, 0));

   // Skipping this for reflection groups with only sky and matte pixels was measured slower: finding out takes two more barriers, and the loads are cheap
   // Uniform across entire dispatch: cooperatively load 10x10 tile into LDS BEFORE any per-pixel early returns!
   if (useLDS)
   {
      uint flat = gtid.y * 8u + gtid.x;
      int2 tileOrigin = int2(gid.xy) * 8 - int2(1, 1);
      int2 maxRt = max(int2(rtDim) - int2(1, 1), int2(0, 0));
      uint ly0 = flat / 10u;
      uint lx0 = flat - ly0 * 10u;
      int2 p0 = clamp(tileOrigin + int2(lx0, ly0), int2(0, 0), maxRt);
      float4 v0 = tCurrent.Load(int3(p0, 0));
      if (!all(isfinite(v0))) v0 = kBadValue;
      gsCur[ly0][lx0] = v0;
#if DUAL_CHANNEL
      float4 w0 = tCurrent2.Load(int3(p0, 0));
      if (!all(isfinite(w0))) w0 = float4(0.0, 0.0, 0.0, 1.0);
      gsCur2[ly0][lx0] = w0;
      if (useStep1LDS)
      {
         float4 n0 = tHalfNormal.Load(int3(p0, 0));
         float d0 = tHalfDepth.Load(int3(p0, 0));
         gsDepth[ly0][lx0] = (n0.z >= 0.5) ? -d0 : d0;
         gsDyn[ly0][lx0] = n0.xy;
      }
      else
      {
         float2 d0 = tCurDyn.Load(int3(p0, 0));
         if (!all(isfinite(d0))) d0 = 0.0;
         gsDyn[ly0][lx0] = d0;
      }
#endif
      uint i1 = flat + 64u;
      if (i1 < 100u)
      {
         uint ly1 = i1 / 10u;
         uint lx1 = i1 - ly1 * 10u;
         int2 p1 = clamp(tileOrigin + int2(lx1, ly1), int2(0, 0), maxRt);
         float4 v1 = tCurrent.Load(int3(p1, 0));
         if (!all(isfinite(v1))) v1 = kBadValue;
         gsCur[ly1][lx1] = v1;
#if DUAL_CHANNEL
         float4 w1 = tCurrent2.Load(int3(p1, 0));
         if (!all(isfinite(w1))) w1 = float4(0.0, 0.0, 0.0, 1.0);
         gsCur2[ly1][lx1] = w1;
         if (useStep1LDS)
         {
            float4 n1 = tHalfNormal.Load(int3(p1, 0));
            float d1 = tHalfDepth.Load(int3(p1, 0));
            gsDepth[ly1][lx1] = (n1.z >= 0.5) ? -d1 : d1;
            gsDyn[ly1][lx1] = n1.xy;
         }
         else
         {
            float2 d1 = tCurDyn.Load(int3(p1, 0));
            if (!all(isfinite(d1))) d1 = 0.0;
            gsDyn[ly1][lx1] = d1;
         }
#endif
      }
      GroupMemoryBarrierWithGroupSync();
   }

   if (any(id.xy >= rtDim)) return;

   float4 centerVal = useLDS ? gsCur[gtid.y + 1u][gtid.x + 1u] : tCurrent.Load(int3(id.xy, 0));
   if (!all(isfinite(centerVal))) centerVal = kBadValue;
#if DUAL_CHANNEL
   float4 centerVal2 = useLDS ? gsCur2[gtid.y + 1u][gtid.x + 1u] : tCurrent2.Load(int3(id.xy, 0));
   if (!all(isfinite(centerVal2))) centerVal2 = float4(0.0, 0.0, 0.0, 1.0);
#endif
   if (centerDepth >= 0.99999)
   {
      uOut[id.xy] = centerVal;
#if DUAL_CHANNEL
      uOut2[id.xy] = centerVal2;
      if (stepSize == 0)
      {
         uOutGiMeta[id.xy] = float4(1.0, 1.0, 0.0, 0.0);
         uOutDyn[id.xy] = float2(0.0, 0.0);
      }
#else
      if (stepSize == 0 && ambCol.w > 0.5) uOutMeta[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
#endif
      return;
   }

   const bool isReflMode = ambCol.w > 0.5;
   if (isReflMode && centerGB2.w < 0.025)
   {
      uOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
#if !DUAL_CHANNEL
      if (stepSize == 0) uOutMeta[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
#endif
      return;
   }

   float2 rtSizeF = max(float2(rtDim), float2(1.0, 1.0));
   float2 uv = DXR_PixelUV(float2(id.xy));
   float3 centerPos = DXR_WorldPos(uv, centerDepth);

   if (stepSize == 0)
   {
      float4 outVal = centerVal;
      bool temporalBlended = false;
#if DUAL_CHANNEL
      float4 outVal2 = centerVal2;
      float curGiLum = dot(max(centerVal.rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
      float4 outGiMeta = float4(saturate(centerVal.a), saturate(centerVal2.w), curGiLum, 1.0);
      float2 rawDyn0 = useLDS ? gsDyn[gtid.y + 1u][gtid.x + 1u] : tCurDyn.Load(int3(id.xy, 0));
      if (!all(isfinite(rawDyn0))) rawDyn0 = 0.0;
      float2 outDyn = saturate(float2(2.5 * rawDyn0.x, rawDyn0.y));
#else
      float4 curMeta = isReflMode ? tCurHitT.Load(int3(id.xy, 0)) : float4(0.0, 0.0, 0.0, 0.0);
      if (!all(isfinite(curMeta))) curMeta = 0.0;
      float curLum = dot(max(centerVal.rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
      float4 outMeta = float4(curMeta.x, curMeta.y > 0.5 ? 1.0 : 0.0, curLum, min(curLum * curLum, 1000.0));
#endif
      if (jitterAndMisc.z > 0.5)
      {
         float4 prevClip = mul(float4(centerPos, 1.0), mPrevW2P);
         if (prevClip.w > 0.01)
         {
            float3 surfPndc = prevClip.xyz / prevClip.w;
            float2 surfUV = float2(surfPndc.x * 0.5 + 0.5, 0.5 - surfPndc.y * 0.5);
            if (all(surfUV > 0.002) && all(surfUV < 0.998) && surfPndc.z > 0.0 && surfPndc.z < 0.99999)
            {
               float2 puv = surfUV;
               bool histValid = true;
               float2 prevJitter = prevJitterMisc.xy;
               float3 centerWorldN0 = normalize(mul(DXR_DecodeNormal(centerGB2.xy), (float3x3)mV2W));
               bool centerIsChara0 = (centerGB2.z >= 0.5);
               float centerCamDist = length(centerPos - vEye.xyz);
               float centerNdv = saturate(dot(centerWorldN0, normalize(vEye.xyz - centerPos)));
               float histPlaneTol = centerIsChara0 ? 12.0 : (max(0.5, centerCamDist * 0.0025) / max(centerNdv, 0.25));
               float histMinNDot = centerIsChara0 ? 0.50 : 0.80;

               int2 tapBase = int2(0, 0);
               float4 tapW = float4(0.0, 0.0, 0.0, 0.0);
               uint tapValid = 0u;
               const DXR_PrevSurface prevSurf = DXR_MakePrevSurface(centerPos, centerWorldN0, centerIsChara0, histPlaneTol, histMinNDot);
               float tapWSum = DXR_HistoryTaps(int2(rtDim), prevSurf, surfUV, tapBase, tapW, tapValid);
               bool surfValid = (tapWSum >= 0.15);
               float4 tapWNorm = surfValid ? (tapW / tapWSum) : float4(0.0, 0.0, 0.0, 0.0);
               histValid = surfValid;
               float2 puvHalf = DXR_FullUVToRtUV(surfUV, prevJitter);

#if !DUAL_CHANNEL
               float hitTRejectT = 0.0;
               float2 cOct0; float cF0_0; bool cChara0; float centerGloss;
               DXR_UnpackHalfNormal(centerGB2, cOct0, cF0_0, cChara0, centerGloss);
               float cFrosted0 = 0.0;
               float reflRough0 = DXR_EffectiveRoughness(centerWorldN0, centerGloss, cF0_0, cChara0, cFrosted0);
               bool isWaterSurf = (!cChara0 && centerGloss >= 0.85 && centerWorldN0.y > 0.55);
               bool curCharaHit = (curMeta.x < -0.5);
               float curHitT = abs(curMeta.x);
               bool charaHitChanged = false;
               float4 hist = float4(0.0, 0.0, 0.0, 0.0);
               float4 prevMeta = float4(0.0, 0.0, 0.0, 0.0);
               bool histSampled = false;

               if (isReflMode)
               {
                  // Separate surface & virtual-hit reprojection: validate BOTH against the reflector's plane, then blend the RESULTS!
                  int2 virtBase = int2(0, 0);
                  float4 virtW = float4(0.0, 0.0, 0.0, 0.0);
                  bool virtValid = false;
                  float4 virtWNorm = 0.0;
                  float2 virtUV = surfUV;
                  if (curHitT > 1.0 && reflRough0 < 0.45 && !isWaterSurf)
                  {
                     float3 virtPos = centerPos + normalize(centerPos - vEye.xyz) * curHitT;
                     float4 virtClip = mul(float4(virtPos, 1.0), mPrevW2P);
                     if (virtClip.w > 0.01)
                     {
                        float3 vndc = virtClip.xyz / virtClip.w;
                        virtUV = float2(vndc.x * 0.5 + 0.5, 0.5 - vndc.y * 0.5);
                        if (all(virtUV > 0.002) && all(virtUV < 0.998))
                        {
                           uint virtTapValid = 0u;
                           float virtWSum = DXR_HistoryTaps(int2(rtDim), prevSurf, virtUV, virtBase, virtW, virtTapValid);
                           virtValid = (virtWSum >= 0.15);
                           if (virtValid) virtWNorm = virtW / virtWSum;
                        }
                     }
                  }
                  float wv = (1.0 - smoothstep(0.10, 0.45, reflRough0)) * (virtValid ? 1.0 : 0.0);
                  float ws = (surfValid ? 1.0 : 0.0) * (1.0 - wv);
                  float combW = wv + ws;
                  histValid = (combW > 1e-4);
                  if (histValid)
                  {
                     float invComb = 1.0 / combW;
                     float4 hs = (ws > 1e-4) ? DXR_LoadValidated4(tHistory, tapBase, tapWNorm, centerVal) : 0.0;
                     float4 hv = (wv > 1e-4) ? DXR_LoadValidated4(tHistory, virtBase, virtWNorm, centerVal) : 0.0;
                     hist = (hs * ws + hv * wv) * invComb;
                     histSampled = true;

                     if (centerVal.a <= 1e-4 && hist.a <= 1e-4)
                     {
                        uOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
                        uOutMeta[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
                        return;
                     }

                     // Load abs(hitT) metadata via validated taps, and exact point-Load character-hit sign tag (never filter sign!)
                     float4 ms = (ws > 1e-4) ? DXR_LoadValidated4(tPrevHitT, tapBase, tapWNorm, 0.0) : 0.0;
                     float4 mv = (wv > 1e-4) ? DXR_LoadValidated4(tPrevHitT, virtBase, virtWNorm, 0.0) : 0.0;
                     prevMeta = (float4(abs(ms.x), ms.yzw) * ws + float4(abs(mv.x), mv.yzw) * wv) * invComb;

                     float2 primaryUV = (wv > ws) ? virtUV : surfUV;
                     puvHalf = DXR_FullUVToRtUV(primaryUV, prevJitter);
                     int2 tagPx = clamp(int2(floor(puvHalf * rtSizeF)), int2(0, 0), max(int2(rtDim) - 1, int2(0, 0)));
                     bool prevCharaHit = (tPrevHitT.Load(int3(tagPx, 0)).x < -0.5);

                     // Hit distances of the current 3x3 neighborhood. A lobe that straddles two depths (character in front of a wall) gives
                     // a different single-pixel hitT every frame although nothing moved, so history is only stale when its hitT lies outside
                     // everything the neighborhood sees now, and a character hit only counts as changed when the neighborhood agrees on it.
                     float nbHitMin = curHitT;
                     float nbHitMax = curHitT;
                     int nbHits = 0;
                     int nbCharaHits = 0;
                     [unroll] for (int hy = -1; hy <= 1; hy++)
                     [unroll] for (int hx = -1; hx <= 1; hx++)
                     {
                        float2 nbMeta = tCurHitT.Load(int3(clamp(int2(id.xy) + int2(hx, hy), int2(0, 0), int2(rtDim) - 1), 0)).xy;
                        if (nbMeta.y > 0.5 && isfinite(nbMeta.x))
                        {
                           nbHitMin = min(nbHitMin, abs(nbMeta.x));
                           nbHitMax = max(nbHitMax, abs(nbMeta.x));
                           nbHits++;
                           if (nbMeta.x < -0.5) nbCharaHits++;
                        }
                     }
                     bool nbAgree = (nbCharaHits == 0 || nbCharaHits == nbHits);
                     charaHitChanged = (cFrosted0 < 0.25 && reflRough0 < 0.06) && nbAgree && (curCharaHit != prevCharaHit);

                     if (curHitT > 1.0 && prevMeta.x > 0.5)
                     {
                        float maxHit = max(curHitT, prevMeta.x);
                        float relHitDiff = max(max(nbHitMin - prevMeta.x, prevMeta.x - nbHitMax), 0.0) / max(maxHit, 45.0);
                        bool isSmoothNear = (cFrosted0 < 0.25 && reflRough0 < 0.06 && maxHit < 500.0);
                        hitTRejectT = isSmoothNear ? smoothstep(0.16, 0.42, relHitDiff) : smoothstep(0.42, 0.95, relHitDiff);
                     }
                  }
               }
               else
               {
                  // Shadows: zero-alpha early-out doesn't apply; histSampled stays false
                  if (centerVal.a <= 1e-4 && !histValid) histValid = false;
               }
#else
               float4 hist = float4(0.0, 0.0, 0.0, 0.0);
               bool histSampled = false;
#endif
               if (all(puvHalf > 0.001) && all(puvHalf < 0.999))
               {
               if (histValid)
               {
                  if (!histSampled)
                     hist = DXR_LoadValidated4(tHistory, tapBase, tapWNorm, centerVal);
                  float4 m1 = 0.0, m2 = 0.0;
                  [unroll] for (int dy = -1; dy <= 1; dy++)
                  [unroll] for (int dx = -1; dx <= 1; dx++)
                  {
                     float4 nv = gsCur[int(gtid.y) + 1 + dy][int(gtid.x) + 1 + dx];
                     m1 += nv;
                     m2 += nv * nv;
                  }
                  float4 mean = m1 * (1.0 / 9.0);
                  float4 sigma = sqrt(max(m2 * (1.0 / 9.0) - mean * mean, 0.0));

                  if (isReflMode)
                  {
#if !DUAL_CHANNEL
                     // Continuous-roughness NRD ReBLUR / SVGF Reflection Temporal Accumulator:
                     float4 cleanCur = centerVal;
                     if (reflRough0 > 0.10)
                        cleanCur.rgb = min(cleanCur.rgb, mean.rgb + sigma.rgb * 2.2 + 0.04);
                     float cleanLum = dot(max(cleanCur.rgb, 0.0), float3(0.2126, 0.7152, 0.0722));

                     float2 curHalfUV = (float2(id.xy) + 0.5) / rtSizeF;
                     float motionT = smoothstep(0.0015, 0.012, length(puvHalf - curHalfUV));
                     float isRough = max(smoothstep(0.08, 0.42, reflRough0), cFrosted0 * 0.80);
                     // The short reactive history is only for real mirrors (deterministic rays, nothing to average). Glossy and semi-rough
                     // lobes are noisy by construction: while the reflection is static they get the long history and the wide clamp (staleHist below ends it).
                     // Animated rippling water traces deterministic mirror rays (sampleRough = 0.004): keep temporal history ultra-short (<= 2 frames)
                     // so scrolling waves, swimming characters, and camera pans NEVER smear into double reflections!
                     bool isSmoothNear = isWaterSurf || (cFrosted0 < 0.25 && reflRough0 < 0.06 && max(curHitT, prevMeta.x) < 500.0);
                     float stochastic = smoothstep(0.02, 0.10, reflRough0);
                     float meanLum = dot(max(mean.rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
                     float relSigma = length(sigma.rgb) / max(meanLum + 0.04, 0.04);
                     float cohesion = 1.0 - smoothstep(0.18, 0.55, relSigma);
                     float noisyStatic = isSmoothNear ? 0.0 : max(1.0 - cohesion, max(cFrosted0, stochastic) * 0.75) * (1.0 - motionT);
                     // On frosted glass, cone rays naturally hit varying depths (character vs opposite wall); suppress static hitT rejection to eliminate boiling!
                     float effectiveHitTReject = isSmoothNear ? hitTRejectT : (hitTRejectT * max(motionT, cohesion * (1.0 - cFrosted0)));
                     float varK = isSmoothNear ? lerp(1.15, 0.80, motionT) : lerp(lerp(1.45, 2.20, isRough) + 0.90 * noisyStatic, 0.85, motionT);
                     float varPad = isSmoothNear ? 0.008 : lerp(lerp(0.010, 0.020, isRough) + 0.012 * noisyStatic, 0.006, motionT);

                     // Tell a real change from noise: the 3x3 mean is known to about sigma/3, so a converged history that sits several
                     // standard errors away from it is stale (the reflected character moved on). Only then snap to the neighborhood.
                     // Faded out on rough and frosted lobes, where real gradients inside the 3x3 would trigger it on a static image.
                     float histLum = dot(max(hist.rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
                     float lumErr = abs(histLum - meanLum) / (dot(sigma.rgb, float3(0.2126, 0.7152, 0.0722)) * (1.0 / 3.0) + 0.03 * meanLum + 0.004);
                     float hitErr = abs(hist.a - mean.a) / (sigma.a * (1.0 / 3.0) + 0.02);
                     float staleHist = isSmoothNear ? 0.0 : smoothstep(2.0, 4.0, max(lumErr, hitErr)) * (1.0 - smoothstep(0.30, 0.90, max(isRough, cFrosted0)));
                     varK = lerp(varK, 0.50, staleHist);
                     varPad = lerp(varPad, 0.006, staleHist);
                     float4 clampedHist = clamp(hist, mean - sigma * varK - varPad, mean + sigma * varK + varPad);

                     float histDiff = length(hist.rgb - clampedHist.rgb) / max(meanLum + 0.03, 0.03);
                     float alphaJump = abs(hist.a - mean.a);
                     float prevLen = clamp(prevMeta.y, 0.0, 48.0);
                     if (charaHitChanged) prevLen = min(prevLen, 1.0);
                     float decayedLen = isSmoothNear ? 0.0 : min(prevLen * 0.35, 2.5);
                     bool colorDisocc = isSmoothNear ? (histDiff > 0.18) : (histDiff > lerp(0.38, 0.55, cFrosted0) && (motionT > 0.08 || (cohesion > 0.40 && cFrosted0 < 0.25)));
                     // The 3x3 hit ratio of a noisy lobe at a hit/miss border is itself noisy: only a jump beyond that spread is a disocclusion
                     float alphaJumpTol = 0.30 + sigma.a * stochastic * (1.0 - isRough) * (1.0 - motionT);
                     if (colorDisocc || alphaJump > alphaJumpTol)
                        prevLen = decayedLen;
                     else
                     {
                        if (motionT > 0.25)
                        {
                           float motionCap = lerp(lerp(14.0, 5.0, motionT), lerp(22.0, 12.0, motionT), isRough);
                           prevLen = min(prevLen, motionCap);
                        }
                        prevLen = lerp(prevLen, decayedLen, effectiveHitTReject);
                        prevLen = lerp(prevLen, min(prevLen, 2.0), staleHist);
                     }

                     float maxLen = isWaterSurf ? 2.0 : (isSmoothNear ? 8.0 : lerp(lerp(14.0, 22.0, isRough), 40.0, noisyStatic));
                     float newLen = min(prevLen + 1.0, maxLen);
                     float minAlpha = isWaterSurf ? 0.45 : (isSmoothNear ? 0.125 : lerp(lerp(0.072, 0.045, isRough), 0.025, noisyStatic));
                     float reflAlpha = max(1.0 / (newLen + 1.0), minAlpha);
                     if (charaHitChanged) reflAlpha = max(reflAlpha, isWaterSurf ? 0.90 : 0.55);
                     if (motionT > 0.5)
                     {
                        float motionAlpha = lerp(lerp(0.18, 0.42, motionT), lerp(0.10, 0.20, motionT), isRough);
                        reflAlpha = max(reflAlpha, isWaterSurf ? 0.90 : motionAlpha);
                     }
                     reflAlpha = max(reflAlpha, lerp(0.0, isSmoothNear ? 0.85 : 0.48, effectiveHitTReject));

                     outVal = lerp(clampedHist, cleanCur, reflAlpha);

                     float smoothHitT = 0.0;
                     if (prevMeta.x > 0.5 && curHitT > 0.5)
                     {
                        float blendedHitT = lerp(prevMeta.x, curHitT, max(reflAlpha, 0.12));
                        smoothHitT = lerp(blendedHitT, curHitT, effectiveHitTReject);
                     }
                     else if (curHitT > 0.5)
                        smoothHitT = curHitT;
                     else
                        smoothHitT = lerp(prevMeta.x, 0.0, max(reflAlpha, 0.18));
                     float momAlpha = max(reflAlpha, 0.08);
                     float newM1 = (prevMeta.y > 0.5) ? lerp(prevMeta.z, cleanLum, momAlpha) : cleanLum;
                     float newM2 = (prevMeta.y > 0.5) ? lerp(prevMeta.w, min(cleanLum * cleanLum, 1000.0), momAlpha) : min(cleanLum * cleanLum, 1000.0);
                     float signedSmoothHitT = curCharaHit ? -smoothHitT : smoothHitT;
                     outMeta = float4(signedSmoothHitT, newLen, newM1, newM2);
                     temporalBlended = true;
#endif
                  }
                  else
                  {
#if DUAL_CHANNEL
                     // Dual Fast/Slow Temporal Accumulator for RTGI + Directional RTAO:
                     //  - Static environment pixels (true camera motion < 0.05 half-res px after removing DLAA jitter delta) use exact point Load
                     //    (zero bilinear jitter blur) and accumulate cleanly up to N=48 -> rock-solid static walls.
                     //  - Fast 0.12 EMA history (3x3 tent via 4 bilinear taps) tightly clamps slow history on moving occluders (Hinako running
                     //    past a wall on a static rail camera) and drops N <= 6 immediately so zero dark smudge or bounce trails linger!
                     //  - Moving character pixels (isChara) cap at N <= 6 with tight neighborhood clamping so background railings never stamp onto clothes.
                     bool centerIsChara = centerIsChara0;
                     float2 rtScale = screenSize.xy / rtSizeF;
                     float2 expectedJitDeltaRt = (prevJitter - jitterAndMisc.xy) / rtScale;
                     float2 reprojDeltaRt = puvHalf * rtSizeF - (float2(id.xy) + 0.5);
                     float motionRtPx = length(reprojDeltaRt - expectedJitDeltaRt);
                     // Without motion only the jitter moves the 2x2 taps, by about half a pixel, so this pixel is one of them and already tested
                     int2 selfTap = int2(id.xy) - tapBase;
                     bool staticTapOk = !centerIsChara && (motionRtPx < 0.05) && all(selfTap >= 0) && all(selfTap <= 1) &&
                                        ((tapValid >> uint(selfTap.x + selfTap.y * 2)) & 1u) != 0u;

                     float4 fallbackMeta = float4(saturate(centerVal.a), saturate(centerVal2.w), curGiLum, 0.0);
                     float4 slowHist  = staticTapOk ? tHistory.Load(int3(id.xy, 0))    : hist;
                     float4 slowHist2 = staticTapOk ? tHistory2.Load(int3(id.xy, 0))   : DXR_LoadValidated4(tHistory2, tapBase, tapWNorm, centerVal2);
                     float2 prevDyn   = staticTapOk ? tPrevDyn.Load(int3(id.xy, 0))    : DXR_LoadValidated4_RG(tPrevDyn, tapBase, tapWNorm, float2(0.0, 0.0));
                     if (!all(isfinite(slowHist)))  slowHist  = centerVal;
                     if (!all(isfinite(slowHist2))) slowHist2 = centerVal2;
                     if (!all(isfinite(prevDyn)))   prevDyn   = 0.0;

                     // Validated 2x2 quad over tPrevGiMeta using the ALREADY plane/normal/ID-validated tapValid bits (0 extra prev-guide loads!):
                     // eliminates 15 random global texture loads & 5 clip-plane validations per pixel while keeping zero silhouette leak!
                     float4 prevMeta = 0.0;
                     float3 fastTentSum = 0.0;
                     float fastTentW = 0.0;
                     [unroll] for (int ti = 0; ti < 4; ti++)
                     {
                        if (((tapValid >> uint(ti)) & 1u) != 0u)
                        {
                           int2 q = tapBase + int2(ti & 1, ti >> 1);
                           float4 mv = tPrevGiMeta.Load(int3(q, 0));
                           float4 mvSafe = all(isfinite(mv)) ? mv : fallbackMeta;
                           float pw = staticTapOk ? (all(q == int2(id.xy)) ? 1.0 : 0.0) : tapWNorm[ti];
                           prevMeta += mvSafe * pw;
                           if (all(isfinite(mv.rgb)))
                           {
                              float tw = (staticTapOk && all(q == int2(id.xy))) ? 2.0 : 1.0;
                              fastTentSum += mv.rgb * tw;
                              fastTentW += tw;
                           }
                        }
                     }
                     float3 fastTent = (fastTentW > 1e-4) ? (fastTentSum / fastTentW) : prevMeta.rgb;

                     // 3x3 statistics for tCurrent2 (dir + sunAO), YCoCg GI bounce, and dynamic-influence mask from LDS
                     float4 m1_2 = 0.0, m2_2 = 0.0;
                     float3 yccM1 = 0.0, yccM2 = 0.0;
                     float2 dynSum = 0.0;
                     [unroll] for (int dy2 = -1; dy2 <= 1; dy2++)
                     [unroll] for (int dx2 = -1; dx2 <= 1; dx2++)
                     {
                        float4 nv1 = gsCur[int(gtid.y) + 1 + dy2][int(gtid.x) + 1 + dx2];
                        float4 nv2 = gsCur2[int(gtid.y) + 1 + dy2][int(gtid.x) + 1 + dx2];
                        float2 dv  = gsDyn[int(gtid.y) + 1 + dy2][int(gtid.x) + 1 + dx2];
                        m1_2 += nv2;
                        m2_2 += nv2 * nv2;
                        float3 ycc = DXR_RgbToYCoCg(max(nv1.rgb, 0.0));
                        yccM1 += ycc;
                        yccM2 += ycc * ycc;
                        dynSum += dv;
                     }
                     float4 mean2  = m1_2 * (1.0 / 9.0);
                     float4 sigma2 = sqrt(max(m2_2 * (1.0 / 9.0) - mean2 * mean2, 0.0));
                     float3 yccMean  = yccM1 * (1.0 / 9.0);
                     float3 yccSigma = sqrt(max(yccM2 * (1.0 / 9.0) - yccMean * yccMean, 0.0));
                     float2 meanDyn  = dynSum * (1.0 / 9.0);

                     // Dynamic-influence mask remembers a character who just left (0.80/frame decay) so trailing walls respond immediately!
                     float dynR = max(saturate(2.5 * meanDyn.x), prevDyn.x * 0.80);
                     float dynG = max(saturate(meanDyn.y), prevDyn.y * 0.82);
                     outDyn = float2(dynR, dynG);

                     float rawMeanLum = dot(max(mean.rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
                     float refAO    = lerp(fastTent.x, saturate(mean.a), 0.12);
                     float refSunAO = lerp(fastTent.y, saturate(mean2.w), 0.12);
                     float refLum   = lerp(fastTent.z, rawMeanLum, 0.12);

                     float alphaFast = 0.20;
                     float newAoFast    = (prevMeta.w > 0.5) ? lerp(prevMeta.x, saturate(centerVal.a), alphaFast) : saturate(centerVal.a);
                     float newSunAoFast = (prevMeta.w > 0.5) ? lerp(prevMeta.y, saturate(centerVal2.w), alphaFast) : saturate(centerVal2.w);
                     float newGiLumFast = (prevMeta.w > 0.5) ? lerp(prevMeta.z, curGiLum, alphaFast) : curGiLum;

                     // Statistically calibrated variance clamp across AO, sunAO, YCoCg GI color, and dominant direction:
                     //  - Matches fastTent's real 1-spp noise floor (~0.35*sigma) so static sunlit floors reach N=48 without boiling,
                     //    even when stationary/seated characters are nearby (dynR > 0 only tightens response once a real shift occurs!).
                     float k = centerIsChara ? 1.5 : lerp(3.2, 2.0, dynR);
                     const float refNoiseScale = 0.42;
                     float tolAO    = k * sigma.a    * refNoiseScale + 0.012;
                     float tolSunAO = k * sigma2.w   * refNoiseScale + 0.015;
                     // Higher static luminance floor prevents one rare sunlit-wall bounce hit in a dark room from collapsing N=48 -> 8
                     float tolLum   = k * yccSigma.x * refNoiseScale + lerp(0.18, 0.06, dynR) * refLum + lerp(0.016, 0.004, dynR);
                     float2 tolChroma = k * yccSigma.yz * (1.0 / 1.8) + 0.025;
                     float3 tolDir    = k * sigma2.xyz  * (1.0 / 2.2) + 0.08;

                     float dAO    = slowHist.a  - refAO;
                     float dSunAO = slowHist2.w - refSunAO;
                     float clampedAO    = saturate(refAO    + clamp(dAO,    -tolAO,    tolAO));
                     float clampedSunAO = saturate(refSunAO + clamp(dSunAO, -tolSunAO, tolSunAO));

                     float3 histYcc = DXR_RgbToYCoCg(max(slowHist.rgb, 0.0));
                     float dY = histYcc.x - refLum;
                     float2 dC = histYcc.yz - yccMean.yz;
                     float3 clampedYcc = float3(
                        max(refLum + clamp(dY, -tolLum, tolLum), 0.0),
                        yccMean.yz + clamp(dC, -tolChroma, tolChroma));
                     float3 clampedGiRgb = DXR_YCoCgToRgb(clampedYcc);

                     float3 dDir = slowHist2.xyz - mean2.xyz;
                     float3 clampedDir = mean2.xyz + clamp(dDir, -tolDir, tolDir);

                     // Only temporally-filtered fast-vs-slow ratios (rAO, rSun, rY) drive history cut (never noisy 1-frame rDir/rC),
                     // and cut only engages beyond the clamp boundary so static high-variance floors never reset N to 2!
                     float rAO  = abs(dAO) / max(tolAO, 1e-4);
                     float rSun = abs(dSunAO) / max(tolSunAO, 1e-4);
                     float rY   = abs(dY) / max(tolLum, 1e-4);
                     float maxRatio = max(max(rAO, rSun), rY);
                     float cutLo = lerp(1.45, 0.85, dynR);
                     float cutHi = lerp(2.60, 1.65, dynR);
                     float cut = (prevMeta.w > 2.0) ? smoothstep(cutLo, cutHi, maxRatio) : 0.0;

                     float prevN = clamp(prevMeta.w, 0.0, 48.0);
                     // Static hallway walls/floors have static GI even while running: keep N=24..48 during camera motion
                     // (validated by plane/normal/ID in DXR_HistoryTaps) while moving characters still cut N<=8 via dynR+cut!
                     float camMotionT = smoothstep(0.25, 3.0, motionRtPx);
                     float oldMaxN = centerIsChara ? lerp(12.0, 6.0, camMotionT) : lerp(48.0, 24.0, camMotionT);
                     // Stationary/seated characters don't force floor boiling (keep N<=32 until cut detects actual motion, then cap N<=8!)
                     float maxN = min(oldMaxN, lerp(48.0, lerp(32.0, 8.0, cut), dynR));
                     if (prevJitterMisc.w > 0.5) maxN = min(maxN, prevJitterMisc.w); // Cap history length while TLAS static BLASes are still streaming in!
                     float newN = min(prevN * lerp(1.0, 0.15, cut) + 1.0, maxN);
                     float alphaSlow = 1.0 / max(newN, 1.0);

                     outVal    = float4(lerp(clampedGiRgb, centerVal.rgb, alphaSlow), saturate(lerp(clampedAO, saturate(centerVal.a), alphaSlow)));
                     outVal2   = float4(lerp(clampedDir,   centerVal2.xyz, alphaSlow), saturate(lerp(clampedSunAO, saturate(centerVal2.w), alphaSlow)));
                     outGiMeta = float4(newAoFast, newSunAoFast, newGiLumFast, newN);
                     temporalBlended = true;
#else
                     // Responsive RT Shadows mode: tighter variance clamp + fast moving-caster response without boiling static penumbras!
                     float4 clampedHist = clamp(hist, mean - sigma * 1.8 - 0.03, mean + sigma * 1.8 + 0.03);
                     float baseAlpha = centerIsChara0 ? max(clamp(litDir1.w, 0.10, 0.35), 0.25) : clamp(litDir1.w, 0.10, 0.35);
                     float shadowJump = smoothstep(0.14, 0.42, max(abs(hist.r - mean.r), abs(hist.g - mean.g) * 0.5));
                     float alpha = lerp(baseAlpha, 0.58, shadowJump);
                     outVal = lerp(clampedHist, centerVal, alpha);
                     temporalBlended = true;
#endif
                  }
               }
               }
            }
         }
      }
      // On reset frames or disoccluded pixels (no temporal history), compute 3x3 spatial statistics from LDS:
      //  - RTGI: clamp 1-frame firefly spikes cleanly
      //  - Reflections: seed nonzero spatial variance (M1, M2) so A-Trous cleans 1-spp sparkles instead of freezing them!
      if (!temporalBlended)
      {
         float4 rm1 = 0.0, rm2 = 0.0;
         float lumM1 = 0.0, lumM2 = 0.0;
         [unroll] for (int rdy = -1; rdy <= 1; rdy++)
         [unroll] for (int rdx = -1; rdx <= 1; rdx++)
         {
            float4 rnv = gsCur[int(gtid.y) + 1 + rdy][int(gtid.x) + 1 + rdx];
            rm1 += rnv;
            rm2 += rnv * rnv;
            float rl = dot(max(rnv.rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
            lumM1 += rl;
            lumM2 += min(rl * rl, 1000.0);
         }
         float4 rMean = rm1 * (1.0 / 9.0);
         float4 rSig  = sqrt(max(rm2 * (1.0 / 9.0) - rMean * rMean, 0.0));
#if DUAL_CHANNEL
         outVal.rgb = min(outVal.rgb, rMean.rgb + rSig.rgb * 1.8 + 0.06);
         outGiMeta.z = dot(max(outVal.rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
#else
         if (isReflMode)
         {
            outVal.rgb = min(outVal.rgb, rMean.rgb + rSig.rgb * 2.2 + 0.06);
            outMeta.z = lumM1 * (1.0 / 9.0);
            outMeta.w = lumM2 * (1.0 / 9.0);
         }
#endif
      }
      uOut[id.xy] = outVal;
#if DUAL_CHANNEL
      uOut2[id.xy] = outVal2;
      uOutGiMeta[id.xy] = outGiMeta;
      uOutDyn[id.xy] = outDyn;
#else
      if (isReflMode) uOutMeta[id.xy] = outMeta;
#endif
      return;
   }

   // 13-tap isotropic diamond A-Trous edge-stopping bilateral filter (2x faster than full 5x5 with same +/-2*step radius)
#if !DUAL_CHANNEL
   float reflRough = 0.0;
   float reflContactScale = 1.0;
   float reflSigmaLum = 1.0;
   float centerLum = 0.0;
   bool reflCrossOnly = false;
   bool reflMissCenter = false;
   if (isReflMode)
   {
      float2 cOctA; float cF0A; bool cCharaA; float centerGloss;
      DXR_UnpackHalfNormal(centerGB2, cOctA, cF0A, cCharaA, centerGloss);
      float3 centerWorldNA = normalize(mul(DXR_DecodeNormal(cOctA), (float3x3)mV2W));
      float4 reflMeta = tCurHitT.Load(int3(id.xy, 0));
      if (!all(isfinite(reflMeta))) reflMeta = 0.0;
      float smoothHitT = abs(reflMeta.x);
      float histLen = reflMeta.y;
      float variance = max(reflMeta.w - reflMeta.z * reflMeta.z, 0.0);
      float cFrostedA = 0.0;
      reflRough = DXR_EffectiveRoughness(centerWorldNA, centerGloss, cF0A, cCharaA, cFrostedA);
      // Skip zero-alpha pixels on converged/mirror surfaces; on disoccluded rough lobes (histLen < 4),
      // keep center (0.0) in the weighted A-Trous average so sparse 1-spp hits on outdoor sky-miss floors
      // never explode 81x into solid 18x18 dark blocks while indoor miss holes still fill smoothly!
      if (centerVal.a <= 1e-4)
      {
         if (histLen >= 4.0 || reflRough <= 0.06)
         {
            uOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
            return;
         }
         reflMissCenter = true;
      }
      // Mirror-smooth glass & water (reflRough < 0.08) stay razor-crisp by skipping wide step 3 A-Trous pass!
      if (reflRough < 0.08 && stepSize >= 2)
      {
         uOut[id.xy] = centerVal;
         return;
      }
      // Contact-hardening roughness scale (NRD ReBLUR): keep reflections near contact (shoes/hands, hitT < 25 cm) sharp,
      // while letting frosted classroom glass & waxed linoleum run full 3-pass (1,2,4) A-Trous for creamy noise-free satin diffusion!
      reflContactScale = lerp(smoothstep(10.0, 125.0, smoothHitT), smoothstep(10.0, 90.0, smoothHitT), cFrostedA);
      if (stepSize >= 4 && cFrostedA < 0.25 && reflRough * reflContactScale < 0.14 && histLen > 6.0)
      {
         uOut[id.xy] = centerVal;
         return;
      }
      reflCrossOnly = (stepSize >= 4 && cFrostedA < 0.25 && reflRough < 0.22 && histLen > 8.0);
      centerLum = dot(max(centerVal.rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
      float disoccBoost = lerp(2.1, 1.0, saturate(histLen * 0.22));
      reflSigmaLum = (sqrt(variance) * 2.6 + 0.035 + reflRough * 0.24) * disoccBoost;
   }
#endif
   float3 centerN = DXR_DecodeNormal(centerGB2.xy);
   // Exact monotonic 3-pass binomial A-Trous weights (Steps 1, 2, 4 -> ripple-free 15x15 half-res = 30x30 4K Gaussian bell!)
   static const float kW[3] = { 1.0, 0.60, 0.25 };
   float4 sum = centerVal;
   float wSum = 1.0;
#if DUAL_CHANNEL
   float4 sum2 = centerVal2;
   // Dedicated tight contact-AO accumulator for gi.a (5-52 cm crevices: zero fuzzy book/poster halos!).
   // Macro 10m directional room/sky occlusion (tCurrent2.w = sunDirAO) rides the full plane/normal/ID-stopped wGeo pyramid
   // in sum2.w so flat shaded hallway walls stay velvety smooth both standing still and running!
   float sumAO = centerVal.a;
   float wSumAO = 1.0;
#endif
   float camDist = length(centerPos - vEye.xyz);
   // Tighter plane-stopping tolerance in DUAL_CHANNEL (RTGI/RTAO) prevents 1-2 cm floating wall posters & desk books from smearing halos;
   // Confidence-guided blur relaxes kernel behind disoccluded/moving characters (low > 0) for smooth localized softness!
#if DUAL_CHANNEL
   float giHistLen = tPrevGiMeta.Load(int3(id.xy, 0)).w;
   float giDynR = tCurDyn.Load(int3(id.xy, 0)).x;
   float giLowConf = max(1.0 - saturate(giHistLen / 18.0), giDynR * 0.75);
   float planeTol = max(camDist * 0.0018, 0.45) * lerp(1.0, 1.5, giLowConf);
#else
   float planeTol = max(camDist * 0.008, 2.5);
#endif
   float negInvPlaneTol = -1.44269504 / planeTol;
   float3 centerWorldN = normalize(mul(centerN, (float3x3)mV2W));
   const DXR_ClipPlane centerPlane = DXR_MakeClipPlane(int2(id.xy), uv, centerDepth, centerPos, centerWorldN);

#if !DUAL_CHANNEL
   // RT Shadows: the filter is as wide as the penumbra of the closest blocker around. A lit pixel has none of its own (it stores 1.0, the
   // furthest), so next to a crisp contact shadow it would take in the shadow with the widest filter. Only neighbours on the same surface count
   float blockerDist = saturate(centerVal.g);
   if (!isReflMode)
   {
      [unroll] for (int by = -1; by <= 1; by++)
      [unroll] for (int bx = -1; bx <= 1; bx++)
      {
         if (bx == 0 && by == 0) continue;
         int2 bp = clamp(int2(id.xy) + int2(bx, by) * stepSize, int2(0, 0), int2(rtDim) - 1);
         float bd = tHalfDepth.Load(int3(bp, 0));
         float bDist = tCurrent.Load(int3(bp, 0)).g;
         if (bd >= 0.99999 || !isfinite(bDist)) continue;
         if (DXR_ClipPlaneDist(bp, bd, centerPlane) <= planeTol)
            blockerDist = min(blockerDist, saturate(bDist));
      }
   }
#endif

#if DUAL_CHANNEL
   // DUAL_CHANNEL 3-pass 3x3 A-Trous pyramid (Step 1 LDS + Step 2 + Step 4 -> monotonic 15x15 half-res = 30x30 4K px bell, ZERO grid ripple!):
   //  - Character-ID stop prevents floor/wall GI from bleeding across character shoes & silhouettes
   //  - Full 8 neighbors across all 3 passes eliminate checkerboard/cross artifacts on shaded hallway walls and running characters!
   bool centerIsCharaA = (centerGB2.z >= 0.5);
   [unroll] for (int dy = -1; dy <= 1; dy++)
   [unroll] for (int dx = -1; dx <= 1; dx++)
   {
      int manh = abs(dx) + abs(dy);
      if (manh == 0) continue;
      int2 sp = int2(id.xy) + int2(dx, dy) * stepSize;
      if (any(sp < 0) || any(sp >= int2(rtDim))) continue;

      float sd;
      float2 sOct;
      bool sIsChara;
      float4 sVal;
      float4 sVal2;
      if (useStep1LDS)
      {
         int ly = int(gtid.y) + 1 + dy;
         int lx = int(gtid.x) + 1 + dx;
         float sdRaw = gsDepth[ly][lx];
         sIsChara = (sdRaw < 0.0);
         sd = abs(sdRaw);
         if (sd >= 0.99999 || sIsChara != centerIsCharaA) continue;
         sOct = gsDyn[ly][lx];
      }
      else
      {
         sd = tHalfDepth.Load(int3(sp, 0));
         if (sd >= 0.99999) continue;
         float4 sGB = tHalfNormal.Load(int3(sp, 0));
         sIsChara = (sGB.z >= 0.5);
         if (sIsChara != centerIsCharaA) continue;
         sOct = sGB.xy;
      }

      float3 sN = DXR_DecodeNormal(sOct);
      float nDot = saturate(dot(centerN, sN));
      float n2 = nDot * nDot;
      float n4 = n2 * n2;
      float n8 = n4 * n4;
      float wN = n8 * n8;
      float planeDist = DXR_ClipPlaneDist(sp, sd, centerPlane);
      float wZ = exp2(planeDist * negInvPlaneTol);
      float wGeo = kW[abs(dx)] * kW[abs(dy)] * wN * wZ;
      if (wGeo < 1e-4) continue;
      if (useStep1LDS)
      {
         int ly = int(gtid.y) + 1 + dy;
         int lx = int(gtid.x) + 1 + dx;
         sVal = gsCur[ly][lx];
         sVal2 = gsCur2[ly][lx];
      }
      else
      {
         sVal = tCurrent.Load(int3(sp, 0));
         if (!all(isfinite(sVal))) continue;
         sVal2 = tCurrent2.Load(int3(sp, 0));
         if (!all(isfinite(sVal2))) sVal2 = centerVal2;
      }
      sum += sVal * wGeo;
      sum2 += sVal2 * wGeo;
      // Confidence-guided contact RTAO kernel (gi.a only; macro sunDirAO in sum2.w uses full wGeo above!):
      // stays crisp on converged static crevices (Step 1 3x3 + Step 2 cross) and expands across Step 4 on disoccluded/running surfaces!
      bool allowAoTap = (stepSize <= 1) || (manh == 1 && stepSize <= 2) || (giLowConf > 0.04);
      if (allowAoTap)
      {
         float kSpatial = kW[abs(dx)] * kW[abs(dy)];
         float kBaseAO = (stepSize <= 1) ? ((manh == 1) ? 0.48 : 0.22) : ((manh == 1 && stepSize <= 2) ? 0.24 : 0.0);
         float kAO = lerp(kBaseAO, kSpatial, giLowConf);
         float valExp = lerp(3.4, 0.55, giLowConf);
         float wValAO = exp2(abs(sVal.a - centerVal.a) * (-valExp * 1.44269504));
         float wAO = kAO * wN * wZ * wValAO;
         sumAO += sVal.a * wAO;
         wSumAO += wAO;
      }
      wSum += wGeo;
   }
#else
   // 3x3 A-Trous kernel for Reflections & Shadows (2-pass Step 1 + Step 3; 4-tap cardinal cross on converged semi-glossy pixels at Step 3!)
   [unroll] for (int dy = -1; dy <= 1; dy++)
   [unroll] for (int dx = -1; dx <= 1; dx++)
   {
      int manh = abs(dx) + abs(dy);
      if (manh == 0) continue;
      if (reflCrossOnly && manh > 1) continue;
      int2 sp = int2(id.xy) + int2(dx, dy) * stepSize;
      if (any(sp < 0) || any(sp >= int2(rtDim))) continue;

      float sd = tHalfDepth.Load(int3(sp, 0));
      if (sd >= 0.99999) continue;

      float4 sGB2 = tHalfNormal.Load(int3(sp, 0));
      float3 sN = DXR_DecodeNormal(sGB2.xy);
      float nDot = saturate(dot(centerN, sN));
      float n2 = nDot * nDot;
      float n4 = n2 * n2;
      float n8 = n4 * n4;
      float wN = n8 * n8;
      float planeDist = DXR_ClipPlaneDist(sp, sd, centerPlane);
      float wZ = exp2(planeDist * negInvPlaneTol);
      float wGloss = isReflMode ? (sGB2.w >= 0.025 ? exp2(abs(centerGB2.w - sGB2.w) * (-18.0 * 1.44269504)) : 0.0) : 1.0;
      // Skip 16-byte RGBA16F signal loads across depth/normal/gloss discontinuities where weight is negligible
      float wGeo = kW[abs(dx)] * kW[abs(dy)] * wN * wZ * wGloss;
      if (wGeo < 1e-4) continue;
      float4 sVal = tCurrent.Load(int3(sp, 0));
      if (!all(isfinite(sVal))) continue;
      float wLum = 1.0;
      if (isReflMode)
      {
         float radialAtten = (stepSize >= 2) ? lerp(0.18, 1.0, reflRough * reflContactScale) : 1.0;
         if (reflMissCenter)
         {
            // Keep center (0) and zero-alpha neighbors in wSum so sky-miss hit probability stays unbiased
            wLum = radialAtten;
         }
         else
         {
            float sLum = dot(max(sVal.rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
            // SVGF variance-guided luminance edge-stopping + ReBLUR contact-hardening radial attenuation
            wLum = exp2(abs(sLum - centerLum) * (-1.44269504 / max(reflSigmaLum, 1e-4))) * radialAtten;
         }
      }
      else
      {
         // Blocker-distance-sized RT Shadow A-Trous: keeps contact shadows (shoes/legs, blockerDist < 0.08) razor crisp
         // while smoothing distant tree/window penumbras (blockerDist > 0.25) cleanly!
         float blockerT = smoothstep(0.04, 0.24, blockerDist);
         float penumbraAtten = (stepSize >= 2) ? lerp(0.08, 1.0, blockerT) : lerp(0.35, 1.0, blockerT);
         wLum = penumbraAtten * exp2(abs(sVal.r - centerVal.r) * (-1.6 * 1.44269504));
      }
      float w = wGeo * wLum;
      sum += sVal * w;
      wSum += w;
   }
#endif

   float invW = 1.0 / max(wSum, 1e-5);
#if DUAL_CHANNEL
   float invWAO = 1.0 / max(wSumAO, 1e-5);
   uOut[id.xy] = float4((sum * invW).rgb, saturate(sumAO * invWAO));
   uOut2[id.xy] = float4((sum2 * invW).xyz, saturate(sum2.w * invW));
#else
   uOut[id.xy] = (wSum > 1e-5) ? (sum * invW) : float4(0.0, 0.0, 0.0, 0.0);
#endif
}
