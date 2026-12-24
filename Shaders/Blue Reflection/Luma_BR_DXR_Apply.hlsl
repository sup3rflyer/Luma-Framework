// D3D11 SM 5.0 pixel shaders that composite D3D12 DXR 1.1 raytracing outputs back into Blue Reflection's GBuffer / RLR targets.
// Note: Luma's Copy VS outputs ONLY SV_Position (no TEXCOORD0), so UV is always derived directly from pos.xy!

SamplerState sLinear : register(s0);
SamplerState sPoint  : register(s1);

#if APPLY_REFL

Texture2D<float4> tRTRefl : register(t0);

cbuffer ApplyReflParams : register(b0)
{
   float2 invTargetSize;
   float reflStrength;
   float splitScreen; // > 0.5: left half vanilla SSR, right half DXR RT Reflections
};

float4 main(float4 pos : SV_Position) : SV_Target0
{
   float2 uv = pos.xy * invTargetSize;
   if (splitScreen > 0.5 && uv.x < 0.5) discard;
   float4 r = tRTRefl.SampleLevel(sLinear, uv, 0);
   if (!all(r >= 0.0 && r <= 65000.0)) return float4(0.0, 0.0, 0.0, 0.0);
   // Unpremultiply denoised premultiplied-alpha reflections back to rlr's straight-alpha convention
   // with smooth matte-boundary fade so tiny edge alphas never blow up across the 5-pass 82B7A1AA blur pyramid
   float a = saturate(r.a);
   if (a <= 0.01) return float4(0.0, 0.0, 0.0, 0.0);
   float3 rgb = r.rgb / max(a, 0.025);
   float edgeAlpha = a * smoothstep(0.01, 0.06, a);
   rgb *= max(reflStrength, 0.0);
   // Match Luma_BR_SSR soft highlight roll-off so HDR sun reflections stay silky without fireflies
   // (by the brightest channel, so that colored lights keep their hue)
   float peak = max(rgb.r, max(rgb.g, rgb.b));
   float over = max(peak - 1.0, 0.0);
   rgb *= (min(peak, 1.0) + (over / (1.0 + over)) * 0.45) / max(peak, 1e-6);
   return float4(rgb, edgeAlpha);
}

#else

Texture2D<float2> tRTShadow : register(t0); // r = denoised RT shadow visibility (1=lit, 0=shadow)
Texture2D<float4> tRTGI     : register(t1); // rgb = denoised 1-bounce RTGI, a = geometric RTAO
Texture2D<float>  tDepth    : register(t2);
Texture2D<uint2>  tStencil  : register(t3);
Texture2D<float4> tRTGIDir    : register(t4); // xyz = denoised world-space dominant bounce / bent-normal dir, w = sun/sky directional RTAO visibility
Texture2D<float4> tNormal     : register(t5); // Full-res GBuffer2 (xy = octahedral view normal, w = gloss)
Texture2D<float>  tHalfDepth  : register(t6); // Half-res depth (sampled at q11 = px*2 + 1)
Texture2D<float4> tHalfNormal : register(t7); // Half-res packed guide (octN.xy, f0Max+isChara, gloss)
Texture2D<float>  tRoomKey    : register(t8); // 1x1 low-ambient room key (0 = dark corridor, 1 = sunlit/bright)
Texture2D<float2> tGIDyn      : register(t9); // Half-res dynamic-influence mask (r = charInfl, g = whiteCharShare)

cbuffer ApplyParams : register(b0)
{
   float useShadows;
   float useGI;
   float giStrength;
   float aoStrength;
   float splitScreen; // > 0.5: left half untouched vanilla raster shadows/AO, right half DXR
   float hasHalfGuides;
   float hasRoomKey;
   float hasDynMask;
   float4 mV2W0;
   float4 mV2W1;
   float4 mV2W2;
   float4 vEyePos;
   row_major float4x4 mP2W;
   float4 jitterAndSize; // xy = full-res jitter px, zw = half-res dim
};

float3 DecodeOctNormal(float2 e)
{
   e = e * 2.0 - 1.0;
   float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
   if (n.z < 0.0) n.xy = (1.0 - abs(n.yx)) * (n.xy >= 0.0 ? 1.0 : -1.0);
   return normalize(n);
}

float3 WorldPosFromFullUV(float2 uv, float depth)
{
   float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
   ndc -= jitterAndSize.xy * float2(2.0, -2.0) / max(float2(jitterAndSize.z * 2.0, jitterAndSize.w * 2.0), float2(1.0, 1.0));
   float4 p = mul(float4(ndc, depth, 1.0), mP2W);
   return p.xyz / max(abs(p.w), 1e-6) * (p.w >= 0.0 ? 1.0 : -1.0);
}

void main(float4 pos : SV_Position, out float4 outOcc : SV_Target0, out float4 outLight : SV_Target1)
{
   uint fullW, fullH;
   tDepth.GetDimensions(fullW, fullH);
   int2 px = clamp(int2(pos.xy), int2(0, 0), int2(max(fullW, 1u) - 1u, max(fullH, 1u) - 1u));
   float depth = tDepth.Load(int3(px, 0));
   if (depth >= 0.99999) discard;

   float2 fullDimF = max(float2(fullW, fullH), float2(1.0, 1.0));
   float2 uv = pos.xy / fullDimF;
   if (splitScreen > 0.5 && uv.x < 0.5) discard;
   uint stencil = tStencil.Load(int3(px, 0)).y;
   bool isChara = (stencil & 2u) != 0u;

   float3 fullViewN = DecodeOctNormal(tNormal.Load(int3(px, 0)).xy);
   float3 fullWorldN = normalize(fullViewN.x * mV2W0.xyz + fullViewN.y * mV2W1.xyz + fullViewN.z * mV2W2.xyz);

   // Edge-aware joint-bilateral 4K upsample from half-res DXR buffers (exact q11 quad alignment: p = (px - 1) * 0.5!)
   float4 gi = float4(0.0, 0.0, 0.0, 1.0);
   float4 domSample = float4(0.0, 0.0, 0.0, 1.0);
   float sh = 1.0;
   float dynG = 0.0;
   // Low-ambient white-shirt bounce dial: keeps sunlit rooms vibrant while dialing back white-character bounce in dim corridors!
   // In all rooms that aren't dim it is 1, and then the mask of the characters has no effect: no need to read it
   float roomKey = (hasRoomKey > 0.5) ? saturate(tRoomKey.Load(int3(0, 0, 0))) : 1.0;
   bool useDynMask = hasDynMask > 0.5 && roomKey < 1.0;
   bool hasGI = true; // False where no half-res neighbour belongs to this surface: then the game's own light stays as it is

   if (hasHalfGuides > 0.5)
   {
      int2 halfDim = max(int2(jitterAndSize.zw + 0.5), int2(1, 1));
      float2 p = (float2(px) - 1.0) * 0.5;
      int2 b = int2(floor(p));
      float2 f = saturate(p - floor(p));
      float4 bw = float4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y);

      float3 fullPos = WorldPosFromFullUV((float2(px) + 0.5) / fullDimF, depth);
      float camDist = length(fullPos - vEyePos.xyz);
      float ndv = saturate(dot(fullWorldN, normalize(vEyePos.xyz - fullPos)));
      float planeTol = max(0.8, camDist * 0.0025) / max(ndv, 0.25);
      // The plane of the surface in clip space, so that no tap has to be moved into world space. This pixel is on it, so only the steps from here to a tap count:
      // the distance is dot(step, planeL) / (dot(step, planeW) + clipW), in full-res pixels and depth
      float3 clipStep = float3(float2(2.0, -2.0) / fullDimF, 1.0);
      float3 planeW = float3(mP2W[0].w, mP2W[1].w, mP2W[2].w);
      float2 ndc = float2(px * 2 + 1) / fullDimF * float2(1.0, -1.0) + float2(-1.0, 1.0) - jitterAndSize.xy * float2(1.0, -1.0) / max(jitterAndSize.zw, float2(0.5, 0.5)); // As in "WorldPosFromFullUV"
      float clipW = dot(float4(ndc, depth, 1.0), float4(planeW, mP2W[3].w));
      float3 planeL;
      [unroll] for (int r = 0; r < 3; r++) planeL[r] = dot(mP2W[r].xyz - fullPos * planeW[r], fullWorldN);
      planeL *= clipStep;
      planeW *= clipStep;

      float4 giSum = 0.0, domSum = 0.0;
      float shSum = 0.0, dynSum = 0.0, wSum = 0.0;
      float bestDist = 1e9;
      int2 bestQ = clamp(b, int2(0, 0), halfDim - 1);

      [unroll] for (int i = 0; i < 4; i++)
      {
         int2 q = clamp(b + int2(i & 1, i >> 1), int2(0, 0), halfDim - 1);
         float qz = tHalfDepth.Load(int3(q, 0));
         if (qz >= 0.99999) continue;
         float4 qg = tHalfNormal.Load(int3(q, 0));
         bool qChara = (qg.z >= 0.5);
         float3 qViewN = DecodeOctNormal(qg.xy);
         float3 qWorldN = normalize(qViewN.x * mV2W0.xyz + qViewN.y * mV2W1.xyz + qViewN.z * mV2W2.xyz);
         float3 toTap = float3(q * 2 + 1 - px, qz - depth);
         float pDist = abs(dot(toTap, planeL)) / max(abs(dot(toTap, planeW) + clipW), 1e-6);
         if (pDist < bestDist && qChara == isChara) { bestDist = pDist; bestQ = q; }

         float w = (bw[i] + 0.02) * exp2(-1.44269504 * pDist / planeTol) * pow(saturate(dot(fullWorldN, qWorldN)), 8.0);
         if (qChara != isChara) w = 0.0;
         if (w > 1e-5)
         {
            if (useGI > 0.5)
            {
               giSum  += tRTGI.Load(int3(q, 0)) * w;
               domSum += tRTGIDir.Load(int3(q, 0)) * w;
               if (useDynMask) dynSum += tGIDyn.Load(int3(q, 0)).y * w;
            }
            if (useShadows > 0.5)
               shSum += tRTShadow.Load(int3(q, 0)).r * w;
            wSum += w;
         }
      }

      if (wSum > 1e-3)
      {
         float invW = 1.0 / wSum;
         if (useGI > 0.5) { gi = giSum * invW; domSample = domSum * invW; dynG = dynSum * invW; }
         if (useShadows > 0.5) sh = shSum * invW;
      }
      else if (bestDist >= 1e9) // Only sky or the wrong side of a character's outline around this pixel
      {
         hasGI = false;
      }
      else
      {
         if (useGI > 0.5)
         {
            gi = tRTGI.Load(int3(bestQ, 0));
            domSample = tRTGIDir.Load(int3(bestQ, 0));
            if (useDynMask) dynG = tGIDyn.Load(int3(bestQ, 0)).y;
         }
         if (useShadows > 0.5) sh = tRTShadow.Load(int3(bestQ, 0)).r;
      }
   }
   else
   {
      if (useGI > 0.5)
      {
         gi = tRTGI.SampleLevel(sLinear, uv, 0);
         domSample = tRTGIDir.SampleLevel(sLinear, uv, 0);
      }
      if (useShadows > 0.5) sh = tRTShadow.SampleLevel(sLinear, uv, 0).r;
   }

   // Full-resolution directional RTGI + sun/sky-hemisphere directional RTAO + geometric bent-normal reconstruction
   float dirMod = 1.0;
   float dirKick = 1.0;
   float bentAlign = 1.0;
   float sunDirAO = saturate(gi.a);
   if (useGI > 0.5)
   {
      float3 domVec = domSample.xyz;
      sunDirAO = saturate(domSample.w);
      float dirLen = length(domVec);
      if (dirLen > 1e-4 && dirLen < 4.0)
      {
         float3 domDir = domVec / dirLen;
         float aniso = saturate(dirLen * 1.40);
         float ndotl = dot(fullWorldN, domDir);
         float envLobe = lerp(0.42, 1.68, saturate(ndotl * 0.55 + 0.50));
         float charaLobe = lerp(0.56, 1.56, saturate(ndotl * 0.55 + 0.52));
         dirMod = lerp(1.0, isChara ? charaLobe : envLobe, aniso);
         dirKick = 1.0 + aniso * pow(saturate(ndotl), 2.2) * (isChara ? 0.16 : 0.20);
         bentAlign = lerp(1.0, lerp(0.76, 1.12, saturate(ndotl * 0.5 + 0.5)), aniso * (isChara ? 0.35 : 0.70));
      }
   }

   // Single-application directional geometric RTAO (enters through albedo.a only; no double amplification in ambientScale!):
   float giAO = saturate(gi.a);
   float dirBlend = isChara ? 0.28 : 0.65;
   float dirAO = lerp(giAO, sunDirAO, dirBlend);
   float dirDelta = sunDirAO - giAO;
   float effectiveAO = saturate(dirAO + dirDelta * (isChara ? 0.10 : 0.28));
   float aoOcc = saturate(1.0 - (1.0 - effectiveAO) * aoStrength * (isChara ? 0.34 : 0.62));
   outOcc = float4(1.0, 1.0, 1.0, aoOcc);

   float shirtBounceScale = 1.0 - (1.0 - roomKey) * 0.55 * saturate(dynG);

   // Target 1 (ds-cll_t9): constant ambient rebalance + bent-normal sculpting (AO already applied once above!)
   float3 bounce = max(gi.rgb, 0.0) * giStrength * (isChara ? 0.92 : 1.22) * dirMod * dirKick * shirtBounceScale;
   if (isChara)
   {
      // Restrain strong warm/saturated RTGI bounce on characters so Kishida Mel's pale porcelain skin tone stays faithful at sunset & outdoors
      const float bounceLum = dot(bounce, float3(0.2126, 0.7152, 0.0722));
      bounce = lerp(bounceLum.xxx, bounce, 0.5) / (1.0 + bounceLum / 0.12);
   }
   float targetAmbScale = (isChara ? 0.90 : 0.78) * bentAlign;
   targetAmbScale = clamp(targetAmbScale, isChara ? 0.60 : 0.42, isChara ? 0.98 : 0.88);
   float ambientScale = hasGI ? lerp(1.0, targetAmbScale, saturate(giStrength)) : 1.0;
   float outA = (useShadows > 0.5) ? saturate(sh) : ambientScale;
   outLight = float4(bounce, outA);
}

#endif
