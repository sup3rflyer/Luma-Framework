// Offline 3D DXR 1.1 Diagnostic Viewport Shader (SM 6.5)
// Traces primary + shadow rays from any arbitrary perspective or top-down orthographic camera directly against
// a captured Blue Reflection TLAS (dxr_scene.bin) to inspect geometry, missing walls/windows, instance masks,
// character body/hair alignment, and RT shadow coverage from any angle.
#include "Luma_BR_DXR_Common.hlsli"

RaytracingAccelerationStructure gTLAS : register(t0);
StructuredBuffer<DXRInstanceMeta> tInstMeta : register(t1);

RWTexture2D<float4> uOut : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
   uint2 dim = uint2(screenSize.xy);
   if (any(id.xy >= dim)) return;

   float2 uv = (float2(id.xy) + 0.5) / screenSize.xy;
   float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
   uint mode = uint(jitterAndMisc.w);
   bool isOrtho = (jitterAndMisc.z > 0.5);

   RayDesc ray;
   if (isOrtho)
   {
      // Top-down orthographic camera: vEye.xyz = center, vEye.w = half_extent (world units)
      float halfExt = max(vEye.w, 100.0);
      float aspect = screenSize.x / max(screenSize.y, 1.0);
      ray.Origin = float3(vEye.x + ndc.x * halfExt * aspect, vEye.y, vEye.z - ndc.y * halfExt);
      ray.Direction = float3(0.0, -1.0, 0.0);
      ray.TMin = 1.0;
      ray.TMax = 20000.0;
   }
   else
   {
      // Perspective camera using mP2W + vEye.xyz
      float4 farW = mul(float4(ndc.x, ndc.y, 0.9, 1.0), mP2W);
      float3 farPos = farW.xyz / max(abs(farW.w), 1e-6);
      ray.Origin = vEye.xyz;
      ray.Direction = normalize(farPos - vEye.xyz);
      ray.TMin = 1.0;
      ray.TMax = 25000.0;
   }

   RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
   q.TraceRayInline(gTLAS, RAY_FLAG_NONE, 0xFF, ray);
   q.Proceed();

   if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
   {
      float sky = saturate(0.5 + 0.5 * ray.Direction.y);
      uOut[id.xy] = float4(lerp(float3(0.06, 0.08, 0.14), float3(0.18, 0.28, 0.48), sky), 1.0);
      return;
   }

   float hitT = q.CommittedRayT();
   float3 hitPos = ray.Origin + ray.Direction * hitT;
   uint instID = q.CommittedInstanceID();
   uint primID = q.CommittedPrimitiveIndex();
   float2 bary = q.CommittedTriangleBarycentrics();
   float edge = min(min(bary.x, bary.y), 1.0 - bary.x - bary.y);
   float wire = 1.0 - smoothstep(0.0, 0.035, edge);

   DXRInstanceMeta meta = tInstMeta[instID];
   float3 albedo = meta.albedoAndFlags.rgb;
   bool isChara = meta.albedoAndFlags.w > 0.5;
   bool isHair = isChara && (albedo.r < 0.45);
   // Subtle per-primitive shading hash so faces remain distinguishable without vertex normals
   float triHash = frac(sin(float(primID * 127u + instID * 311u)) * 43758.5453);
   float facet = 0.78 + 0.22 * triHash;

   // Secondary hardware RT sun shadow ray (exact 0x05 shadow mask!)
   float3 sunDir = normalize(-litDir0.xyz);
   RayDesc sray;
   sray.Origin = hitPos + sunDir * 2.0 - ray.Direction * 1.0;
   sray.Direction = sunDir;
   sray.TMin = 0.5;
   sray.TMax = 15000.0;
   RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> sq;
   sq.TraceRayInline(gTLAS, RAY_FLAG_NONE, 0x05, sray);
   sq.Proceed();
   float sunVis = (sq.CommittedStatus() == COMMITTED_TRIANGLE_HIT) ? 0.0 : 1.0;

   float3 col = 0.0;
   if (mode == 0u)
   {
      // Shaded 3D + RT sun shadows + subtle wireframe
      float3 base = dot(albedo, albedo) > 1e-4 ? albedo : float3(0.58, 0.60, 0.65);
      col = base * facet * (ambCol.rgb * 0.65 + litCol0.rgb * (0.75 * sunVis));
      col = lerp(col, float3(0.05, 0.06, 0.09), wire * 0.20);
   }
   else if (mode == 1u)
   {
      // Mask / Entity classification + wireframe:
      //  Lime = Hair BLAS, Magenta = Skinned Body BLAS, Cyan = Static Room, Warm Yellow = Other
      float3 tag = isHair ? float3(0.25, 0.98, 0.35)
                 : isChara ? float3(0.95, 0.22, 0.78)
                 : float3(0.18, 0.72, 0.92);
      col = tag * (0.55 + 0.45 * facet) * (0.55 + 0.45 * sunVis);
      col = lerp(col, float3(0.02, 0.02, 0.03), wire * 0.45);
   }
   else if (mode == 2u)
   {
      // Logarithmic hit distance heat map
      float d = saturate(log2(1.0 + hitT * 0.02) / 7.0);
      col = float3(d, 1.0 - abs(d * 2.0 - 1.0), 1.0 - d);
   }
   else
   {
      // Pure RT shadow visibility (0x05)
      col = float3(sunVis, sunVis, sunVis);
   }

   uOut[id.xy] = float4(col, 1.0);
}
