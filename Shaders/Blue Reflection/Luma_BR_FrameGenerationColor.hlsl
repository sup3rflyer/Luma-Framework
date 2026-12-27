// Color space conversion and foreground-silhouette motion-vector/depth dilation for Frame Generation.

#ifdef DILATE_FG

// Color-aware closest-depth silhouette dilation for Frame Generation:
// Copies foreground character depth + motion vectors ONLY onto adjacent pixels whose post-DLAA color
// actually contains foreground AA fringe (leaving pure background pixels untouched -> zero blocky halo).
cbuffer DilateParams : register(b0)
{
   float4 dilate_params; // x = radius (1 or 2), y = fgAlpha threshold (0 = unconditional), z = dilate_depth (0 or 1), w = unused
};

Texture2D<float>    fg_depth_in  : register(t0);
Texture2D<float2>   fg_mv_in     : register(t1);
Texture2D<float4>   fg_color_in  : register(t2);
RWTexture2D<float>  fg_depth_out : register(u0);
RWTexture2D<float2> fg_mv_out    : register(u1);

static const int2 kDilateOffsets[12] = {
   int2(-1, -1), int2(0, -1), int2(1, -1),
   int2(-1,  0),              int2(1,  0),
   int2(-1,  1), int2(0,  1), int2(1,  1),
   int2( 0, -2), int2(-2, 0), int2(2,  0), int2(0,  2)
};

float3 PerceptualColor(int2 p, uint2 dDim, uint2 cDim)
{
   int2 cp = (cDim.x == dDim.x && cDim.y == dDim.y)
      ? p
      : clamp(int2((float2(p) + 0.5f) * float2(cDim) / float2(dDim)), int2(0, 0), int2(cDim) - 1);
   float3 rgb = max(fg_color_in.Load(int3(cp, 0)).rgb, 0.0f);
   // Log-compressed perceptual space so both dark socks (0.01) and bright HDR sky (10.0) get uniform fringe sensitivity
   return log2(1.0f + min(rgb, 32.0f) * 8.0f) * (1.0f / 8.0f);
}

[numthreads(8, 8, 1)]
void dilate_fg_cs(uint3 id : SV_DispatchThreadID)
{
   uint2 dim, cDim;
   fg_depth_out.GetDimensions(dim.x, dim.y);
   fg_color_in.GetDimensions(cDim.x, cDim.y);
   if (any(id.xy >= dim)) return;

   const int2 maxP = int2(dim) - 1;
   const int2 p = int2(id.xy);
   const float centerD = fg_depth_in.Load(int3(p, 0));
   const float2 centerMV = fg_mv_in.Load(int3(p, 0));

   // Ring 1 (3x3, 1-px radius): covers sub-pixel Halton jitter (+/-0.5 px) + DLAA AA filter footprint
   float bestD1 = centerD;
   int2 bestQ1 = p;
   [unroll] for (uint i = 0u; i < 8u; i++)
   {
      const int2 q = clamp(p + kDilateOffsets[i], int2(0, 0), maxP);
      const float qd = fg_depth_in.Load(int3(q, 0));
      if (qd < bestD1)
      {
         bestD1 = qd;
         bestQ1 = q;
      }
   }

   float outD = centerD;
   float2 outMV = centerMV;
   const float invCenterZ = max(1.0f - centerD, 1e-6f);
   const float invBestZ1 = max(1.0f - bestD1, 1e-6f);

   bool dilated = false;
   if (invBestZ1 > invCenterZ * 1.001f)
   {
      const float2 bestMV1 = fg_mv_in.Load(int3(bestQ1, 0));
      const float2 diff1 = bestMV1 - centerMV;
      if (dot(diff1, diff1) > 4.0f)
      {
         if (dilate_params.z > 0.5f) outD = bestD1;
         outMV = bestMV1;
         dilated = true;
      }
   }

   // Ring 2 (+/-2 px cardinal): ONLY when post-DLAA color genuinely contains foreground fringe (never fattens pure background!)
   if (!dilated && dilate_params.x > 1.5f)
   {
      float bestD2 = centerD;
      int2 bestQ2 = p;
      [unroll] for (uint j = 8u; j < 12u; j++)
      {
         const int2 q = clamp(p + kDilateOffsets[j], int2(0, 0), maxP);
         const float qd = fg_depth_in.Load(int3(q, 0));
         if (qd < bestD2)
         {
            bestD2 = qd;
            bestQ2 = q;
         }
      }
      const float invBestZ2 = max(1.0f - bestD2, 1e-6f);
      if (invBestZ2 > invCenterZ * 1.001f)
      {
         const float2 bestMV2 = fg_mv_in.Load(int3(bestQ2, 0));
         const float2 diff2 = bestMV2 - centerMV;
         if (dot(diff2, diff2) > 4.0f)
         {
            const int2 stepBg = clamp(p - bestQ2, int2(-1, -1), int2(1, 1));
            const int2 qBg = clamp(p + stepBg, int2(0, 0), maxP);
            const float bgD = fg_depth_in.Load(int3(qBg, 0));
            const float invBgZ = max(1.0f - bgD, 1e-6f);
            if (invBgZ <= invCenterZ * 1.005f)
            {
               const float3 cP  = PerceptualColor(p, dim, cDim);
               const float3 cFg = PerceptualColor(bestQ2, dim, cDim);
               const float3 cBg = PerceptualColor(qBg, dim, cDim);
               const float3 fgDir = cFg - cBg;
               const float fgDir2 = dot(fgDir, fgDir);
               const float fgAlpha = (fgDir2 > 2e-4f) ? saturate(dot(cP - cBg, fgDir) / fgDir2) : 0.0f;
               if (fgAlpha >= max(dilate_params.y, 0.08f))
               {
                  if (dilate_params.z > 0.5f) outD = bestD2;
                  outMV = bestMV2;
               }
            }
         }
      }
   }

   fg_depth_out[id.xy] = outD;
   fg_mv_out[id.xy] = outMV;
}

#else

Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);

static const float3x3 kRec709ToRec2020 =
{
   0.627403914f, 0.329283038f, 0.043313048f,
   0.069097289f, 0.919540405f, 0.011362316f,
   0.016391439f, 0.088013308f, 0.895595253f
};

static const float3x3 kRec2020ToRec709 =
{
    1.660491002f, -0.587641139f, -0.072849863f,
   -0.124550475f,  1.132899897f, -0.008349422f,
   -0.018150763f, -0.100578898f,  1.118729661f
};

static const float kM1 = 0.1593017578125f;
static const float kM2 = 78.84375f;
static const float kC1 = 0.8359375f;
static const float kC2 = 18.8515625f;
static const float kC3 = 18.6875f;

float3 LinearToPQ(float3 normalized_nits)
{
   float3 y = pow(saturate(normalized_nits), kM1);
   return pow((kC1 + kC2 * y) / (1.0f + kC3 * y), kM2);
}

float3 PQToLinear(float3 pq)
{
   float3 y = pow(saturate(pq), 1.0f / kM2);
   return pow(max(y - kC1, 0.0f) / max(kC2 - kC3 * y, 1e-6f), 1.0f / kM1);
}

[numthreads(8, 8, 1)]
void encode_pq_cs(uint3 id : SV_DispatchThreadID)
{
   uint2 dim;
   dst.GetDimensions(dim.x, dim.y);
   if (any(id.xy >= dim)) return;
   // Transform scRGB -> BT.2020 BEFORE clamping >= 0 so valid BT.2020 wide-gamut colors (negative BT.709 channels) are preserved!
   float3 scrgb = src[id.xy].rgb;
   scrgb = isfinite(scrgb) ? scrgb : 0.0f;
   float3 rec2020 = max(mul(kRec709ToRec2020, scrgb), 0.0f);
   dst[id.xy] = float4(LinearToPQ(rec2020 * (80.0f / 10000.0f)), 1.0f);
}

[numthreads(8, 8, 1)]
void decode_pq_cs(uint3 id : SV_DispatchThreadID)
{
   uint2 dim;
   dst.GetDimensions(dim.x, dim.y);
   if (any(id.xy >= dim)) return;
   float3 rec2020 = PQToLinear(src[id.xy].rgb) * (10000.0f / 80.0f);
   dst[id.xy] = float4(mul(kRec2020ToRec709, rec2020), 1.0f);
}

#endif
