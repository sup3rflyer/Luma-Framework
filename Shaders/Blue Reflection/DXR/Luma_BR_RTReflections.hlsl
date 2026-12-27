// DXR 1.1 Inline Ray Traced Reflections (SM 6.5) — Replaces half-res SSR (0x30BF4818)
// Traces roughness-importance-sampled GGX specular rays against the full 3D TLAS (static stage + skinned characters).
// On-screen hits sample the exact lit Kishida scene color; off-screen / occluded static hits evaluate true textured 3D
// material shading (bindless mipmapped diffuse textures + barycentric UVs + smooth Phong normals + RT sun shadow + hemisphere fill).
#define DXR_USE_BINDLESS
#include "Luma_BR_DXR_Common.hlsli"

RaytracingAccelerationStructure gTLAS : register(t0);
Texture2D<float>  tHalfDepth  : register(t1); // Half-res depth (1:1 with rtDim)
Texture2D<float4> tHalfNormal : register(t2); // Half-res packed guide (octN.xy, f0Max+isChara, gloss)
Texture2D<float4> tSceneColor : register(t3); // 4K lit scene color from ds-cll + dschara-cll
StructuredBuffer<DXRInstanceMeta> tInstMeta     : register(t4);
StructuredBuffer<DXRTriAttr>      tTriAttr      : register(t5);
StructuredBuffer<DXRSubmeshMeta>  tDynSubmeshes : register(t6);
StructuredBuffer<float3>          tSkinVerts    : register(t7);
StructuredBuffer<float3>          tHairVerts    : register(t8);

RWTexture2D<float4> uReflOut  : register(u0); // rgb = reflection radiance, a = hit confidence (0 = miss -> cubemap fallback)
RWTexture2D<float4> uReflHitT : register(u1); // Half-res ReBLUR/SVGF raw metadata: (hitT, hitMask, lum, lum*lum)

float DXR_Hash21(float2 p)
{
   p = frac(p * float2(0.1031, 0.1030));
   p += dot(p, p.yx + 33.33);
   return frac((p.x + p.y) * p.x);
}

// Smooth world-locked value noise for tactile school linoleum vinyl speckles (zero screen-space swimming)
float DXR_ValueNoise2D(float2 p)
{
   float2 i = floor(p);
   float2 f = frac(p);
   float2 u = f * f * (3.0 - 2.0 * f);
   float a = DXR_Hash21(i);
   float b = DXR_Hash21(i + float2(1.0, 0.0));
   float c = DXR_Hash21(i + float2(0.0, 1.0));
   float d = DXR_Hash21(i + float2(1.0, 1.0));
   return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
   uint2 rtDim = uint2(screenSize.zw);
   if (any(id.xy >= rtDim)) return;

   float depth = tHalfDepth.Load(int3(id.xy, 0));
   if (depth >= 0.99999)
   {
      uReflOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
      uReflHitT[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
      return;
   }

   float2 octN; float f0Max; bool isCharaSurf; float gloss;
   DXR_UnpackHalfNormal(tHalfNormal.Load(int3(id.xy, 0)), octN, f0Max, isCharaSurf, gloss);
   // Respect Gust's matte/diffused art direction: skip only true zero-contribution matte surfaces (gloss 0.042..0.06 fades smoothly via matteFade & fresnelFade below!)
   if (gloss < 0.025 || (gloss < 0.042 && f0Max < 0.015))
   {
      uReflOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
      uReflHitT[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
      return;
   }
   // Smooth dielectric fade + continuous roughness from DXR_EffectiveRoughness (computed above after worldN)

   float2 uv = DXR_PixelUV(float2(id.xy));
   float3 worldPos = DXR_WorldPos(uv, depth);
   float camDist = length(worldPos - vEye.xyz);
   float3 viewN = DXR_DecodeNormal(octN);
   float3 worldN = normalize(mul(viewN, (float3x3)mV2W));
   float frostedW = 0.0;
   float roughness = DXR_EffectiveRoughness(worldN, gloss, f0Max, isCharaSurf, frostedW);
   // Flooded Common water/rivers write high gloss (>= 0.85) with upward-facing normals; give them far horizon reach!
   // Characters never: in battles up to 2.5% of their pixels are that glossy too
   const bool isWater = (!isCharaSurf && gloss >= 0.85 && worldN.y > 0.55);
   // Waxed school linoleum floors write gloss ~0.051, f0 ~0.106, upward normal -> continuous weight prevents threshold popping!
   float linoWeight = (!isCharaSurf && !isWater)
      ? smoothstep(0.78, 0.90, worldN.y) * smoothstep(0.025, 0.042, gloss) * (1.0 - smoothstep(0.10, 0.15, gloss)) * smoothstep(0.025, 0.050, f0Max)
      : 0.0;
   const float maxCamDist = isWater ? 100000.0 : 12000.0;
   // Skip distant fogged horizon/mountain backdrop to prevent 24-bit depth-precision self-intersection zebra stripes & save rays
   if (camDist > maxCamDist)
   {
      uReflOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
      uReflHitT[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
      return;
   }
   float farFade = 1.0 - smoothstep(isWater ? 65000.0 : 8500.0, maxCamDist, camDist);

   float3 V = normalize(vEye.xyz - worldPos);
   float ndotv = max(dot(worldN, V), 0.001);

   // Match mrlr's Fresnel reflectance mask without hole-punching textured frosted glass (f0~0.039-0.059, gloss~0.21):
   // Skip dead matte bark/rock/dirt (f0 < 0.012 at weak grazing) as well as non-dielectric matte walls.
   float fresnelMax = lerp(f0Max, max(gloss, f0Max), pow(1.0 - ndotv, 5.0));
   if ((max(f0Max, fresnelMax * 0.32) < 0.024 && gloss < 0.35) || (f0Max < 0.012 && fresnelMax < 0.055 && gloss < 0.30))
   {
      uReflOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
      uReflHitT[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
      return;
   }

   float originBias = clamp(camDist * 0.0018, 0.5, 24.0);
   float3 origin = worldPos + worldN * originBias;

   uint frameIdx = uint(litCol0.w);
   // Full 2 spp on waxed school linoleum & frosted classroom glass doors (the only broad rough lobes prone to 1-spp boiling);
   // 1 spp on exact mirrors/water (deterministic) and on wet Common rocks/crystals/walls where ReBLUR SVGF denoises cleanly.
   const bool need2Spp = !isWater && roughness >= 0.02 && (linoWeight > 0.05 || frostedW > 0.05);
   uint spp = need2Spp ? clamp(uint(jitterAndMisc.w), 1u, 2u) : 1u;
   float3 sunDir = normalize(-litDir0.xyz);
   float3 reflSunCol = litCol0.rgb;
   float sunLum = dot(max(reflSunCol, 0.0), float3(0.2126, 0.7152, 0.0722));
   if (sunLum > 1.8) reflSunCol *= (1.8 + (sunLum - 1.8) / (1.0 + (sunLum - 1.8) * 0.5)) / max(sunLum, 1e-4);
   float3 reflFillCol = min(max(litCol1.rgb, 0.0), 1.5);
   int2 halfDim = max(int2(rtDim), int2(1, 1));
   float rayTMax = isWater ? 120000.0 : min(15000.0, 8000.0 / (0.25 + roughness));

   float3 colorSum = 0.0;
   float hitSum = 0.0;
   float hitTSum = 0.0;
   float rayCount = 0.0; // Without the samples that point into the surface: those say nothing about what is reflected
   bool anyCharaHit = false;

   // World-locked dual-scale vinyl speckle for waxed school linoleum (frosted classroom glass uses pure GGX VNDF for noise-free satin diffusion)
   float3 traceN = worldN;
   float linoSpeckleRough = 0.0;
   if (linoWeight > 0.001)
   {
      float linoNearFade = 1.0 - smoothstep(450.0, 1400.0, camDist);
      float2 wp = worldPos.xz;
      float spFine = DXR_ValueNoise2D(wp * 0.42);  // ~2.4 cm vinyl fleck
      float spMed  = DXR_ValueNoise2D(wp * 0.14 + float2(13.7, 7.3)); // ~7 cm wax mottling
      float spX    = DXR_ValueNoise2D(wp * 0.36 + float2(5.1, 19.4)) - 0.5;
      float spZ    = DXR_ValueNoise2D(wp * 0.36 + float2(29.3, 3.7)) - 0.5;
      linoSpeckleRough = saturate(spFine * 0.65 + spMed * 0.35);
      traceN = normalize(worldN + float3(spX, 0.0, spZ) * (0.020 * linoNearFade * linoWeight));
   }

   const float2 baseRnd = DXR_Rand2(id.xy, frameIdx, 17u);
   [loop] for (uint s = 0; s < spp; s++)
   {
      float2 rnd = (s == 0u) ? baseRnd : frac(baseRnd + float2(0.5, 0.5));
      // Continuous roughness-to-lobe mapping: VNDF squares roughness internally once (never double-square!),
      // so clear glass stays exact mirror while frosted doors (gloss~0.21 -> r=0.48 -> alpha=0.23) get true diffused reflections!
      float baseSampleRough = (roughness < 0.02) ? 0.0 : min(roughness, 0.55);
      float sampleRough = isWater
         ? 0.004
         : lerp(baseSampleRough, lerp(0.11, 0.25, linoSpeckleRough), linoWeight);
      float3 R = (sampleRough <= 0.001)
         ? reflect(-V, traceN)
         : reflect(-V, DXR_SampleGGX_VNDF(rnd, traceN, V, sampleRough));
      if (isWater)
      {
         const float minRy = max(0.03, V.y * 0.30);
         if (R.y < minRy)
         {
            // Flatten steep grazing wave slopes smoothly toward flat-water reflection instead of firing
            // dead-horizontal rays into hidden 600 m horizon backdrop rings.
            float3 flatR = reflect(-V, float3(0.0, 1.0, 0.0));
            float flatT = saturate((minRy - R.y) / max(flatR.y - R.y, 0.05));
            R = normalize(lerp(R, flatR, flatT));
            if (R.y < 0.025) R = normalize(float3(R.x, 0.025, R.z));
         }
      }
      if (dot(R, worldN) <= 0.005) continue;
      rayCount += 1.0;

      RayDesc ray;
      ray.Origin = origin;
      ray.Direction = normalize(R);
      ray.TMin = isWater ? 2.5 : 0.35;
      ray.TMax = rayTMax;

      // ~95% solid static geometry has GEOMETRY_FLAG_OPAQUE (hardware-committed in RT cores);
      // alpha-cutout static foliage (mat_flags bit 3) AND wind-swaying tree foliage in skin_blas (sub.flags bit 1)
      // run the bindless alpha-test loop so sunset sky shines cleanly through individual leaf gaps!
      RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
      q.TraceRayInline(gTLAS, RAY_FLAG_NONE, 0xFF, ray);
      // Candidates don't arrive front to back: clear mirror/water glass keeps 64 cutout tests for crisp hedge silhouettes,
      // while glossy/rough reflection cones saturate quickly through dense forest canopies (24 / 12 tests cuts warp divergence sharply).
      const uint kMaxAlphaTests = (sampleRough < 0.08) ? 64u : (sampleRough < 0.25 ? 24u : 12u);
      uint alphaIters = 0u;
      while (q.Proceed())
      {
         if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
         {
            uint cInst = q.CandidateInstanceID();
            DXRInstanceMeta cMeta = tInstMeta[cInst];
            if (cMeta.albedoAndFlags.a > 0.5)
            {
               // Dynamic Slot 0 (skin_blas): contains both skinned characters AND wind-swaying Courtyard tree foliage!
               uint cPrim = q.CandidatePrimitiveIndex();
               uint subStart = cMeta.geoInfo.x;
               uint subCount = cMeta.geoInfo.y;
               bool foundSub = false;
               DXRSubmeshMeta cSub = (DXRSubmeshMeta)0;
               if (subCount > 0u && subStart < 1024u)
               {
                  uint lo = subStart;
                  uint hi = min(subStart + subCount, 1024u);
                  [loop] for (uint iter = 0u; iter < 11u && lo < hi; iter++)
                  {
                     uint mid = (lo + hi) >> 1u;
                     DXRSubmeshMeta cand = tDynSubmeshes[mid];
                     if (cPrim < cand.firstTri) hi = mid;
                     else if (cPrim >= cand.endTri) lo = mid + 1u;
                     else { cSub = cand; foundSub = true; break; }
                  }
               }
               if (foundSub && (cSub.flags & 2u) != 0u && cSub.triAttrOffset != 0xFFFFFFFFu && cSub.texIndex > 0u && cSub.texIndex < 1024u)
               {
                  if (alphaIters >= kMaxAlphaTests)
                  {
                     q.Abort(); // Keeps the closest hit that was really there. Never commit an untested card: it would show as a solid quad
                     break;
                  }
                  alphaIters++;
                  DXRTriAttr cTri = tTriAttr[cSub.triAttrOffset + (cPrim - cSub.firstTri)];
                  float2 cbary = q.CandidateTriangleBarycentrics();
                  float cw0 = 1.0 - cbary.x - cbary.y;
                  float2 cUV = cTri.uv0 * cw0 + cTri.uv1 * cbary.x + cTri.uv2 * cbary.y;
                  float cutMip = clamp(log2(max(q.CandidateTriangleRayT() * (0.0030 + sampleRough * 0.06), 1.0)), 0.0, 2.5);
                  float cAlpha = gBindlessTex[NonUniformResourceIndex(cSub.texIndex)].SampleLevel(sLinearWrap, cUV, cutMip).a;
                  if (cAlpha >= 0.50)
                     q.CommitNonOpaqueTriangleHit();
               }
               else
               {
                  q.CommitNonOpaqueTriangleHit();
               }
            }
            else if ((cMeta.geoInfo.z & 9u) == 9u && cMeta.geoInfo.x != 0xFFFFFFFFu && cMeta.geoInfo.y > 0u && cMeta.geoInfo.y < 1024u)
            {
               if (alphaIters >= kMaxAlphaTests)
               {
                  q.Abort(); // Keeps the closest hit that was really there. Never commit an untested card: it would show as a solid quad
                  break;
               }
               alphaIters++;
               DXRTriAttr cTri = tTriAttr[cMeta.geoInfo.x + q.CandidatePrimitiveIndex()];
               float2 cbary = q.CandidateTriangleBarycentrics();
               float cw0 = 1.0 - cbary.x - cbary.y;
               float2 cUV = cTri.uv0 * cw0 + cTri.uv1 * cbary.x + cTri.uv2 * cbary.y;
               // Distance- and cone-roughness-scaled mip bias pre-filters sub-pixel distant chain-link/net fences
               // so DLAA sub-pixel jitter never flips mirror-glass fence reflections 0<->1 between wire and sky!
               float cutMip = clamp(log2(max(q.CandidateTriangleRayT() * (0.0035 + sampleRough * 0.06), 1.0)), 0.0, 2.8);
               float cAlpha = gBindlessTex[NonUniformResourceIndex(cMeta.geoInfo.y)].SampleLevel(sLinearWrap, cUV, cutMip).a;
               if (cAlpha >= 0.50)
                  q.CommitNonOpaqueTriangleHit();
            }
            else
            {
               q.CommitNonOpaqueTriangleHit();
            }
         }
      }

      if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
      {
         float hitT = q.CommittedRayT();
         uint instID = q.CommittedInstanceID();
         DXRInstanceMeta metaFull = tInstMeta[instID];
         float4 instMeta = metaFull.albedoAndFlags;
         bool isChara = instMeta.a > 0.5;

         // Keep hitConf high on BOTH solid 3D static walls AND characters on waxed linoleum (0.90) so mrlr NEVER leaks
         // the warm orange-red sunset cubemap (vAmbSpcScl = 1.20, 0.69, 0.60) through Hinako's dark socks/legs!
         float baseCharaGlossFade = isChara ? smoothstep(0.06, 0.16, gloss) : lerp(0.55, 1.0, smoothstep(0.04, 0.16, gloss));
         float charaGlossFade = lerp(baseCharaGlossFade, 0.90, linoWeight);
         float roughFade = isWater
            ? (1.0 - smoothstep(45000.0, 95000.0, hitT))
            : ((1.0 - smoothstep(1800.0, 8000.0, hitT * (0.25 + lerp(roughness, 0.42, linoWeight)))) * charaGlossFade);
         if (roughFade <= 0.001) continue;

         float3 hitPos = origin + ray.Direction * hitT;

         // Smoothly project hit point into current screen space to sample exact Kishida lit radiance when visible & front-facing
         float3 screenRad = 0.0;
         float screenWeight = 0.0;
         float4 clip = mul(float4(hitPos, 1.0), mW2P);
         if (clip.w > 0.01)
         {
            float3 ndc = clip.xyz / clip.w;
            float2 hitUV = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
            float2 jitteredHitUV = hitUV + jitterAndMisc.xy / screenSize.xy;
            if (all(jitteredHitUV > 0.002) && all(jitteredHitUV < 0.998) && ndc.z > 0.0 && ndc.z < 1.0)
            {
               int2 hitPx = clamp(int2(jitteredHitUV * screenSize.zw), int2(0, 0), halfDim - 1);
               float sceneZ = tHalfDepth.Load(int3(hitPx, 0));
               if (sceneZ < 0.99999)
               {
                  float3 screenPos = DXR_WorldPos(jitteredHitUV, sceneZ);
                  float hitCamDist = length(hitPos - vEye.xyz);
                  float worldErr = length(screenPos - hitPos);
                  float errTol = clamp(hitCamDist * 0.035, 8.0, isWater ? 260.0 : 65.0) * (isChara ? 0.5 : 1.0);
                  float errFade = 1.0 - smoothstep(errTol * 0.45, errTol * 1.45, worldErr);

                  // Soft screen-border feathering eliminates hard edge pops on side glass doors & corridors
                  float edgeDist = min(min(jitteredHitUV.x, 1.0 - jitteredHitUV.x), min(jitteredHitUV.y, 1.0 - jitteredHitUV.y));
                  float edgeFade = smoothstep(0.002, 0.045, edgeDist);

                  // Strictly reject back-facing & oblique wrong-side screen pixels; characters use a stricter front-face guard
                  // so back-of-head pixels NEVER mix onto front-of-face mirror rays!
                  float3 screenViewN = DXR_DecodeNormal(tHalfNormal.Load(int3(hitPx, 0)).xy);
                  float3 screenWorldN = normalize(mul(screenViewN, (float3x3)mV2W));
                  float faceDot = dot(screenWorldN, -ray.Direction);
                  float faceFade = isChara ? smoothstep(0.35, 0.65, faceDot) : smoothstep(0.15, 0.45, faceDot);

                  screenWeight = errFade * edgeFade * faceFade;
                  if (screenWeight > 0.001)
                  {
                     float3 rawScreen = tSceneColor.SampleLevel(sLinear, jitteredHitUV, 0).rgb;
                     if (all(isfinite(rawScreen)))
                     {
                        screenRad = max(rawScreen, 0.0);
                        float lum = dot(screenRad, float3(0.2126, 0.7152, 0.0722));
                        if (lum > 6.0) screenRad *= 6.0 / lum;
                        // On smooth/linoleum shaded walls (sampleRough < 0.25 or linoleum), gently cap screen-space mixing so foreground character
                        // occlusion silhouettes can never carve a sharp screen-space cutout onto reflected far walls; rough surfaces (>= 0.25)
                        // blur wide enough that direct screen radiance is spotless and skips the expensive 3D fallback + sun shadow ray!
                        bool hasBindless3D = (!isChara && metaFull.geoInfo.x != 0xFFFFFFFFu && (metaFull.geoInfo.z & 1u) != 0u && metaFull.geoInfo.y > 0u && metaFull.geoInfo.y < 1024u);
                        if (hasBindless3D && (sampleRough < 0.25 || linoWeight > 0.05))
                           screenWeight *= lerp(0.55, 1.0, smoothstep(0.30, 1.10, lum));
                     }
                     else
                     {
                        screenRad = 0.0;
                        screenWeight = 0.0;
                     }
                  }
               }
            }
         }

         float3 fallbackRad = screenRad;
         if (screenWeight < 0.995)
         {
            // Real 3D material shading: bindless mipmapped diffuse texture + barycentric UVs + smooth Phong / deformed normal
            uint4 geoInfo = metaFull.geoInfo;
            float3 albedo = instMeta.rgb;
            if (dot(albedo, albedo) < 1e-4) albedo = float3(0.48, 0.50, 0.54);

            bool hasHitN = false;
            float3 hitWorldN = float3(0.0, 1.0, 0.0);

            if (isChara)
            {
               uint primIdx = q.CommittedPrimitiveIndex();
               uint subStart = geoInfo.x;
               uint subCount = geoInfo.y;
               bool isHair = (geoInfo.z & 4u) != 0u;

               // Binary-search per-frame dynamic character submesh metadata table
               bool foundSub = false;
               DXRSubmeshMeta sub = (DXRSubmeshMeta)0;
               if (subCount > 0u && subStart < 1024u)
               {
                  uint lo = subStart;
                  uint hi = min(subStart + subCount, 1024u);
                  [loop] for (uint iter = 0u; iter < 11u && lo < hi; iter++)
                  {
                     uint mid = (lo + hi) >> 1u;
                     DXRSubmeshMeta cand = tDynSubmeshes[mid];
                     if (primIdx < cand.firstTri) hi = mid;
                     else if (primIdx >= cand.endTri) lo = mid + 1u;
                     else { sub = cand; foundSub = true; break; }
                  }
               }

               if (foundSub)
               {
                  if (dot(sub.albedo, sub.albedo) > 1e-4) albedo = sub.albedo;
                  if (sub.triAttrOffset != 0xFFFFFFFFu && sub.texIndex > 0u && sub.texIndex < 1024u)
                  {
                     DXRTriAttr tri = tTriAttr[sub.triAttrOffset + (primIdx - sub.firstTri)];
                     float2 bary = q.CommittedTriangleBarycentrics();
                     float w0 = 1.0 - bary.x - bary.y;
                     float2 hitTexUV = tri.uv0 * w0 + tri.uv1 * bary.x + tri.uv2 * bary.y;
                     float coneSpread = hitT * max(sampleRough * 0.45, 0.0018);
                     float mip = clamp(log2(max(coneSpread * 0.25, 1.0)), 0.0, 7.0);
                     float4 texSample = gBindlessTex[NonUniformResourceIndex(sub.texIndex)].SampleLevel(sLinearWrap, hitTexUV, mip);
                     float3 col = max(texSample.rgb, 0.0);
                     // Smoothly blend wispy hair/alpha-cutout dark fringes toward sub.albedo rather than turning black
                     float alphaGuard = ((sub.flags & 1u) != 0u) ? (1.0 - smoothstep(0.05, 0.35, texSample.a)) : (1.0 - smoothstep(0.02, 0.15, texSample.a));
                     // Alpha is only opacity for hair and cutouts. On skin it is a mask, 0 around the eyes: the dark lashes there have to stay dark
                     if ((sub.flags & 7u) == 4u) alphaGuard = 0.0;
                     float isDarkMargin = alphaGuard * (1.0 - smoothstep(0.002, 0.04, dot(col, col)));
                     albedo = lerp(col, albedo, isDarkMargin);
                  }
               }

               // Compute exact deformed world-space geometric normal from unpacked skin/hair vertex buffer
               uint vBase = primIdx * 3u;
               float3 v0 = isHair ? tHairVerts[vBase + 0u] : tSkinVerts[vBase + 0u];
               float3 v1 = isHair ? tHairVerts[vBase + 1u] : tSkinVerts[vBase + 1u];
               float3 v2 = isHair ? tHairVerts[vBase + 2u] : tSkinVerts[vBase + 2u];
               float3 gn = cross(v1 - v0, v2 - v0);
               float gn2 = dot(gn, gn);
               if (gn2 > 1e-8)
               {
                  hitWorldN = gn * rsqrt(gn2);
                  if (dot(hitWorldN, -ray.Direction) < 0.0) hitWorldN = -hitWorldN;
                  hasHitN = true;
               }
            }
            else if (geoInfo.x != 0xFFFFFFFFu && (geoInfo.z & 3u) != 0u)
            {
               DXRTriAttr tri = tTriAttr[geoInfo.x + q.CommittedPrimitiveIndex()];
               float2 bary = q.CommittedTriangleBarycentrics();
               float w0 = 1.0 - bary.x - bary.y;

               if ((geoInfo.z & 1u) != 0u && geoInfo.y > 0u && geoInfo.y < 1024u)
               {
                  float2 hitTexUV = tri.uv0 * w0 + tri.uv1 * bary.x + tri.uv2 * bary.y;
                  float coneSpread = hitT * max(sampleRough * 0.45, 0.0018);
                  float mip = clamp(log2(max(coneSpread * 0.25, 1.0)), 0.0, 7.0);
                  albedo = DXR_SampleBindlessAlbedo(geoInfo.y, hitTexUV, mip, albedo);
               }

               if ((geoInfo.z & 2u) != 0u)
               {
                  float3 n0 = DXR_UnpackOctNormal16(tri.n0);
                  float3 n1 = DXR_UnpackOctNormal16(tri.n1);
                  float3 n2 = DXR_UnpackOctNormal16(tri.n2);
                  float3 localN = n0 * w0 + n1 * bary.x + n2 * bary.y;
                  float l2 = dot(localN, localN);
                  if (l2 > 1e-6)
                  {
                     float3 unitLocalN = localN * rsqrt(l2);
                     float3x4 o2w = q.CommittedObjectToWorld3x4();
                     float3x3 m = (float3x3)o2w;
                     // Cofactor matrix preserves normal perpendicularity even under non-uniform scale
                     float3x3 cof = float3x3(cross(m[1], m[2]), cross(m[2], m[0]), cross(m[0], m[1]));
                     float3 wn = mul(cof, unitLocalN);
                     float wn2 = dot(wn, wn);
                     if (wn2 <= 1e-8)
                     {
                        wn = mul(m, unitLocalN);
                        wn2 = dot(wn, wn);
                     }
                     if (wn2 > 1e-8)
                     {
                        hitWorldN = wn * rsqrt(wn2);
                        if (dot(hitWorldN, -ray.Direction) < 0.0) hitWorldN = -hitWorldN;
                        hasHitN = true;
                     }
                  }
               }
            }

            float sunVis = 0.0;
            if (sunLum > 0.04 && (isChara || !hasHitN || dot(hitWorldN, sunDir) > -0.15))
            {
               RayDesc sray;
               sray.Origin = hitPos + (hasHitN ? hitWorldN * 1.2 : float3(0.0, 0.0, 0.0)) + sunDir * 1.5;
               sray.Direction = sunDir;
               sray.TMin = 0.5;
               sray.TMax = 3500.0;
               float sunBlockerT;
               const uint sunAlphaCap = (sampleRough < 0.12) ? 24u : 8u;
               sunVis = DXR_SunRayBlocked(gTLAS, tInstMeta, tTriAttr, tDynSubmeshes, sray, RAY_FLAG_NONE, 0.006, 3.0, sunBlockerT, sunAlphaCap) ? 0.0 : 1.0;
            }

            if (isChara)
            {
               // Kishida anime toon-wrapped lighting: keep sunset tint strongly neutralized (0.18) on character fallbacks
               // so character legs, shoes, socks, and white uniforms stay crisp and neutral on green linoleum!
               float ambLumC = dot(ambCol.rgb, float3(0.2126, 0.7152, 0.0722));
               float3 charAmb = lerp(ambLumC.xxx, ambCol.rgb, 0.18);
               float sunLumC = dot(reflSunCol, float3(0.2126, 0.7152, 0.0722));
               float3 charSun = lerp(sunLumC.xxx, reflSunCol, 0.18);
               float toonWrap = hasHitN ? lerp(0.55, 1.0, smoothstep(-0.20, 0.40, dot(hitWorldN, sunDir))) : 0.78;
               float charSunVis = lerp(0.45, 1.0, sunVis);
               float3 skyTop = charAmb * 0.90 + float3(0.13, 0.14, 0.16);
               float3 groundBounce = charAmb * 0.68 + float3(0.09, 0.10, 0.11);
               float3 hemiFill = hasHitN ? lerp(groundBounce, skyTop, saturate(hitWorldN.y * 0.5 + 0.5)) : skyTop;
               fallbackRad = albedo * (hemiFill + charSun * (0.48 * toonWrap * charSunVis) + reflFillCol * 0.18);
            }
            else
            {
               // Live scene-matched hemisphere ambient (derived from mrlr vAmbSpcScl): matches warm sunset halls,
               // daylight courtyards, and pastel Common worlds so occluded & off-screen walls blend seamlessly with tSceneColor!
               float3 sceneSkyFill = ambCol.rgb * 0.96 + float3(0.05, 0.08, 0.10);
               if (hasHitN)
               {
                  float ndotl = saturate(dot(hitWorldN, sunDir));
                  float sunTerm = lerp(0.28, 1.0, ndotl) * sunVis;
                  float3 groundTint = ambCol.rgb * 0.72 + float3(0.03, 0.05, 0.06);
                  float3 hemiAmb = lerp(groundTint, sceneSkyFill, saturate(hitWorldN.y * 0.5 + 0.5));
                  fallbackRad = albedo * (hemiAmb + reflSunCol * (0.58 * sunTerm) + reflFillCol * 0.22);
               }
               else
               {
                  fallbackRad = albedo * (sceneSkyFill + reflSunCol * (0.46 * sunVis) + reflFillCol * 0.22);
               }
            }
         }

         float3 hitRad = lerp(fallbackRad, screenRad, screenWeight);
         // On waxed linoleum, gently soften reflected character contrast & cool any sunset skin spillover without dropping alpha
         if (linoWeight > 0.001 && isChara)
         {
            float cLum = dot(max(hitRad, 0.0), float3(0.2126, 0.7152, 0.0722));
            float3 linoSoftRad = lerp(cLum.xxx, hitRad, 0.72) * 0.85;
            hitRad = lerp(hitRad, linoSoftRad, linoWeight);
         }
         if (isWater)
         {
            // Off-screen distant terrain/mountain rings (>90 m) lack live atmospheric & height fog in fallbackRad;
            // attenuate off-screen water hits by both the live atmospheric transmittance (exp2(hitT * fogExt)) and a
            // smooth horizon fade so distant mountains dissolve cleanly into mrlr's 360-deg sky cubemap instead of
            // stamping dark un-fogged oil-slick blobs across the ocean, while all close/mid 3D geometry (<90 m) and
            // all on-screen landmarks (tSceneColor with real fog) stay full strength!
            float waterFogRate = min(prevJitterMisc.z, 0.0);
            float rayTrans = (waterFogRate < -1e-7) ? saturate(exp2(hitT * waterFogRate)) : 1.0;
            float offscreenHorizonFade = (1.0 - smoothstep(9000.0, 18000.0, hitT)) * lerp(0.10, 1.0, rayTrans);
            roughFade *= lerp(offscreenHorizonFade, 1.0, screenWeight);
         }
         if (isChara) anyCharaHit = true;
         colorSum += hitRad * roughFade;
         hitSum += roughFade;
         hitTSum += hitT * roughFade;
      }
      // Note: escaped water sky rays intentionally leave hitSum == 0 so mrlr evaluates the true 360-degree
      // sky cubemap seamlessly across the entire hemisphere (zero SSR-style foreground cutouts or screen-border drops).
   }

   float matteFade = smoothstep(0.025, 0.042, gloss);
   // Smooth dielectric fade keeps matte plaster walls (f0~0.027) quiet while frosted glass (f0~0.039-0.059, gloss~0.21) stays 100% continuous
   float fresnelFade = (gloss < 0.35) ? smoothstep(0.024, 0.036, max(f0Max, fresnelMax * 0.32)) : 1.0;
   float conf = saturate(hitSum / max(rayCount, 1.0)) * farFade * matteFade * fresnelFade;
   float3 finalCol = hitSum > 1e-4 ? (colorSum / hitSum) : float3(0.0, 0.0, 0.0);
   if (!all(isfinite(finalCol))) finalCol = 0.0;
   if (!isfinite(conf)) conf = 0.0;
   float3 premulCol = finalCol * conf;
   float finalHitT = (hitSum > 1e-4) ? min(hitTSum / hitSum, 65000.0) : 0.0;
   if (!isfinite(finalHitT)) finalHitT = 0.0;
   float finalLum = dot(max(premulCol, 0.0), float3(0.2126, 0.7152, 0.0722));
   // Store premultiplied rgb*conf + ReBLUR/SVGF raw metadata (signed hitT: negative = character hit, hitMask, lum, lum^2)
   uReflOut[id.xy] = float4(premulCol, conf);
   float signedHitT = (hitSum > 1e-4 && anyCharaHit) ? -finalHitT : finalHitT;
   uReflHitT[id.xy] = float4(signedHitT, hitSum > 1e-4 ? 1.0 : 0.0, finalLum, min(finalLum * finalLum, 1000.0));
}
