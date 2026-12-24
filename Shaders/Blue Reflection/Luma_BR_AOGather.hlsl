// Ambient occlusion and one bounce of light, at half the resolution.
// For a few planes through the line of sight, 32 bits note which directions are blocked (a "visibility bitmask"). Every sample blocks only the directions that it really covers, with a limited thickness:
// railings, hair or leaves throw no wide halos. The light of a sample counts for the directions that nothing nearer has blocked yet.
#include "Includes/AmbientOcclusion.hlsl"

#ifndef SLICES
#define SLICES 3
#endif
#ifndef STEPS
#define STEPS 16
#endif

Texture2D<float> inDistance : register(t0);
Texture2D<float4> inNormal : register(t1);
Texture2D<float4> inLight : register(t2);
RWTexture2D<float4> outLight : register(u0); // rgb: bounce light, a: blocked share of the surroundings

static const float kBounceRadius = 540.0;        // World units (5.4 m reach for soft sunlit room/ground GI bounce)
static const float kBounceScreen = 4.5;          // Largest radius on screen, compared to that of the occlusion
static const float kThickness = 14.0;            // Max physical depth thickness behind distant surfaces
static const float kThicknessGrowth = 0.10;      // Per unit of distance from the receiver
static const float kHorizonBias = 0.20;          // ~11.5 deg elevation floor above tangent plane
static const float kLevels = 5.0;

uint Bits(float from, float to, float rounding) // Sectors between two positions from 0 to 1. The average over all roundings (0 to 1) is exact
{
  const uint a = min(uint(saturate(from) * 32.0 + rounding), 32), b = min(uint(saturate(to) * 32.0 + rounding), 32);
  if (b <= a) return 0;
  const uint count = b - a;
  return (count >= 32 ? 0xFFFFFFFFu : ((1u << count) - 1u)) << a;
}

// Where a direction lies on the half circle over the surface, from 0 to 1. Each step of this receives the same share of the light (cosine).
// Measured against the surface itself with a horizon angle bias (kHorizonBias) so 0-degree flat details (papers pinned to notice boards,
// thin books on desks) cast zero dark halo, while real concave corners (45-90 deg) still occlude strongly.
float Sector(float3 direction, float3 normal, float3 along, float side)
{
  const float rawUp = dot(direction, normal) * rsqrt(max(dot(direction, direction), 1e-8));
  const float up = saturate((rawUp - kHorizonBias) / (1.0 - kHorizonBias));
  const float sine = up > 0.0 ? sqrt(saturate(1.0 - up * up)) * (rawUp > 0.1 && dot(direction, along) * side < 0.0 ? -side : side) : side;
  return 0.5 + 0.5 * sine;
}

static const uint kBayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (any(id.xy >= uint2(size))) return;
  const float inverseDistance = inDistance.Load(int3(id.xy, 0));
  const float distance = 1.0 / inverseDistance;
  const float end = vRadiusParam2[0].z != 0.0 ? abs(vRadiusParam2[0].w / vRadiusParam2[0].z) : 1e9; // The game stops here with a hard edge
  const float fade = saturate((1.2 * end - distance) / (0.4 * end));
  if (inverseDistance <= kSky || fade <= 0.0) { outLight[id.xy] = 0.0; return; }

  const float2 pixel = id.xy + 0.5;
  const float3 position = ViewPosition(pixel / size, inverseDistance);
  const float3 normal = inNormal.Load(int3(id.xy, 0)).xyz;
  const float3 view = normalize(-position);

  const float pixelsPerUnit = size.x / abs(vViewParam.x) * inverseDistance;
  const float screenRadius = vRadiusParam[0].w * size.y / vResolutionParam.y;
  const float radius = min(vRadiusParam2[0].x, screenRadius / pixelsPerUnit);  // Of the occlusion
  const float reach = max(radius, min(kBounceRadius, screenRadius * kBounceScreen / pixelsPerUnit)); // Of the light
  const float reachPixels = reach * pixelsPerUnit;
  if (reachPixels < 1.5) { outLight[id.xy] = 0.0; return; }

  // 16 planes and 16 offsets, each once in every 4x4 pixels. Which offset goes with which plane changes from block to block: in 4x4 blocks each plane has met all offsets.
  // The filter afterwards averages over exactly these areas
  const uint index = (kBayer[(id.x & 3) + (id.y & 3) * 4] + frame * 7) & 15;
  const uint block = (kBayer[(id.x >> 2 & 3) + (id.y >> 2 & 3) * 4] + frame * 3) & 15;
  const float turn = (index + (block + 0.5) / 16.0) / 16.0;
  const uint reversed = (index & 1) << 3 | (index & 2) << 1 | (index & 4) >> 1 | (index & 8) >> 3;
  const float jitter = ((reversed ^ block) + 0.5) / 16.0;
  const float rounding = ((index * 5 + block * 3 & 15) + 0.5) / 16.0;

  float3 light = 0.0;
  float blocked = 0.0, total = 0.0;
  for (uint slice = 0; slice < SLICES; slice++)
  {
    float2 direction; // On screen, y up
    sincos((slice + turn) * (PI / SLICES), direction.y, direction.x);
    const float3 inPlane = float3(direction, 0.0);
    const float3 tangent = inPlane - view * dot(inPlane, view);
    const float3 axis = normalize(cross(inPlane, view));
    const float3 projected = normal - axis * dot(normal, axis);
    const float weight = length(projected);
    if (weight < 1e-3) continue;
    const float3 along = cross(projected, axis) * (dot(cross(projected, axis), tangent) < 0.0 ? -1.0 : 1.0); // In the surface, towards "direction"

    uint mask = 0;
    float sliceBlocked = 0.0;
    float3 sliceLight = 0.0;
    for (uint s = 0; s < STEPS; s++)
    {
      const float t = (s + jitter) / STEPS;
      const float offset = max(t * t * reachPixels, 1.0 + s * 0.7);
      const float mip = clamp(floor(log2(offset) - 4.5), 0.0, kLevels - 1.0);
      const float texel = exp2(mip);
      const uint2 levelSize = max(uint2(size) >> uint(mip), 1);
      [unroll] for (int side = -1; side <= 1; side += 2)
      {
        const int2 at = int2(floor((pixel + float2(direction.x, -direction.y) * (offset * side)) / texel));
        if (any(at < 0) || any(at >= int2(levelSize))) continue;
        const float3 other = ViewPosition((at + 0.5) * texel / size, inDistance.Load(int3(at, mip)));
        const float3 delta = other - position;
        const float squared = dot(delta, delta);
        const float dist = sqrt(max(squared, 1e-6));
        const float rise = dot(delta, normal);
        // Proportional thickness at close range so sub-cm papers/decals never masquerade as 15cm slabs
        const float thickness = min(kThickness, 0.40 * dist + 0.6) + kThicknessGrowth * dist;
        const float3 back = delta - view * thickness;
        const float front = Sector(delta, normal, along, side);
        const float behind = Sector(back, normal, along, side);
        const uint bits = Bits(min(front, behind), max(front, behind), rounding) & ~mask;
        if (bits == 0) continue;
        mask |= bits;
        const float share = countbits(bits) / 32.0;
        // Suppress wide dark halos from flat < 2cm papers/decals on walls & desks while keeping full occlusion on real 3D corners & props
        const float riseFade = smoothstep(0.7, 2.8, rise);
        sliceBlocked += share * riseFade * saturate(1.0 - squared / (radius * radius));
        [branch] if (bounce > 0.0)
        {
          const float facing = saturate(-dot(inNormal.Load(int3(at, mip)).xyz, delta) * rsqrt(squared) * 4.0); // Only the side that we see sends out this light
          sliceLight += share * facing * saturate(2.0 - 2.0 * squared / (reach * reach)) * inLight.Load(int3(at, mip)).rgb;
        }
      }
    }
    blocked += sliceBlocked * weight;
    light += sliceLight * weight;
    total += weight;
  }
  outLight[id.xy] = float4(light, blocked) * (fade / max(total, 1e-3));
}
