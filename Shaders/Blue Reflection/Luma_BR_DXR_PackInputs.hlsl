// Lightweight D3D11 SM 5.0 glue compute shaders that pack D3D11 depth/normal/stencil/f0,
// Stream-Output skinned vertices, and half-res previous scene color into NT-handle shared
// textures readable directly by D3D12 DXR 1.1 with zero CPU readbacks.

#if PACK_SKIN == 1

Buffer<float4> tSkinSO : register(t0);
RWTexture2D<float4> uSkinTex : register(u0);

cbuffer PackParams : register(b0)
{
   uint vertCount;
   uint3 pad;
};

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
   uint idx = id.x;
   if (idx >= vertCount) return;
   uSkinTex[uint2(idx & 4095u, idx >> 12u)] = tSkinSO.Load(idx);
}

#elif PACK_SKIN == 2

// 2x2 box-downsample of 4K linear HDR scene into half-res R11G11B10_FLOAT for incoherent RTGI bounce rays
Texture2D<float4> tScene : register(t0);
RWTexture2D<float3> uHalfScene : register(u0);

cbuffer PackParams : register(b0)
{
   uint fullW;
   uint fullH;
   uint halfW;
   uint halfH;
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
   if (id.x >= halfW || id.y >= halfH) return;
   uint2 p00 = id.xy * 2u;
   uint2 mx = uint2(max(fullW, 1u) - 1u, max(fullH, 1u) - 1u);
   float3 c00 = tScene.Load(int3(min(p00, mx), 0)).rgb;
   float3 c10 = tScene.Load(int3(min(p00 + uint2(1u, 0u), mx), 0)).rgb;
   float3 c01 = tScene.Load(int3(min(p00 + uint2(0u, 1u), mx), 0)).rgb;
   float3 c11 = tScene.Load(int3(min(p00 + uint2(1u, 1u), mx), 0)).rgb;
   c00 = all(isfinite(c00)) ? clamp(c00, 0.0, 65000.0) : 0.0;
   c10 = all(isfinite(c10)) ? clamp(c10, 0.0, 65000.0) : 0.0;
   c01 = all(isfinite(c01)) ? clamp(c01, 0.0, 65000.0) : 0.0;
   c11 = all(isfinite(c11)) ? clamp(c11, 0.0, 65000.0) : 0.0;
   uHalfScene[id.xy] = (c00 + c10 + c01 + c11) * 0.25;
}

#elif PACK_SKIN == 3

// Low-ambient room key estimator (1 threadgroup of 64 threads over a 64x36 grid on untouched ds-cll_t9 ambient):
// Separates dim corridors (Music Room hallway S=0.02..0.10 -> key=0) from sunlit rooms/Courtyard/Common (S=0.46..1.39 -> key=1).
Texture2D<float4> tAmbient : register(t0);
Texture2D<float>  tDepth   : register(t1);
Texture2D<uint2>  tStencil : register(t2);
RWTexture2D<float> uRoomKey : register(u0);

cbuffer KeyParams : register(b0)
{
   uint  fullW;
   uint  fullH;
   float sunLum;
   float resetFlag; // >0.5 on camera cut/init -> snap to 1.0
};

groupshared float gsLogSum[64];
groupshared float gsLitSum[64];
groupshared uint  gsCount[64];

[numthreads(64, 1, 1)]
void main(uint3 gtid : SV_GroupThreadID)
{
   uint col = gtid.x;
   float logSum = 0.0;
   float litSum = 0.0;
   uint  cnt = 0u;
   uint stW = 0u, stH = 0u;
   tStencil.GetDimensions(stW, stH);
   uint2 mx = uint2(max(fullW, 1u) - 1u, max(fullH, 1u) - 1u);

   [loop] for (uint row = 0u; row < 36u; row++)
   {
      uint2 px = min(uint2((col * fullW + fullW / 2u) / 64u, (row * fullH + fullH / 2u) / 36u), mx);
      float z = tDepth.Load(int3(px, 0));
      if (z >= 0.99999) continue;
      if (stW > 0u && ((tStencil.Load(int3(px, 0)).y & 2u) != 0u)) continue;
      float4 amb = tAmbient.Load(int3(px, 0));
      if (!all(isfinite(amb))) continue;
      float lum = dot(max(amb.rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
      logSum += log(lum + 0.02);
      litSum += (amb.a > 0.5) ? 1.0 : 0.0;
      cnt++;
   }

   gsLogSum[col] = logSum;
   gsLitSum[col] = litSum;
   gsCount[col]  = cnt;
   GroupMemoryBarrierWithGroupSync();

   for (uint stride = 32u; stride > 0u; stride >>= 1u)
   {
      if (col < stride)
      {
         gsLogSum[col] += gsLogSum[col + stride];
         gsLitSum[col] += gsLitSum[col + stride];
         gsCount[col]  += gsCount[col + stride];
      }
      GroupMemoryBarrierWithGroupSync();
   }

   if (col == 0u)
   {
      float prevKey = uRoomKey[uint2(0u, 0u)];
      if (!isfinite(prevKey) || resetFlag > 0.5) prevKey = 1.0;
      uint totalValid = gsCount[0];
      if (totalValid >= 115u) // >= 5% of 64*36=2304 samples
      {
         float invN = 1.0 / float(totalValid);
         float A = max(exp(gsLogSum[0] * invN) - 0.02, 0.0);
         float sunFrac = gsLitSum[0] * invN;
         float S = A + 0.35 * sunFrac * min(max(sunLum, 0.0), 2.0) * 0.5;
         float targetKey = smoothstep(0.14, 0.42, S);
         uRoomKey[uint2(0u, 0u)] = lerp(prevKey, targetKey, (resetFlag > 0.5) ? 1.0 : 0.05);
      }
      else if (resetFlag > 0.5)
      {
         uRoomKey[uint2(0u, 0u)] = 1.0;
      }
   }
}

#else

// Merged half-res quad-pack CS:
//  - Writes all 4 full-res depths of each 2x2 quad into 4K uDepth (R32_FLOAT, for next-frame tPrevDepth)
//  - Writes q11 depth into half-res uHalfDepth (R32_FLOAT)
//  - Packs q11 octNormal.xy, f0Max + isChara bit (exact 16-bit UNORM split), and gloss into half-res uHalfNormal (R16G16B16A16_UNORM)
Texture2D<float>  tDepth   : register(t0);
Texture2D<uint2>  tStencil : register(t1);
Texture2D<float4> tNormal  : register(t2);
Texture2D<float4> tGBuf1   : register(t3);
Texture2D<float4> tGBuf0   : register(t4);
RWTexture2D<float>  uDepth      : register(u0);
RWTexture2D<float>  uHalfDepth  : register(u1);
RWTexture2D<float4> uHalfNormal : register(u2);

cbuffer PackParams : register(b0)
{
   uint fullW;
   uint fullH;
   uint halfW;
   uint halfH;
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
   const bool skipFullDepth = (halfH & 0x80000000u) != 0u;
   const uint realHalfH = halfH & 0x7FFFFFFFu;
   if (id.x >= halfW || id.y >= realHalfH) return;

   uint2 mx = uint2(max(fullW, 1u) - 1u, max(fullH, 1u) - 1u);
   uint2 q00 = id.xy * 2u;
   uint2 q10 = min(q00 + uint2(1u, 0u), mx);
   uint2 q01 = min(q00 + uint2(0u, 1u), mx);
   uint2 q11 = min(q00 + uint2(1u, 1u), mx);

   // When DLAA sub-pixel viewport jitter is negative, D3D11 viewport clipping can leave the rightmost column (fullW-1)
   // or bottommost row (fullH-1) unrendered (depth == 1.0). Keep half-res guide texels on that border steady by falling back
   // to the interior neighbor of the same 2x2 quad whenever the outer edge pixel reads sky while the interior has geometry.
   uint2 guidePx = q11;
   float d11 = tDepth.Load(int3(q11, 0));
   float dGuide = d11;
   if (dGuide >= 0.99999 && (q11.x == mx.x || q11.y == mx.y))
   {
      uint2 innerPx = uint2((q11.x == mx.x) ? q00.x : q11.x, (q11.y == mx.y) ? q00.y : q11.y);
      float dInner = tDepth.Load(int3(innerPx, 0));
      if (dInner < 0.99999)
      {
         guidePx = innerPx;
         dGuide = dInner;
      }
   }
   if (!skipFullDepth)
   {
      float d00 = tDepth.Load(int3(q00, 0));
      float d10 = tDepth.Load(int3(q10, 0));
      float d01 = tDepth.Load(int3(q01, 0));
      uDepth[q00] = d00;
      uDepth[q10] = d10;
      uDepth[q01] = d01;
      uDepth[q11] = d11;
      // Handle odd full-res edge column/row if fullW or fullH is odd
      if (id.x == halfW - 1u && q11.x + 1u < fullW)
      {
         uint2 e0 = uint2(fullW - 1u, q00.y);
         uint2 e1 = uint2(fullW - 1u, q11.y);
         uDepth[e0] = tDepth.Load(int3(e0, 0));
         uDepth[e1] = tDepth.Load(int3(e1, 0));
      }
      if (id.y == realHalfH - 1u && q11.y + 1u < fullH)
      {
         uint2 e0 = uint2(q00.x, fullH - 1u);
         uint2 e1 = uint2(q11.x, fullH - 1u);
         uDepth[e0] = tDepth.Load(int3(e0, 0));
         uDepth[e1] = tDepth.Load(int3(e1, 0));
         if (id.x == halfW - 1u && q11.x + 1u < fullW)
         {
            uint2 ec = uint2(fullW - 1u, fullH - 1u);
            uDepth[ec] = tDepth.Load(int3(ec, 0));
         }
      }
   }

   uHalfDepth[id.xy] = dGuide;

   float4 gb2 = tNormal.Load(int3(guidePx, 0));

   uint stW = 0u, stH = 0u;
   tStencil.GetDimensions(stW, stH);
   bool isChara = (stW > 0u) ? ((tStencil.Load(int3(guidePx, 0)).y & 2u) != 0u) : false;

   uint g1W = 0u, g1H = 0u;
   tGBuf1.GetDimensions(g1W, g1H);
   float f0Max = 0.0;
   float f0Min = 0.0;
   if (g1W > 0u)
   {
      float3 f0 = tGBuf1.Load(int3(guidePx, 0)).rgb;
      f0Max = max(f0.r, max(f0.g, f0.b));
      f0Min = min(f0.r, min(f0.g, f0.b));
   }

   float gloss = gb2.w;
   if (!isChara && g1W > 0u)
   {
      uint g0W = 0u, g0H = 0u;
      tGBuf0.GetDimensions(g0W, g0H);
      if (g0W > 0u)
      {
         float3 alb = tGBuf0.Load(int3(guidePx, 0)).rgb;
         float albLum = dot(max(alb, 0.0), float3(0.2126, 0.7152, 0.0722));
         bool achromatic = (f0Max - f0Min) < 0.06;
         // Dark TVs & laptops authored with frosted-glass F0/gloss (computer02: f0 0.34..0.48, gloss 0.42..0.72, albLum < 0.25,
         // or dark pixels albLum < 0.118 up to f0 0.56) or CRT low gloss (0.235..0.385, f0 >= 0.45, albLum < 0.15):
         // promote to crisp glossy glass and step f0 out of the [0.45, 0.55] frosted-glass band while keeping frosted doors (f0 == 0.498, albLum >= 0.17) untouched!
         bool isDarkFrostedScreen = achromatic && f0Max >= 0.34 && f0Max <= 0.56 && gloss >= 0.42 && gloss <= 0.73 && ((f0Max < 0.485 && albLum < 0.25) || albLum < 0.118);
         bool isCrtTvScreen       = achromatic && f0Max >= 0.45 && gloss >= 0.235 && gloss <= 0.385 && albLum < 0.28;
         if (isDarkFrostedScreen || isCrtTvScreen)
         {
            gloss = 0.96;
            if (f0Max >= 0.44 && f0Max <= 0.56)
               f0Max = 0.42;
         }
      }
   }

   float packedZ = saturate(f0Max) * (32767.0 / 65535.0) + (isChara ? (32768.0 / 65535.0) : 0.0);
   uHalfNormal[id.xy] = float4(gb2.xy, packedZ, gloss);
}

#endif
