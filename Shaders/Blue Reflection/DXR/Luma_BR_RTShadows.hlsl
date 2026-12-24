// DXR 1.1 Inline Ray Traced Soft Area-Light Sun Shadows (SM 6.5)
// Produces razor-sharp contact shadows at shoe soles/desk legs and physically smooth distance-widening penumbras
// from distant trees/windows on both environment and characters, with zero cascade seams or shadow-map holes.
#define DXR_USE_BINDLESS
#include "Luma_BR_DXR_Common.hlsli"

RaytracingAccelerationStructure gTLAS : register(t0);
Texture2D<float>  tHalfDepth  : register(t1); // Half-res depth (1:1 with rtDim)
Texture2D<float4> tHalfNormal : register(t2); // Half-res packed guide (octN.xy, f0Max+isChara, gloss)
// For the gaps between leaves and in fences. Only read when prevJitterMisc.z says that they are bound: without them every card is solid
StructuredBuffer<DXRInstanceMeta> tInstMeta     : register(t3);
StructuredBuffer<DXRTriAttr>      tTriAttr      : register(t4);
StructuredBuffer<DXRSubmeshMeta>  tDynSubmeshes : register(t5);

RWTexture2D<float2> uShadowOut : register(u0); // r = visibility (1=lit, 0=shadow), g = normalized blocker dist

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
   uint2 rtDim = uint2(screenSize.zw);
   if (any(id.xy >= rtDim)) return;

   float depth = tHalfDepth.Load(int3(id.xy, 0));
   if (depth >= 0.99999)
   {
      uShadowOut[id.xy] = float2(1.0, 1.0);
      return;
   }

   float2 uv = DXR_PixelUV(float2(id.xy));
   float3 worldPos = DXR_WorldPos(uv, depth);
   float2 octN; float f0Max; bool isChara; float gloss;
   DXR_UnpackHalfNormal(tHalfNormal.Load(int3(id.xy, 0)), octN, f0Max, isChara, gloss);
   float3 viewN = DXR_DecodeNormal(octN);
   float3 worldN = normalize(mul(viewN, (float3x3)mV2W));

   float3 sunDir = normalize(-litDir0.xyz);
   float ndotl = dot(worldN, sunDir);
   if (ndotl <= -0.05 && !isChara)
   {
      uShadowOut[id.xy] = float2(0.0, 0.0);
      return;
   }

   // Physical distance-proportional origin bias prevents self-intersection on curved geometry
   float camDist = length(worldPos - vEye.xyz);
   float originBias = clamp(camDist * 0.0012, 0.35, 3.5);
   float3 origin = worldPos + worldN * originBias + sunDir * (isChara ? 0.45 : 0.25);

   // Physical sun angular radius (tan(0.65 deg) ~ 0.0114) scaled by Shadow Softness slider
   float tanSun = max(litDir0.w * litDir1.w, 0.004);
   uint spp = clamp(uint(jitterAndMisc.w), 1u, 4u);
   uint frameIdx = uint(litCol0.w);
   uint cutoutFlags = (prevJitterMisc.z > 0.5) ? RAY_FLAG_NONE : RAY_FLAG_FORCE_OPAQUE;

   float litSum = 0.0;
   float hitDistSum = 0.0;
   float hitCount = 0.0;

   // Stratified angular sectors across spp samples so static penumbras stay smooth without boiling
   [loop] for (uint s = 0; s < spp; s++)
   {
      float2 rnd = DXR_Rand2(id.xy, frameIdx, s);
      rnd.y = frac((float(s) + rnd.y) / float(spp));
      float3 rayDir = DXR_SampleCone(rnd, sunDir, tanSun);

      RayDesc ray;
      ray.Origin = origin;
      ray.Direction = rayDir;
      ray.TMin = 0.15;
      ray.TMax = 12000.0;

      float blockerT;
      if (DXR_SunRayBlocked(gTLAS, tInstMeta, tTriAttr, tDynSubmeshes, ray, cutoutFlags, 0.0035, 2.0, blockerT))
      {
         hitDistSum += blockerT;
         hitCount += 1.0;
      }
      else
      {
         litSum += 1.0;
      }
   }

   float vis = litSum / float(spp);
   float normHitDist = hitCount > 0.0 ? saturate((hitDistSum / hitCount) / 800.0) : 1.0;
   uShadowOut[id.xy] = float2(vis, normHitDist);
}
