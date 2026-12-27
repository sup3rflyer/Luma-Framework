// Shared constants & helpers for Blue Reflection DXR 1.1 Inline Raytracing (SM 6.5) passes.
// Root Signature layout (matches dxr_device.h):
//   b0          : Frame / Pass CBV
//   t0          : RaytracingAccelerationStructure (TLAS)
//   t1..t16     : SRV table (GBuffer, Depth, Scene, Instance Metadata, TriAttr, History)
//   u0..u7      : UAV table (RT Outputs)
//   t0..t1023,s1: Persistent bindless diffuse Texture2D table (space1)
//   s0          : Point Clamp, s1 : Linear Clamp, s2 : Linear Wrap

static const float DXR_PI = 3.14159265359;

struct DXRInstanceMeta
{
   float4 albedoAndFlags; // rgb = linear approximate surface diffuse color, a = flags (>0.5 = character)
   uint4  geoInfo;        // x = tri_attr_offset (0xFFFFFFFF = none), y = bindless tex_index (0 = none), z = mat_flags (bit0=uv, bit1=norm), w = pad
};

struct DXRTriAttr
{
   float2 uv0;
   float2 uv1;
   float2 uv2;
   uint   n0;             // Packed snorm16x2 octahedral object-space normal (0x7FFF7FFF = invalid)
   uint   n1;
   uint   n2;
};

struct DXRSubmeshMeta
{
   uint   firstTri;
   uint   endTri;
   uint   triAttrOffset;
   uint   texIndex;
   float3 albedo;
   uint   flags;          // bit 0 = is_hair
};

cbuffer DXRConstants : register(b0)
{
   row_major float4x4 mV2W;
   row_major float4x4 mP2W;
   row_major float4x4 mW2P;
   row_major float4x4 mPrevW2P;
   float4 litDir0;        // xyz = light ray direction (from sun toward scene), w = sun angular radius (tan)
   float4 litCol0;        // rgb = main sun color, w = frameIndex (as float)
   float4 litDir1;        // xyz = secondary light dir, w = shadowSoftness
   float4 litCol1;        // rgb = secondary light color, w = giStrength
   float4 ambCol;         // rgb = fallback ambient sky color, w = reflStrength
   float4 vEye;           // xyz = camera world pos, w = roughnessCutoff
   float4 screenSize;     // xy = fullSize, zw = rtSize
   float4 jitterAndMisc;  // xy = full-res DLAA jitter px, z = hasHistory (0/1), w = spp (1..4)
   row_major float4x4 mPrevP2W;
   row_major float4x4 mPrevV2W;
   float4 prevJitterMisc; // xy = previous frame full-res DLAA jitter px, z = pass-specific (RT Shadows: cutouts_bound; RTGI: prevRamp; RTRefl: waterFogExtRate), w = misc
};

SamplerState sPoint      : register(s0);
SamplerState sLinear     : register(s1);
SamplerState sLinearWrap : register(s2);

float3 DXR_UnpackOctNormal16(uint packed)
{
   if (packed == 0x7FFF7FFFu) return float3(0.0, 0.0, 0.0);
   int ix = int(packed << 16) >> 16;
   int iy = int(packed) >> 16;
   float2 e = clamp(float2(ix, iy) * (1.0 / 32766.0), -1.0, 1.0);
   float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
   if (n.z < 0.0) n.xy = (1.0 - abs(n.yx)) * select(n.xy >= 0.0, 1.0, -1.0);
   float len2 = dot(n, n);
   return len2 > 1e-8 ? n * rsqrt(len2) : float3(0.0, 0.0, 0.0);
}

#ifdef DXR_USE_BINDLESS
Texture2D<float4> gBindlessTex[1024] : register(t0, space1);

float3 DXR_SampleBindlessAlbedo(uint texIdx, float2 hitUV, float mip, float3 fallbackAlbedo)
{
   float4 texSample = gBindlessTex[NonUniformResourceIndex(texIdx)].SampleLevel(sLinearWrap, hitUV, mip);
   float3 col = max(texSample.rgb, 0.0);
   // Gently blend transparent black margins on alpha-cutout foliage cards toward fallbackAlbedo;
   // preserve real colored texels even if a material stores 0 in alpha (e.g. matte mask).
   float isBlackMargin = (1.0 - smoothstep(0.02, 0.15, texSample.a)) * (1.0 - smoothstep(0.002, 0.02, dot(col, col)));
   return lerp(col, fallbackAlbedo, isBlackMargin);
}

// Alpha tests per ray, then the ray ends with what it has found. An untested card never counts as solid: hedges would turn into blocks.
// Only a guard for the cost: a third of a card is leaves, so a ray hardly ever gets through this many without a hit
static const uint DXR_MAX_ALPHA_TESTS = 96u;

// Texture mip for an alpha test at this distance along a ray whose footprint grows by "spread" texels per unit
float DXR_CutoutMip(float rayT, float spread, float maxMip)
{
   return clamp(log2(max(rayT * spread, 1.0)), 0.0, maxMip);
}

// Whether a non-opaque candidate triangle stops the ray. Only leaf and fence textures have holes: static ones (mat_flags bit 3)
// and trees that sway, which share instance slot 0 with the characters (sub.flags bit 1). Everything else is solid
bool DXR_CandidateIsSolid(StructuredBuffer<DXRInstanceMeta> instMeta, StructuredBuffer<DXRTriAttr> triAttr, StructuredBuffer<DXRSubmeshMeta> dynSubmeshes,
   uint instID, uint primID, float2 bary, float mip, inout uint alphaTests)
{
   DXRInstanceMeta meta = instMeta[instID];
   uint attrIdx = 0u;
   uint texIdx = 0u;
   if (meta.albedoAndFlags.a > 0.5)
   {
      uint lo = meta.geoInfo.x;
      uint hi = (lo < 1024u) ? min(lo + meta.geoInfo.y, 1024u) : lo;
      [loop] for (uint iter = 0u; iter < 11u && lo < hi; iter++)
      {
         uint mid = (lo + hi) >> 1u;
         DXRSubmeshMeta sub = dynSubmeshes[mid];
         if (primID < sub.firstTri) hi = mid;
         else if (primID >= sub.endTri) lo = mid + 1u;
         else
         {
            if ((sub.flags & 2u) != 0u && sub.triAttrOffset != 0xFFFFFFFFu && sub.texIndex < 1024u)
            {
               attrIdx = sub.triAttrOffset + (primID - sub.firstTri);
               texIdx = sub.texIndex;
            }
            break;
         }
      }
   }
   else if ((meta.geoInfo.z & 9u) == 9u && meta.geoInfo.x != 0xFFFFFFFFu && meta.geoInfo.y < 1024u)
   {
      attrIdx = meta.geoInfo.x + primID;
      texIdx = meta.geoInfo.y;
   }
   if (texIdx == 0u) return true;
   alphaTests++;
   DXRTriAttr tri = triAttr[attrIdx];
   float2 cutUV = tri.uv0 * (1.0 - bary.x - bary.y) + tri.uv1 * bary.x + tri.uv2 * bary.y;
   return gBindlessTex[NonUniformResourceIndex(texIdx)].SampleLevel(sLinearWrap, cutUV, mip).a >= 0.50;
}

// Any-hit ray toward the sun that passes through the gaps between leaves. Returns whether something blocks it, and how far away that is.
// "extraRayFlags" = RAY_FLAG_FORCE_OPAQUE makes every card solid and reads none of the buffers
bool DXR_SunRayBlocked(RaytracingAccelerationStructure tlas, StructuredBuffer<DXRInstanceMeta> instMeta, StructuredBuffer<DXRTriAttr> triAttr,
   StructuredBuffer<DXRSubmeshMeta> dynSubmeshes, RayDesc ray, uint extraRayFlags, float mipSpread, float maxMip, out float blockerT, uint maxAlphaTests = DXR_MAX_ALPHA_TESTS)
{
   // Mask 0x05 = static geometry (0x01, grass and leaf cards included) + characters and swaying trees (0x04)
   RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
   q.TraceRayInline(tlas, extraRayFlags, 0x05, ray);
   uint alphaTests = 0u;
   while (q.Proceed())
   {
      if (alphaTests >= maxAlphaTests)
      {
         q.Abort();
         break;
      }
      if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE
         && DXR_CandidateIsSolid(instMeta, triAttr, dynSubmeshes, q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(),
            DXR_CutoutMip(q.CandidateTriangleRayT(), mipSpread, maxMip), alphaTests))
         q.CommitNonOpaqueTriangleHit();
   }
   bool blocked = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
   blockerT = blocked ? q.CommittedRayT() : 0.0;
   return blocked;
}
#endif

float3 DXR_DecodeNormal(float2 e)
{
   e = e * 2.0 - 1.0;
   float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
   if (n.z < 0.0) n.xy = (1.0 - abs(n.yx)) * select(n.xy >= 0.0, 1.0, -1.0);
   return normalize(n);
}

// Unpacks half-res guide texel (R16G16B16A16_UNORM):
//   xy = octahedral view-space normal
//   z  = exact 16-bit UNORM split: [0..32767]/65535 -> isChara=false, f0Max in [0..1]; [32768..65535]/65535 -> isChara=true, f0Max in [0..1]
//   w  = gloss [0..1]
void DXR_UnpackHalfNormal(float4 h, out float2 octN, out float f0Max, out bool isChara, out float gloss)
{
   octN = h.xy;
   isChara = (h.z >= 0.5);
   float rawF0 = isChara ? (h.z - (32768.0 / 65535.0)) : h.z;
   f0Max = saturate(rawF0 * (65535.0 / 32767.0));
   gloss = h.w;
}

// Continuous gloss -> perceptual roughness curve shared by RT Reflections trace, denoiser, and SSR merge:
//  - Clear glass (0.996) -> 0.00 (mirror); lower window gradient (0.77) -> 0.12; semi-gloss (0.50) -> 0.29; frosted door (0.21) -> 0.48
float DXR_GlossToRoughness(float g)
{
   return max(saturate(1.0 - 2.5 * g), 0.62 * pow(saturate(1.0 - g), 1.1));
}

// School hallway classroom sliding-door windows are opaque light-diffusing panes authored in GBuffer with vertical normals
// (|ny|<0.25), achromatic f0 = 127/255 (~0.498), and gloss = 0.50..0.996. Give them a physically diffused frosted-glass lobe
// rather than a sharp bathroom mirror reflection.
float DXR_FrostedGlassWeight(float3 worldN, float gloss, float f0Max, bool isChara)
{
   if (isChara) return 0.0;
   float vert = 1.0 - smoothstep(0.15, 0.30, abs(worldN.y));
   float hiGloss = smoothstep(0.45, 0.65, gloss);
   float f0Band = smoothstep(0.45, 0.48, f0Max) * (1.0 - smoothstep(0.52, 0.55, f0Max));
   return vert * hiGloss * f0Band;
}

// Exterior school building window panes are smooth clear glass, but the game authors them as gloss = 101/255 (~0.395), achromatic
// f0 = 32/255 (~0.125), vertical normal. The gloss curve above reads that as a wide 0.36 lobe, which smears the reflected trees,
// hedges and characters into a flat tint. Narrow bands: walls (gloss <= 0.30, f0 <= 0.075) and frames (gloss ~0.17) stay outside.
// Keep in sync with exteriorPaneW in Luma_BR_SSR.hlsl.
float DXR_ExteriorPaneWeight(float3 worldN, float gloss, float f0Max, bool isChara)
{
   if (isChara) return 0.0;
   float vert = 1.0 - smoothstep(0.15, 0.30, abs(worldN.y));
   float glossBand = smoothstep(0.368, 0.382, gloss) * (1.0 - smoothstep(0.405, 0.418, gloss));
   float f0Band = smoothstep(0.105, 0.116, f0Max) * (1.0 - smoothstep(0.134, 0.146, f0Max));
   return vert * glossBand * f0Band;
}

float DXR_EffectiveRoughness(float3 worldN, float gloss, float f0Max, bool isChara, out float frostedW)
{
   frostedW = DXR_FrostedGlassWeight(worldN, gloss, f0Max, isChara);
   float baseRough = DXR_GlossToRoughness(gloss) * (1.0 - DXR_ExteriorPaneWeight(worldN, gloss, f0Max, isChara));
   return max(baseRough, lerp(0.0, 0.185, frostedW));
}

// Resolution-independent full-res pixel-center UV for an RT pixel coordinate `px`:
//  - Half-res (fullSize == 2 * rtSize): PackInputs samples full-res q11 = px*2 + (1,1), center = (px*2 + 1.5) / fullSize.
//  - Full-res 1:1 (dxr_test / synthetic suite where fullSize == rtSize): center = (px + 0.5) / fullSize.
float2 DXR_PixelUV(float2 px)
{
   float2 scale = screenSize.xy / max(screenSize.zw, float2(1.0, 1.0));
   float2 qOff  = (scale.x > 1.5) ? float2(1.5, 1.5) : float2(0.5, 0.5);
   return (px * scale + qOff) / max(screenSize.xy, float2(1.0, 1.0));
}

float2 DXR_FullUVToRtUV(float2 fullUV, float2 prevJitter)
{
   float2 rtSizeF = max(screenSize.zw, float2(1.0, 1.0));
   float2 scale   = screenSize.xy / rtSizeF;
   float2 qOff    = (scale.x > 1.5) ? float2(1.5, 1.5) : float2(0.5, 0.5);
   return ((fullUV * screenSize.xy + prevJitter - qOff) / scale + 0.5) / rtSizeF;
}

float3 DXR_WorldPos(float2 uv, float depth)
{
   float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
   ndc -= jitterAndMisc.xy * float2(2.0, -2.0) / screenSize.xy;
   float4 p = mul(float4(ndc, depth, 1.0), mP2W);
   return p.xyz / max(abs(p.w), 1e-6) * (p.w >= 0.0 ? 1.0 : -1.0);
}

float3 DXR_PrevWorldPos(float2 uv, float depth)
{
   float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
   ndc -= prevJitterMisc.xy * float2(2.0, -2.0) / screenSize.xy;
   float4 p = mul(float4(ndc, depth, 1.0), mPrevP2W);
   return p.xyz / max(abs(p.w), 1e-6) * (p.w >= 0.0 ? 1.0 : -1.0);
}

// Spatiotemporal stratified blue-noise sampler (4x4 Sobol/quincunx strata + per-4x4-tile PCG scramble + continuous R2):
// - Every 2x2 & 4x4 pixel neighborhood covers all 4/16 hemisphere strata evenly (minimal Atrous spatial variance)
// - Per-4x4-tile PCG Cranley-Patterson shift & axis permutation eliminates ALL diagonal IGN waves / marching stripes
// - Continuous 1024-frame R2 golden-ratio sequence eliminates periodic 16-frame flicker
uint DXR_PCG(uint v)
{
   uint state = v * 747796405u + 2891336453u;
   uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
   return (word >> 22u) ^ word;
}

float2 DXR_Rand2(uint2 px, uint frameIdx, uint sampleIdx)
{
   uint2 tile = px >> 2u;
   uint h0 = DXR_PCG(tile.x * 1973u + DXR_PCG(tile.y * 9277u + 12347u) + sampleIdx * 26699u);
   uint h1 = DXR_PCG(h0 ^ (tile.y * 6271u + tile.x * 3571u + sampleIdx * 7919u));

   // Randomly mirror/transpose in-tile coordinates per 4x4 tile so no lattice aligns across tiles
   uint2 sub = (px & 3u) ^ uint2(h0 & 3u, (h0 >> 2u) & 3u);
   if ((h0 & 16u) != 0u) sub = sub.yx;

   // 2D stratified quincunx: every 2x2 block hits {(0,0), (0.25,0.5), (0.5,0.25), (0.75,0.75)}, every 4x4 covers 16 strata
   uint q = (sub.x & 1u) | ((sub.y & 1u) << 1u);
   uint t = ((sub.x >> 1u) & 1u) | (((sub.y >> 1u) & 1u) << 1u);
   uint qy = ((q << 1u) ^ (q >> 1u)) & 3u;
   uint ty = ((t << 1u) ^ (t >> 1u)) & 3u;
   float2 strata = float2(q * 4u + t, qy * 4u + ty) * (1.0 / 16.0);

   float2 tileShift = float2((h0 >> 8u) & 0x00FFFFFFu, h1 & 0x00FFFFFFu) * (1.0 / 16777216.0);
   // Step R2 by 1 per frame (NOT *4, since frac(4 * 0.7548776662) = 0.0195 creates a 51-frame low-frequency creep!);
   // sampleIdx is already independently hashed into h0/h1 above.
   uint n = frameIdx & 1023u;
   float2 r2 = frac(float2(0.7548776662, 0.5698402910) * float(n + 1u));
   return frac(strata + tileShift + r2);
}

void DXR_BuildONB(float3 n, out float3 t, out float3 b)
{
   float s = n.z >= 0.0 ? 1.0 : -1.0;
   float a = -1.0 / (s + n.z);
   float c = n.x * n.y * a;
   t = float3(1.0 + s * n.x * n.x * a, s * c, -s * n.x);
   b = float3(c, s + n.y * n.y * a, -n.y);
}

float3 DXR_SampleCosineHemisphere(float2 u, float3 n)
{
   float r = sqrt(saturate(u.x));
   float phi = 2.0 * DXR_PI * u.y;
   float3 t, b;
   DXR_BuildONB(n, t, b);
   return normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + n * sqrt(saturate(1.0 - u.x)));
}

float3 DXR_SampleGGX_VNDF(float2 u, float3 worldN, float3 V, float roughness)
{
   // Heitz 2018 GGX Visible Normal Distribution Function (VNDF): strictly samples visible microfacets (dot(H, V) > 0)
   float alpha = max(roughness * roughness, 0.002);
   float3 t, b;
   DXR_BuildONB(worldN, t, b);
   float3 Ve = normalize(float3(dot(V, t), dot(V, b), max(dot(V, worldN), 0.001)));
   float3 Vh = normalize(float3(alpha * Ve.x, alpha * Ve.y, Ve.z));
   float lensq = Vh.x * Vh.x + Vh.y * Vh.y;
   float3 T1 = lensq > 1e-7 ? float3(-Vh.y, Vh.x, 0.0) * rsqrt(lensq) : float3(1.0, 0.0, 0.0);
   float3 T2 = cross(Vh, T1);
   float r = sqrt(saturate(u.x));
   float phi = 2.0 * DXR_PI * u.y;
   float t1 = r * cos(phi);
   float t2 = r * sin(phi);
   float s = 0.5 * (1.0 + Vh.z);
   t2 = (1.0 - s) * sqrt(max(1.0 - t1 * t1, 0.0)) + s * t2;
   float3 Nh = t1 * T1 + t2 * T2 + sqrt(max(1.0 - t1 * t1 - t2 * t2, 0.0)) * Vh;
   float3 Ne = normalize(float3(alpha * Nh.x, alpha * Nh.y, max(Nh.z, 0.0)));
   return normalize(t * Ne.x + b * Ne.y + worldN * Ne.z);
}

float3 DXR_SampleCone(float2 u, float3 dir, float tanRadius)
{
   float r = sqrt(saturate(u.x)) * tanRadius;
   float phi = 2.0 * DXR_PI * u.y;
   float3 t, b;
   DXR_BuildONB(dir, t, b);
   return normalize(dir + t * (r * cos(phi)) + b * (r * sin(phi)));
}
