// Averages the sample patterns of our ambient occlusion, along the same surface only. Two passes:
//  0: 4x4 pixels, in which all planes were used once
//  1: the light over 4x4 such blocks, in which each plane was used with all offsets. The occlusion over half of that, so that contacts stay crisp
#include "Includes/AmbientOcclusion.hlsl"

Texture2D<float> inDistance : register(t0);
Texture2D<float4> inNormal : register(t1);
Texture2D<float4> inLight : register(t2);
RWTexture2D<float4> outLight : register(u0);

// 5x5 samples with half of the outermost ones: exactly 4 "spread" wide
float4 Average(int2 center, int spread)
{
  const float inverseDistance = inDistance.Load(int3(center, 0));
  const float3 position = ViewPosition((center + 0.5) / size, inverseDistance);
  const float3 normal = inNormal.Load(int3(center, 0)).xyz;
  const float tolerance = 1.0 / (abs(vViewParam.x) / size.x / inverseDistance * 4.0 + 0.5); // Distance from the surface, in relation to the size of a pixel
  float4 sum = 0.0, nearSum = 0.0;
  float total = 0.0, nearTotal = 0.0;
  for (int y = -2; y <= 2; y++)
  {
    for (int x = -2; x <= 2; x++)
    {
      const int2 at = center + int2(x, y) * spread;
      if (any(at < 0) || any(at >= int2(size))) continue;
      const float3 offset = ViewPosition((at + 0.5) / size, inDistance.Load(int3(at, 0))) - position;
      const float3 otherNormal = inNormal.Load(int3(at, 0)).xyz;
      const float off = abs(dot(offset, normal)) + abs(dot(offset, otherNormal));
      const float kernel = (abs(x) == 2 ? 0.5 : 1.0) * (abs(y) == 2 ? 0.5 : 1.0);
      const float weight = kernel * saturate(1.5 - off * tolerance) * saturate(dot(normal, otherNormal) * 2.0 - 0.6);
      const float nearWeight = kernel * saturate(1.5 - dot(offset, offset) * tolerance * tolerance * 0.02) + 1e-3;
      const float4 value = inLight.Load(int3(at, 0));
      sum += value * weight;
      total += weight;
      nearSum += value * nearWeight;
      nearTotal += nearWeight;
    }
  }
  // Pixels without any others of the same surface (outlines, thin things) would stay as single dots: they take the average of what is near
  return lerp(nearSum / nearTotal, sum / max(total, 1e-3), saturate(total * 0.5 - 0.5));
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (any(id.xy >= uint2(size))) return;
  if (inDistance.Load(int3(id.xy, 0)) <= kSky) { outLight[id.xy] = 0.0; return; }
#if LAST
  const float occlusion = Average(id.xy, 2).a;
  outLight[id.xy] = float4(bounce > 0.0 ? Average(id.xy, 4).rgb : 0.0, occlusion);
#else
  outLight[id.xy] = Average(id.xy, 1);
#endif
}
