// Unpacks D3D11 Stream-Output clip-space vertices (stored in a shared 4096xH R32G32B32A32_FLOAT texture)
// into a linear D3D12 float3 world-space vertex buffer for dynamic skinned character BLAS building.
// Dispatched per-triangle: if ANY vertex of a triangle has non-finite components or |w| < 1e-6, all 3 vertices
// collapse to finite (0, 0, 0) so no triangle can ever flip active<->inactive across BLAS PERFORM_UPDATE refits!
#include "Luma_BR_DXR_Common.hlsli"

Texture2D<float4> tClipVerts : register(t1);
RWStructuredBuffer<float3> uWorldVerts : register(u0);

bool TryUnpackClipVert(uint idx, out float3 outWorld)
{
   outWorld = float3(0.0, 0.0, 0.0);
   uint2 coord = uint2(idx & 4095u, idx >> 12u);
   float4 clip = tClipVerts.Load(int3(coord, 0));
   if (!all(isfinite(clip)) || dot(clip, clip) < 1e-12)
      return false;
   // Direct homogeneous unprojection (mP2W = inv(mW2P)) avoids any clip.w == 0 singularity for vertices straddling the eye plane!
   float4 wp = mul(clip, mP2W);
   if (!all(isfinite(wp)) || abs(wp.w) < 1e-6)
      return false;
   float3 p = wp.xyz / wp.w;
   if (!all(isfinite(p)) || any(abs(p) > 1e7))
      return false;
   outWorld = p;
   return true;
}

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
   uint triCount = uint(screenSize.z) / 3u;
   uint tri = id.x;
   if (tri >= triCount) return;

   uint baseIdx = tri * 3u;
   float3 p0, p1, p2;
   bool ok0 = TryUnpackClipVert(baseIdx + 0u, p0);
   bool ok1 = TryUnpackClipVert(baseIdx + 1u, p1);
   bool ok2 = TryUnpackClipVert(baseIdx + 2u, p2);
   if (ok0 && ok1 && ok2)
   {
      uWorldVerts[baseIdx + 0u] = p0;
      uWorldVerts[baseIdx + 1u] = p1;
      uWorldVerts[baseIdx + 2u] = p2;
   }
   else
   {
      uWorldVerts[baseIdx + 0u] = float3(0.0, 0.0, 0.0);
      uWorldVerts[baseIdx + 1u] = float3(0.0, 0.0, 0.0);
      uWorldVerts[baseIdx + 2u] = float3(0.0, 0.0, 0.0);
   }
}
