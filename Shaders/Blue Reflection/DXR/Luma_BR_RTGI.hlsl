// DXR 1.1 Inline Ray Traced Global Illumination + True Geometric RTAO (SM 6.5)
// Traces cosine-weighted hemisphere diffuse rays against the full 3D TLAS (including off-screen sunlit walls/floors/windows)
// to produce physically grounded zero-halo RTAO (alpha) and 1-bounce pastel RTGI color bleed (rgb) into ds-cll_t9.
#define DXR_USE_BINDLESS
#include "Luma_BR_DXR_Common.hlsli"

RaytracingAccelerationStructure gTLAS : register(t0);
Texture2D<float>  tHalfDepth  : register(t1); // Half-res depth (1:1 with rtDim)
Texture2D<float4> tHalfNormal : register(t2); // Half-res packed guide (octN.xy, f0Max+isChara, gloss)
Texture2D<float4> tPrevScene  : register(t3); // Previous frame half-res R11G11B10F lit scene color (8x smaller in L2!)
StructuredBuffer<DXRInstanceMeta> tInstMeta : register(t4);
// t5 is free
StructuredBuffer<DXRTriAttr>      tTriAttr  : register(t6);
Texture2D<float>  tPrevHalfDepth  : register(t7); // Half-res previous-frame GI depth (1:1 with tPrevScene)
Texture2D<float4> tPrevHalfNormal : register(t8); // Half-res previous-frame GI packed guide (octN.xy, f0Max+isChara, gloss)
StructuredBuffer<DXRSubmeshMeta> tDynSubmeshes : register(t9); // Dynamic Slot 0 submeshes (bit 2 = true character vs swaying foliage)

RWTexture2D<float4> uGIOut    : register(u0); // rgb = 1-bounce indirect radiance, a = geometric RTAO visibility (1=open, 0=occluded)
RWTexture2D<float4> uGIDirOut : register(u1); // xyz = world-space dominant bounce / geometric bent-normal dir (len = anisotropy), w = sun/sky directional RTAO visibility
RWTexture2D<float2> uGIDynOut : register(u2); // r = character influence mask, g = white-character bounce luminance share

float3 DXR_SoftClampLight(float3 c, float knee)
{
   c = max(c, 0.0);
   float lum = dot(c, float3(0.2126, 0.7152, 0.0722));
   if (lum <= knee) return c;
   float mapped = knee + (lum - knee) / (1.0 + (lum - knee) * 0.65);
   return c * (min(mapped, knee * 1.85) / max(lum, 1e-4));
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
   uint2 rtDim = uint2(screenSize.zw);
   if (any(id.xy >= rtDim)) return;

   float depth = tHalfDepth.Load(int3(id.xy, 0));
   if (depth >= 0.99999)
   {
      uGIOut[id.xy] = float4(0.0, 0.0, 0.0, 1.0);
      uGIDirOut[id.xy] = float4(0.0, 0.0, 0.0, 1.0);
      uGIDynOut[id.xy] = float2(0.0, 0.0);
      return;
   }

   float2 uv = DXR_PixelUV(float2(id.xy));
   float3 worldPos = DXR_WorldPos(uv, depth);
   float camDist = length(worldPos - vEye.xyz);
   if (camDist > 12000.0)
   {
      uGIOut[id.xy] = float4(0.0, 0.0, 0.0, 1.0);
      uGIDirOut[id.xy] = float4(0.0, 0.0, 0.0, 1.0);
      uGIDynOut[id.xy] = float2(0.0, 0.0);
      return;
   }
   float farFade = 1.0 - smoothstep(8500.0, 12000.0, camDist);

   float2 octN; float f0Max; bool isChara; float gloss;
   DXR_UnpackHalfNormal(tHalfNormal.Load(int3(id.xy, 0)), octN, f0Max, isChara, gloss);
   float3 viewN = DXR_DecodeNormal(octN);
   float3 worldN = normalize(mul(viewN, (float3x3)mV2W));

   float originBias = clamp(camDist * 0.0018, 0.55, 24.0);
   float3 origin = worldPos + worldN * originBias;

   uint frameIdx = uint(litCol0.w);
   // Full 4 spp on history-reset frames (cuts/floor changes) so frame 0 starts noise-free;
   // steady-state: 2 antithetic-stratified rays (+ shared far leg + sun reservoir ray) across all rooms/hallways/arenas (<45 m),
   // dropping to 1 spp only on distant (>45 m) exterior scenery.
   uint spp = clamp(uint(jitterAndMisc.w), 1u, 4u);
   if (jitterAndMisc.z > 0.5 && !isChara && camDist > 4500.0) spp = 1u;
   float sunLen2 = dot(litDir0.xyz, litDir0.xyz);
   float3 sunDir = sunLen2 > 1e-6 ? (-litDir0.xyz * rsqrt(sunLen2)) : float3(0.0, 1.0, 0.0);
   float sunLum = dot(max(litCol0.rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
   float sunStrength = smoothstep(0.08, 0.65, sunLum);
   // Primary directional AO axis: follows live sun direction when sun is active, softly leaning toward sky zenith (+Y) in dim/overcast scenes
   float3 keyAoRaw = lerp(float3(0.0, 1.0, 0.0), sunDir, 0.25 + 0.75 * sunStrength);
   float keyAoLen2 = dot(keyAoRaw, keyAoRaw);
   float3 keyAoDir = keyAoLen2 > 1e-5 ? (keyAoRaw * rsqrt(keyAoLen2)) : sunDir;
   // Softly limit ultra-bright HDR combat/outdoor directional lights while preserving crisp sunlit bounce directionality
   float3 bounceSunCol = DXR_SoftClampLight(litCol0.rgb, 2.10);
   float3 bounceFillCol = DXR_SoftClampLight(litCol1.rgb, 1.30);
   int2 fullDim = max(int2(screenSize.xy), int2(1, 1));

   float3 giSum = 0.0;
   float3 dirSum = 0.0;
   float dirWSum = 0.0;
   float3 bentSum = 0.0;
   float bentWSum = 0.0;
   float aoSum = 0.0;
   float sunAoSum = 0.0;
   float sunAoWSum = 0.0;
   float dynOccSum = 0.0;
   float charWhiteLumSum = 0.0;
   float totLumSum = 0.0;

   // Off-screen bounce sunlight: every sample adds its unlit part right away and offers "what direct sun would add" to a one-entry reservoir;
   // one sun ray per pixel then decides it (see below the loop).
   float sunPickSum = 0.0;
   float sunPickRnd = DXR_Rand2(id.xy, frameIdx, 61u).x;
   float3 sunPickPos = 0.0;
   float3 sunPickRad = 0.0;
   float4 sunPickDir = 0.0; // xyz = ray direction, w = direction weight the sun adds
   float2 sunPickLum = 0.0; // x = luminance, y = white character luminance

   // When spp >= 2, split rays into near (0..1000) + 1 shared far leg (1000..2200) to amortize distant forest traversal.
   // When spp == 1, trace 0..2000 in ONE single TraceRayInline (zero second TLAS traversal!).
   const bool useSplitLeg = (spp >= 2u);
   const float nearTMax = useSplitLeg ? 1000.0 : 2000.0;
   const float nearTMin = clamp(camDist * 0.0008, 0.5, 10.0);
   int insideSolid = -1; // Not looked up yet
   float3 farDir = 0.0;
   float farCount = 0.0;
   float farRnd = DXR_Rand2(id.xy, frameIdx, 67u).x;

   const float2 baseRnd = DXR_Rand2(id.xy, frameIdx, 31u);
   const uint loopEnd = useSplitLeg ? spp : (spp - 1u);
   [loop] for (uint s = 0; s <= loopEnd; s++)
   {
      const bool farLeg = useSplitLeg && (s == spp);
      if (farLeg && farCount < 0.5) break;
      const float w = farLeg ? farCount : 1.0; // How many samples this leg stands for
      // Antithetic azimuthal + complementary elevation stratification: for 2 spp, ray 1 always probes the opposite
      // half of the room (phi + pi) and complementary zenith band, cutting sunlit-hallway variance >2x with 1 fewer hash!
      float2 rnd = baseRnd;
      if (!farLeg && spp == 2u && s == 1u)
         rnd = frac(baseRnd + float2(0.5, 0.5));
      else if (!farLeg && spp >= 4u)
         rnd = frac(baseRnd + float2(0.25 * float(s), 0.5 * float(s & 1u) + 0.25 * float(s >> 1u)));
      else if (!farLeg && s > 0u)
         rnd = DXR_Rand2(id.xy, frameIdx, s + 31u);
      float3 dir = farLeg ? farDir : DXR_SampleCosineHemisphere(rnd, worldN);

      RayDesc ray;
      ray.Origin = origin;
      ray.Direction = dir;
      ray.TMin = farLeg ? nearTMax : nearTMin;
      ray.TMax = farLeg ? 2200.0 : nearTMax;

      // Solid static geometry (~95%) is hardware-opaque and never enters the loop. Leaf and fence cards are alpha-tested, at a coarse
      // mip because a bounce ray stands for a wide cone; characters only get their self-overlap filtering there.
      bool hit = false;
      bool hitFront = true;
      float hitT = 0.0;
      uint instID = 0u;
      uint primID = 0u;
      float2 hitBary = 0.0;
      {
         RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
         q.TraceRayInline(gTLAS, RAY_FLAG_NONE, 0xFF, ray);
         uint alphaTests = 0u;
         // Wide diffuse hemisphere cones through dense forest canopies saturate quickly; 12 leaf cards is >99% solid canopy
         const uint kGiMaxAlphaTests = 12u;
         while (q.Proceed())
         {
            if (alphaTests >= kGiMaxAlphaTests)
            {
               q.Abort(); // Keeps the closest hit so far
               break;
            }
            if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
            float ct = q.CandidateTriangleRayT();
            uint cInst = q.CandidateInstanceID();
            // Skip tight character cloth/body self-overlaps (sailor blouse hem/sleeves/Reflector ruffles over inner torso)
            if (isChara && (ct < 14.0 || !q.CandidateTriangleFrontFace()) && tInstMeta[cInst].albedoAndFlags.a > 0.5) continue;
            if (DXR_CandidateIsSolid(tInstMeta, tTriAttr, tDynSubmeshes, cInst, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), DXR_CutoutMip(ct, 0.03, 3.0), alphaTests))
               q.CommitNonOpaqueTriangleHit();
         }
         if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
         {
            hit = true;
            hitFront = q.CommittedTriangleFrontFace();
            hitT = q.CommittedRayT();
            instID = q.CommittedInstanceID();
            primID = q.CommittedPrimitiveIndex();
            hitBary = q.CommittedTriangleBarycentrics();
         }
      }

      float keyAlign = saturate(dot(dir, keyAoDir) * 0.55 + 0.45);
      float skyAlign = saturate(dir.y * 0.30 + 0.70);
      float wDirAO = lerp(0.06, 1.0, keyAlign * keyAlign * keyAlign) * skyAlign;

      if (!hit && !farLeg && useSplitLeg)
      {
         // Open for at least 1000 units: unoccluded. Its light comes from the far leg
         aoSum += 1.0;
         sunAoSum += wDirAO;
         sunAoWSum += wDirAO;
         bentSum += dir;
         bentWSum += 1.0;
         farCount += 1.0;
         float pick = 1.0 / farCount;
         if (farRnd < pick)
         {
            farDir = dir;
            farRnd /= pick;
         }
         else
         {
            farRnd = (farRnd - pick) / (1.0 - pick);
         }
         continue;
      }

      if (hit)
      {
         // Horizon elevation & short-range backface guard:
         //  - Grazing rays (<13 deg off a wall) hitting thin pinned notice-board papers/decals produce zero halo
         //  - Close backface hits (<16..34 cm) ignore single-sided floating paper quads while preserving chair seats (45 cm) & desks (72 cm)
         float nDotDir = saturate(dot(dir, worldN));
         float horizonW = smoothstep(0.22, 0.50, nDotDir);
         // An object that nearly touches the surface: "originBias" and "TMin" can start the ray inside of it, and all it sees are the backs of its far
         // side. Looking back at the surface tells that from floating paper: it shows the back of the solid's near side, but the front of a paper.
         if (!hitFront && hitT < 34.0 && insideSolid < 0 && !isChara)
         {
            RayDesc back;
            back.Origin = origin + worldN * nearTMin;
            back.Direction = -worldN;
            back.TMin = 0.0;
            back.TMax = nearTMin + originBias * 0.9; // Ends before the surface itself
            RayQuery<RAY_FLAG_CULL_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> bq;
            bq.TraceRayInline(gTLAS, RAY_FLAG_NONE, 0xFF, back);
            bq.Proceed();
            insideSolid = (bq.CommittedStatus() == COMMITTED_TRIANGLE_HIT && !bq.CommittedTriangleFrontFace()) ? 1 : 0;
         }
         const bool contact = !hitFront && hitT < 34.0 && insideSolid == 1;
         const float aoT = contact ? 0.0 : hitT; // The near side is what covers the surface
         float backfaceAtten = (hitFront || contact) ? 1.0 : smoothstep(16.0, 34.0, hitT);
         // Contact + local room AO (5..160 cm) goes to gi.a (GBuffer0.a -> affects direct sun too, so keep it tight so sunbeams stay crisp!).
         // Full three-scale contact + room + macro sky-enclosure occlusion (5..1000 cm) goes to sunDirAO (t9.rgb ambientScale ONLY ->
         // genuinely removes flat ambient in corners, ceilings, undersides, overhangs, and deep hallways without dimming direct sunlight!).
         float occFine = pow(1.0 - smoothstep(5.0, 52.0, aoT), 1.50) * horizonW * backfaceAtten * 0.82;
         float occLocal = (1.0 - smoothstep(45.0, 160.0, hitT)) * 0.34 * smoothstep(0.14, 0.34, nDotDir);
         float occ = saturate(max(occFine, occLocal));
         float vis = 1.0 - occ;
         float occDirFine = pow(1.0 - smoothstep(6.0, 115.0, aoT), 1.35) * horizonW * backfaceAtten * 0.90;
         float occDirRoom = pow(1.0 - smoothstep(45.0, 340.0, hitT), 1.15) * 0.62 * smoothstep(0.12, 0.34, nDotDir);
         float occDirMacro = (1.0 - smoothstep(220.0, 1000.0, hitT)) * 0.46 * smoothstep(0.10, 0.30, nDotDir);
         float visDir = 1.0 - saturate(max(occDirFine, max(occDirRoom, occDirMacro)));
         if (!farLeg)
         {
            aoSum += vis;
            sunAoSum += visDir * wDirAO;
            sunAoWSum += wDirAO;
            bentSum += dir * vis;
            bentWSum += vis;
         }

         DXRInstanceMeta hitMeta = tInstMeta[instID];
         bool hitIsDynSlot = hitMeta.albedoAndFlags.a > 0.5;
         bool hitIsTrueChara = false;
         if (hitIsDynSlot)
         {
            uint subStart = hitMeta.geoInfo.x;
            uint subCount = hitMeta.geoInfo.y;
            if (subCount > 0u && subStart < 1024u)
            {
               uint lo = subStart;
               uint hi = min(subStart + subCount, 1024u);
               [loop] for (uint iter = 0u; iter < 11u && lo < hi; iter++)
               {
                  uint mid = (lo + hi) >> 1u;
                  DXRSubmeshMeta cand = tDynSubmeshes[mid];
                  if (primID < cand.firstTri) hi = mid;
                  else if (primID >= cand.endTri) lo = mid + 1u;
                  else { hitIsTrueChara = ((cand.flags & 4u) != 0u); break; }
               }
            }
            else
            {
               hitIsTrueChara = true;
            }
         }

         float nearAtten = smoothstep(2.5, 11.0, hitT);
         float distAtten = (1.0 - smoothstep(550.0, 2400.0, hitT)) * nearAtten;
         if (hitIsTrueChara)
            dynOccSum += max(occ, 0.5 * distAtten) * w;
         if (distAtten <= 0.002) continue;

         float3 hitPos = origin + dir * hitT;
         bool hitIsChara = hitIsTrueChara;
         float3 prevRad = 0.0;
         float prevWeight = 0.0;

         // Sample previous frame's half-res post-VFX HDR scene with per-tap plane-distance, facing-normal, and character-ID validation!
         if (jitterAndMisc.z > 0.5)
         {
            float4 prevClip = mul(float4(hitPos, 1.0), mPrevW2P);
            if (prevClip.w > 0.01)
            {
               float3 pndc = prevClip.xyz / prevClip.w;
               float2 puv = float2(pndc.x * 0.5 + 0.5, 0.5 - pndc.y * 0.5);
               if (all(puv > 0.003) && all(puv < 0.997) && pndc.z > 0.0 && pndc.z < 0.99999)
               {
                  float2 pRt = DXR_FullUVToRtUV(puv, prevJitterMisc.xy) * screenSize.zw - 0.5;
                  int2 b = int2(floor(pRt));
                  float2 f = pRt - floor(pRt);
                  float4 tw = float4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y);
                  float hitCamDist = length(hitPos - vEye.xyz);
                  float planeTol = hitIsChara ? 12.0 : max(1.5, 0.004 * hitCamDist);
                  float3 radSum = 0.0;
                  float wSum = 0.0;
                  [unroll] for (int ti = 0; ti < 4; ti++)
                  {
                     int2 q = b + int2(ti & 1, ti >> 1);
                     if (any(q < 0) || any(q >= int2(rtDim))) continue;
                     float pz = tPrevHalfDepth.Load(int3(q, 0));
                     if (pz >= 0.99999) continue;
                     float4 pg = tPrevHalfNormal.Load(int3(q, 0));
                     if ((pg.z >= 0.5) != hitIsChara) continue;
                     float3 Nq = normalize(mul(DXR_DecodeNormal(pg.xy), (float3x3)mPrevV2W));
                     if (dot(Nq, -dir) <= 0.05) continue;
                     float3 Pq = DXR_PrevWorldPos(DXR_PixelUV(float2(q)), pz);
                     if (abs(dot(hitPos - Pq, Nq)) < planeTol)
                     {
                        float3 sCol = max(tPrevScene.Load(int3(q, 0)).rgb, 0.0);
                        if (all(isfinite(sCol)))
                        {
                           radSum += sCol * tw[ti];
                           wSum += tw[ti];
                        }
                     }
                  }
                  if (wSum > 0.05)
                  {
                     float edgeDist = min(min(puv.x, 1.0 - puv.x), min(puv.y, 1.0 - puv.y));
                     float prevRamp = (prevJitterMisc.z > 0.001) ? saturate(prevJitterMisc.z) : 1.0;
                     prevWeight = smoothstep(0.003, 0.04, edgeDist) * saturate(wSum) * prevRamp;
                     if (prevWeight >= 0.97) prevWeight = 1.0;
                     prevRad = radSum / wSum;
                     float lum = dot(prevRad, float3(0.2126, 0.7152, 0.0722));
                     float chroma = max(prevRad.r, max(prevRad.g, prevRad.b)) - min(prevRad.r, min(prevRad.g, prevRad.b));
                     float sat = chroma / max(lum, 1e-4);
                     // Only boost true COLORED HDR emissives (crystals, portals, spells, flowers); never boost white flashes or sunlit white dresses/stone!
                     float vivid = smoothstep(0.22, 0.50, sat);
                     // Suppress baseline shaded-wall ambient in prevRad so shaded surfaces don't double-count vanilla t9.rgb or feedback-loop,
                     // while preserving 100% of direct-sunlit bounce & vivid colored emissives!
                     float ambBaseLum = max(dot(ambCol.rgb, float3(0.2126, 0.7152, 0.0722)) * 0.65, 0.095);
                     float bounceExcess = max(lerp(0.10, 1.0, smoothstep(ambBaseLum * 0.85, ambBaseLum * 3.20, lum)), vivid * 0.78);
                     prevRad *= bounceExcess;
                     lum *= bounceExcess;
                     float emissiveBoost = 1.0 + smoothstep(1.15, 4.5, lum) * 0.90 * vivid;
                     prevRad *= emissiveBoost;
                     float lum2 = lum * emissiveBoost;
                     float maxBounce = lerp(2.20, 6.00, vivid);
                     float knee = lerp(0.42, 0.16, vivid);
                     if (lum2 > 1.85)
                     {
                        float softLum = 1.85 + (lum2 - 1.85) / (1.0 + (lum2 - 1.85) * knee);
                        prevRad *= min(softLum, maxBounce) / max(lum2, 1e-4);
                     }
                  }
               }
            }
         }

         float3 offRad = prevRad;
         float3 sunRad = 0.0; // What direct sun adds to this sample if nothing blocks it
         if (prevWeight < 0.995)
         {
            // Off-screen bounce (sunlit floors, windows, walls behind camera): sample coarse mip 4 bindless diffuse texture + 1-ray hardware sun visibility
            float3 albedo = hitMeta.albedoAndFlags.rgb;
            if (dot(albedo, albedo) < 1e-4) albedo = float3(0.52, 0.54, 0.58);
            if (!hitIsChara && hitMeta.geoInfo.x != 0xFFFFFFFFu && (hitMeta.geoInfo.z & 1u) != 0u && hitMeta.geoInfo.y > 0u && hitMeta.geoInfo.y < 1024u)
            {
               DXRTriAttr tri = tTriAttr[hitMeta.geoInfo.x + primID];
               float w0 = 1.0 - hitBary.x - hitBary.y;
               float2 hitTexUV = tri.uv0 * w0 + tri.uv1 * hitBary.x + tri.uv2 * hitBary.y;
               albedo = DXR_SampleBindlessAlbedo(hitMeta.geoInfo.y, hitTexUV, 4.0, albedo);
            }

            offRad = albedo * (ambCol.rgb * 0.14 + bounceFillCol * 0.08);
            sunRad = albedo * (bounceSunCol * (0.78 * (1.0 - prevWeight) * distAtten));
         }

         float3 bounceRad = lerp(offRad, prevRad, prevWeight);
         float3 rayRad = bounceRad * distAtten;
         giSum += rayRad * w;
         float rayLum = dot(max(rayRad, 0.0), float3(0.2126, 0.7152, 0.0722));
         totLumSum += rayLum * w;
         float whiteLum = 0.0;
         if (hitIsTrueChara)
         {
            float bLum = dot(max(bounceRad, 0.0), float3(0.2126, 0.7152, 0.0722));
            float bChroma = max(bounceRad.r, max(bounceRad.g, bounceRad.b)) - min(bounceRad.r, min(bounceRad.g, bounceRad.b));
            float bVivid = smoothstep(0.18, 0.45, bChroma / max(bLum, 1e-4));
            whiteLum = (1.0 - bVivid) * rayLum;
            charWhiteLumSum += whiteLum * w;
         }
         float dirW = pow(rayLum, 1.35) + 0.005;
         dirSum += dir * (dirW * w);
         dirWSum += dirW * w;

         float sunLum = dot(sunRad, float3(0.2126, 0.7152, 0.0722));
         if (sunLum > 0.0)
         {
            sunPickSum += sunLum * w;
            float pick = sunLum * w / sunPickSum;
            if (sunPickRnd < pick)
            {
               sunPickRnd /= pick;
               float litLum = rayLum + sunLum;
               float litWhite = 0.0;
               if (hitIsTrueChara)
               {
                  float3 litRad = rayRad + sunRad;
                  float litChroma = max(litRad.r, max(litRad.g, litRad.b)) - min(litRad.r, min(litRad.g, litRad.b));
                  litWhite = (1.0 - smoothstep(0.18, 0.45, litChroma / max(litLum, 1e-4))) * litLum;
               }
               sunPickPos = hitPos;
               sunPickRad = sunRad / sunLum;
               sunPickDir = float4(dir, (pow(litLum, 1.35) + 0.005 - dirW) / sunLum);
               sunPickLum = float2(1.0, (litWhite - whiteLum) / sunLum);
            }
            else
            {
               sunPickRnd = (sunPickRnd - pick) / (1.0 - pick);
            }
         }
      }
      else
      {
         // Ray escaped to sky: in single-pass mode (!useSplitLeg), also credit AO & bent normal here since we didn't take the split early-out
         if (!useSplitLeg)
         {
            aoSum += 1.0;
            sunAoSum += wDirAO;
            sunAoWSum += wDirAO;
            bentSum += dir;
            bentWSum += 1.0;
         }
         // Ray escaped through open windows or outdoor sky: vanilla t9.rgb already provides base sky cubemap
         // (modulated by our occlusion in ambientScale), so add only subtle directional sun-horizon glow — no sky double-counting!
         float skyUp = saturate(dir.y * 0.65 + 0.35);
         float sunGlow = pow(saturate(dot(dir, sunDir)), 4.0);
         float3 skyCol = (ambCol.rgb * 0.18 + bounceFillCol * 0.12 + bounceSunCol * (0.30 * sunGlow)) * skyUp;
         float3 rayRad = skyCol * 0.22;
         giSum += rayRad * w;
         float rayLum = dot(max(rayRad, 0.0), float3(0.2126, 0.7152, 0.0722));
         totLumSum += rayLum * w;
         float dirW = pow(rayLum, 1.35) + 0.008;
         dirSum += dir * (dirW * w);
         dirWSum += dirW * w;
      }
   }

   // The sample is picked in proportion to the sunlight it could add, so the pixel gets the same expected value as one sun ray per sample,
   // never exceeds the fully lit sum (no fireflies), and is unchanged when only one sample needs the ray.
   if (sunPickSum > 0.0 && sunLum > 0.02)
   {
      RayDesc sray;
      sray.Origin = sunPickPos + sunDir * 2.0;
      sray.Direction = sunDir;
      sray.TMin = 0.5;
      sray.TMax = 2600.0;
      float sunBlockerT;
      if (!DXR_SunRayBlocked(gTLAS, tInstMeta, tTriAttr, tDynSubmeshes, sray, RAY_FLAG_NONE, 0.008, 3.5, sunBlockerT, 8u))
      {
         giSum += sunPickRad * sunPickSum;
         totLumSum += sunPickSum;
         charWhiteLumSum += sunPickLum.y * sunPickSum;
         dirSum += sunPickDir.xyz * (sunPickDir.w * sunPickSum);
         dirWSum += sunPickDir.w * sunPickSum;
      }
   }

   float ao = lerp(1.0, saturate(aoSum / float(spp)), farFade);
   float sunVisAO = lerp(1.0, saturate(sunAoSum / max(sunAoWSum, 1e-4)), farFade);
   float3 avgGI = giSum / float(spp);
   float3 gi = avgGI * litCol1.w * farFade;
   // Geometric bent-normal fallback: in bright sunlit/glowing rooms follow dominant bounce radiance direction;
   // in shaded corridors & alcoves smoothly fall back to unoccluded geometric bent normal for crisp 4K directional relief!
   float3 bentDir = (bentWSum > 1e-4) ? (bentSum / bentWSum) : (worldN * 0.5);
   float3 radDir = (dirWSum > 1e-4) ? (dirSum / dirWSum) : bentDir;
   float giEnergy = dot(max(avgGI, 0.0), float3(0.2126, 0.7152, 0.0722));
   float radTrust = smoothstep(0.03, 0.25, giEnergy);
   float3 domDir = lerp(bentDir, radDir, radTrust) * farFade;
   uGIOut[id.xy] = float4(gi, ao);
   uGIDirOut[id.xy] = float4(domDir, sunVisAO);
   float dynR = saturate(dynOccSum / float(spp)) * farFade;
   float dynG = saturate(charWhiteLumSum / max(totLumSum, 1e-4)) * farFade;
   uGIDynOut[id.xy] = float2(dynR, dynG);
}
