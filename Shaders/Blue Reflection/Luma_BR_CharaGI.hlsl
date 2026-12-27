// Character-Only Depth-Aware Dilated RTGI & Directional AO Field (480x270, 2 MRTs)
// Feeds forward-rendered character passes (hair, sailor blouses 0x76FAB128, Reflector outfits 0x8706CDC6, trim)
// with exact character-local RTGI bounce, bent-normal/dominant direction, and room ambient removal —
// with ZERO bleed from background walls, windows, or sky!
//
//   CHARA_GI_PASS == 0: Seed from half-res DXR buffers (tRTGI, tRTGIDir, tHalfDepth, tHalfNormal) using ONLY isChara pixels (tHalfNormal.z >= 0.5)
//   CHARA_GI_PASS == 1: Contiguous power-of-2 depth-aware wavefront dilate (steps 1, 2, 4, 8, 16, 32 -> covers +/-504 4K px with zero gaps!)
//   CHARA_GI_PASS == 2: Depth-aware 3x3 spatial smooth over all populated pixels (steps 4, 2, 1, 1 -> silky-smooth irradiance across huge hair/blouses)

#ifndef CHARA_GI_PASS
#define CHARA_GI_PASS 0
#endif

cbuffer CharaGIParams : register(b0)
{
   float4 params; // Pass 0: (halfW, halfH, dstW, dstH); Pass 1/2: (stepPx, maxX, maxY, passIdx)
};

#if CHARA_GI_PASS == 0

Texture2D<float4> tRTGI       : register(t0);
Texture2D<float4> tRTGIDir    : register(t1);
Texture2D<float>  tHalfDepth  : register(t2);
Texture2D<float4> tHalfNormal : register(t3);

void main(float4 pos : SV_Position, out float4 outGI : SV_Target0, out float4 outDir : SV_Target1)
{
   int2 halfDim = max(int2(params.xy + 0.5), int2(1, 1));
   int2 dstDim  = max(int2(params.zw + 0.5), int2(1, 1));
   float2 scale = float2(halfDim) / float2(dstDim);
   int2 base = int2(floor(pos.xy * scale));

   // Fast 4-tap staggered quad over 4x4 half-res block; if all 4 miss (thin hair/edge stranding),
   // fall back to full 4x4 scan so thin character silhouettes never jitter with DLAA!
   static const int2 kOffsets[4] = { int2(0, 0), int2(2, 1), int2(1, 2), int2(3, 3) };
   int2 qPts[4];
   float qDepths[4];
   float minDepth = 2.0;
   [unroll] for (int i = 0; i < 4; i++)
   {
      int2 q = clamp(base + kOffsets[i], int2(0, 0), halfDim - 1);
      qPts[i] = q;
      qDepths[i] = 2.0;
      float4 g = tHalfNormal.Load(int3(q, 0));
      if (g.z < 0.5) continue;
      float d = tHalfDepth.Load(int3(q, 0));
      if (d >= 0.99999) continue;
      qDepths[i] = d;
      minDepth = min(minDepth, d);
   }

   if (minDepth > 1.5)
   {
      int2 fbBest = base;
      [loop] for (int fy = 0; fy < 4; fy++)
      {
         [loop] for (int fx = 0; fx < 4; fx++)
         {
            int2 q = clamp(base + int2(fx, fy), int2(0, 0), halfDim - 1);
            float4 g = tHalfNormal.Load(int3(q, 0));
            if (g.z < 0.5) continue;
            float d = tHalfDepth.Load(int3(q, 0));
            if (d < minDepth && d < 0.99999)
            {
               minDepth = d;
               fbBest = q;
            }
         }
      }
      if (minDepth > 1.5)
      {
         outGI  = float4(0.0, 0.0, 0.0, 1.0);
         outDir = float4(0.0, 0.0, 0.0, 0.0);
         return;
      }
      float4 gi  = tRTGI.Load(int3(fbBest, 0));
      float4 dir = tRTGIDir.Load(int3(fbBest, 0));
      if (!all(isfinite(gi)) || !all(isfinite(dir)))
      {
         outGI  = float4(0.0, 0.0, 0.0, 1.0);
         outDir = float4(0.0, 0.0, 0.0, 0.0);
         return;
      }
      float effAO = saturate(lerp(saturate(gi.a), saturate(dir.w), 0.42));
      outGI  = float4(max(gi.rgb, 0.0), effAO);
      outDir = float4(dir.xyz, max(minDepth, 0.0001));
      return;
   }

   // Average all valid character samples within a tight depth band of the closest character in this block
   float depthBand = max(0.0004, (1.0 - minDepth) * 0.25);
   float3 giSum = 0.0;
   float aoSum = 0.0;
   float3 dirSum = 0.0;
   float wSum = 0.0;

   [unroll] for (int j = 0; j < 4; j++)
   {
      float d = qDepths[j];
      if (d > 1.5 || (d - minDepth) > depthBand) continue;
      int2 q = qPts[j];

      float4 gi  = tRTGI.Load(int3(q, 0));
      float4 dir = tRTGIDir.Load(int3(q, 0));
      if (!all(isfinite(gi)) || !all(isfinite(dir))) continue;

      float giAO = saturate(gi.a);
      float sunDirAO = saturate(dir.w);
      float effAO = saturate(lerp(giAO, sunDirAO, 0.42));

      giSum  += max(gi.rgb, 0.0);
      aoSum  += effAO;
      dirSum += dir.xyz;
      wSum   += 1.0;
   }

   if (wSum < 0.5)
   {
      outGI  = float4(0.0, 0.0, 0.0, 1.0);
      outDir = float4(0.0, 0.0, 0.0, 0.0);
      return;
   }

   float invW = 1.0 / wSum;
   outGI  = float4(giSum * invW, aoSum * invW);
   outDir = float4(dirSum * invW, max(minDepth, 0.0001));
}

#elif CHARA_GI_PASS == 1

Texture2D<float4> tCharaGI  : register(t0);
Texture2D<float4> tCharaDir : register(t1);

void main(float4 pos : SV_Position, out float4 outGI : SV_Target0, out float4 outDir : SV_Target1)
{
   int stepPx = max(int(params.x + 0.5), 1);
   int2 maxPx = max(int2(params.yz + 0.5), int2(0, 0));
   int2 px = clamp(int2(pos.xy), int2(0, 0), maxPx);

   float4 cGI  = tCharaGI.Load(int3(px, 0));
   float4 cDir = tCharaDir.Load(int3(px, 0));

   if (cDir.w > 0.0)
   {
      outGI  = cGI;
      outDir = cDir;
      return;
   }

   // Empty pixel (over forward-only sailor blouse / hair / Reflector cloth): dilate from closest-depth character neighbor
   float bestD = 2.0;
   [unroll] for (int dy = -1; dy <= 1; dy++)
   {
      [unroll] for (int dx = -1; dx <= 1; dx++)
      {
         if (dx == 0 && dy == 0) continue;
         int2 q = clamp(px + int2(dx, dy) * stepPx, int2(0, 0), maxPx);
         float d = tCharaDir.Load(int3(q, 0)).w;
         if (d > 0.0) bestD = min(bestD, d);
      }
   }

   if (bestD > 1.5)
   {
      outGI  = float4(0.0, 0.0, 0.0, 1.0);
      outDir = float4(0.0, 0.0, 0.0, 0.0);
      return;
   }

   float depthBand = max(0.0006, (1.0 - bestD) * 0.30);
   float4 giSum = 0.0;
   float3 dirSum = 0.0;
   float wSum = 0.0;
   [unroll] for (int dy2 = -1; dy2 <= 1; dy2++)
   {
      [unroll] for (int dx2 = -1; dx2 <= 1; dx2++)
      {
         if (dx2 == 0 && dy2 == 0) continue;
         int2 q = clamp(px + int2(dx2, dy2) * stepPx, int2(0, 0), maxPx);
         float4 nDir = tCharaDir.Load(int3(q, 0));
         if (nDir.w <= 0.0 || (nDir.w - bestD) > depthBand) continue;
         float w = (dx2 != 0 && dy2 != 0) ? 0.70 : 1.0;
         giSum  += tCharaGI.Load(int3(q, 0)) * w;
         dirSum += nDir.xyz * w;
         wSum   += w;
      }
   }

   float invW = 1.0 / max(wSum, 1e-4);
   outGI  = giSum * invW;
   outDir = float4(dirSum * invW, bestD);
}

#else

// CHARA_GI_PASS == 2: Depth-aware 3x3 Gaussian-like spatial smooth across all populated same-character pixels
Texture2D<float4> tCharaGI  : register(t0);
Texture2D<float4> tCharaDir : register(t1);

void main(float4 pos : SV_Position, out float4 outGI : SV_Target0, out float4 outDir : SV_Target1)
{
   int stepPx = max(int(params.x + 0.5), 1);
   int2 maxPx = max(int2(params.yz + 0.5), int2(0, 0));
   int2 px = clamp(int2(pos.xy), int2(0, 0), maxPx);

   float4 cGI  = tCharaGI.Load(int3(px, 0));
   float4 cDir = tCharaDir.Load(int3(px, 0));
   if (cDir.w <= 0.0)
   {
      outGI  = cGI;
      outDir = cDir;
      return;
   }

   float depthBand = max(0.0006, (1.0 - cDir.w) * 0.28);
   float4 giSum = cGI * 1.5;
   float3 dirSum = cDir.xyz * 1.5;
   float wSum = 1.5;

   [unroll] for (int oy = -1; oy <= 1; oy++)
   {
      [unroll] for (int ox = -1; ox <= 1; ox++)
      {
         if (ox == 0 && oy == 0) continue;
         int2 q = clamp(px + int2(ox, oy) * stepPx, int2(0, 0), maxPx);
         float4 nDir = tCharaDir.Load(int3(q, 0));
         if (nDir.w <= 0.0 || abs(nDir.w - cDir.w) > depthBand) continue;
         float w = (ox != 0 && oy != 0) ? 0.65 : 1.0;
         giSum  += tCharaGI.Load(int3(q, 0)) * w;
         dirSum += nDir.xyz * w;
         wSum   += w;
      }
   }

   float invW = 1.0 / wSum;
   outGI  = giSum * invW;
   outDir = float4(dirSum * invW, cDir.w);
}

#endif
