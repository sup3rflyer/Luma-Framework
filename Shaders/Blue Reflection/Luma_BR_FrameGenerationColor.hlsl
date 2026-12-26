// Color space conversion for DX12 Frame Generation backends that expect display-encoded HDR10 PQ/BT.2020
// instead of linear scRGB FP16 (NVIDIA DLSS-G and Intel XeSS-FG).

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
   float3 scrgb = max(src[id.xy].rgb, 0.0f);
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
