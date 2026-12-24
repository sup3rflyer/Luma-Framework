// DXR 1.1 16-Ray Frustum-Envelope + Lateral Whiskers + Staged Post-Wall Floor/Ceiling Camera Collision (SM 6.5)
// 1 thread group ([16,1,1]) tracing static solid world geometry ONLY (instance mask 0x01; skips FORCE_NON_OPAQUE foliage):
//   Stage 1:
//     lanes  0..4 : room-containment frustum whiskers (game_eye + off*0.30 -> desired_eye + off)
//     lanes  5..9 : sightline frustum whiskers (orig_look + dir*24 + off*0.25 -> desired_eye + off)
//   Stage 2 (after exact segment resolution into gsEye):
//     lanes 10..13: lateral near-plane push-out whiskers (+right, -right, +up, -up) from gsEye
//     lane  14    : post-wall floor probe at gsEye (with slab-detector & underground-hill fallback from origLook.y + 15 cm)
//     lane  15    : post-wall ceiling probe at gsEye
//   Output:
//     uCollideOut[0] = float4(safeEye.xyz, wallFrac)
#include "Luma_BR_DXR_Common.hlsli"

RaytracingAccelerationStructure gTLAS : register(t0);
RWStructuredBuffer<float4> uCollideOut : register(u0);

groupshared float  gsGameFrac[5];
groupshared float  gsLookFrac[5];
groupshared float3 gsEye;
groupshared float  gsWallFrac;
groupshared float  gsPush[4];
groupshared float  gsFloorY;
groupshared float  gsCeilY;

float TraceSolid(float3 ro, float3 rd, float tMin, float tMax)
{
   RayDesc ray;
   ray.Origin = ro;
   ray.Direction = rd;
   ray.TMin = tMin;
   ray.TMax = tMax;
   RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
   q.TraceRayInline(gTLAS, RAY_FLAG_NONE, 0x01, ray);
   while (q.Proceed())
   {
      // Skip FORCE_NON_OPAQUE foliage/alpha-cutout cards without committing so solid walls behind hedges are never missed.
   }
   return (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) ? q.CommittedRayT() : -1.0;
}

float3 GetFrustumOffset(uint idx, float3 right, float3 up, float halfW, float halfH)
{
   if (idx == 1u) return  right * halfW + up * halfH;
   if (idx == 2u) return -right * halfW + up * halfH;
   if (idx == 3u) return  right * halfW - up * halfH;
   if (idx == 4u) return -right * halfW - up * halfH;
   return float3(0.0, 0.0, 0.0);
}

[numthreads(16, 1, 1)]
void main(uint3 gtid : SV_GroupThreadID)
{
   const uint lane = gtid.x;
   const float3 origLook   = litDir0.xyz;
   const float3 gameEye    = litCol0.xyz;
   const float3 desiredEye = litDir1.xyz;

   const float vfov     = clamp(litDir0.w, 0.25, 2.2);
   const float aspect   = clamp(litCol0.w, 1.0, 3.6);
   const float nearClip = clamp(litDir1.w, 5.0, 25.0);

   const float halfH = clamp(nearClip * tan(vfov * 0.5) + 4.0, 10.0, 26.0);
   const float halfW = clamp(halfH * aspect, 16.0, 42.0);

   float3 toLook = origLook - desiredEye;
   float toLookLen = length(toLook);
   float3 fwd = (toLookLen > 1e-3) ? (toLook / toLookLen) : float3(0.0, 0.0, 1.0);
   float3 worldUp = (abs(fwd.y) > 0.96) ? float3(0.0, 0.0, 1.0) : float3(0.0, 1.0, 0.0);
   float3 right = normalize(cross(fwd, worldUp));
   float3 up = normalize(cross(right, fwd));

   // Stage 1: Frustum-envelope room-containment (0..4) and sightline (5..9) whiskers
   if (lane < 5u)
   {
      float3 off = GetFrustumOffset(lane, right, up, halfW, halfH);
      float3 p0 = gameEye + off * 0.30;
      float3 p1 = desiredEye + off;
      float3 delta = p1 - p0;
      float len = length(delta);
      float frac = 1.0;
      if (len > 2.0)
      {
         float hitT = TraceSolid(p0, delta / len, 2.0, len + 18.0);
         if (hitT >= 0.0)
            frac = clamp((hitT - 18.0) / len, 0.0, 1.0);
      }
      gsGameFrac[lane] = frac;
   }
   else if (lane < 10u)
   {
      uint k = lane - 5u;
      float3 off = GetFrustumOffset(k, right, up, halfW, halfH);
      float3 baseDelta = desiredEye - origLook;
      float baseLen = length(baseDelta);
      float frac = 1.0;
      if (baseLen > 36.0)
      {
         float3 baseDir = baseDelta / baseLen;
         float3 p0 = origLook + baseDir * 24.0 + off * 0.25;
         float3 p1 = desiredEye + off;
         float3 seg = p1 - p0;
         float segLen = length(seg);
         if (segLen > 4.0)
         {
            float hitT = TraceSolid(p0, seg / segLen, 1.0, segLen + 18.0);
            if (hitT >= 0.0)
            {
               float hitFromLook = 24.0 + (hitT / segLen) * (baseLen - 24.0);
               frac = clamp((hitFromLook - 18.0) / baseLen, 0.18, 1.0);
            }
         }
      }
      gsLookFrac[k] = frac;
   }

   GroupMemoryBarrierWithGroupSync();

   // Exact segment resolution (P0-B): resolve pGame and pLook along their true respective segments
   if (lane == 0u)
   {
      float minGameFrac = min(gsGameFrac[0], min(min(gsGameFrac[1], gsGameFrac[2]), min(gsGameFrac[3], gsGameFrac[4])));
      float minLookFrac = min(gsLookFrac[0], min(min(gsLookFrac[1], gsLookFrac[2]), min(gsLookFrac[3], gsLookFrac[4])));
      float3 pGame = lerp(gameEye, desiredEye, minGameFrac);
      float3 pLook = lerp(origLook, desiredEye, minLookFrac);
      float3 p = pGame;
      if (minLookFrac < 0.999 && length(pLook - origLook) < length(p - origLook))
         p = pLook;
      gsEye = p;
      gsWallFrac = min(minGameFrac, minLookFrac);
   }

   GroupMemoryBarrierWithGroupSync();

   // Stage 2: Lateral near-plane push-out (10..13) and post-wall floor/ceiling probes (14..15) at gsEye
   if (lane >= 10u && lane <= 13u)
   {
      float3 dir = (lane == 10u) ? right :
                   (lane == 11u) ? -right :
                   (lane == 12u) ? up : -up;
      float reach = (lane < 12u) ? max(halfW + 6.0, 30.0) : max(halfH + 6.0, 24.0);
      float hitT = TraceSolid(gsEye, dir, 1.0, reach);
      gsPush[lane - 10u] = (hitT >= 0.0) ? max(0.0, reach - hitT) : 0.0;
   }
   else if (lane == 14u)
   {
      // Trace down from gsEye.y + 24 cm first so low angles don't catapult onto nearby classroom desks.
      float startY = gsEye.y + 24.0;
      float hitT = TraceSolid(float3(gsEye.x, startY, gsEye.z), float3(0.0, -1.0, 0.0), 1.0, 550.0);
      float upHit = -1.0;
      if (gsEye.y < origLook.y + 15.0)
      {
         float upMax = max(2.0, origLook.y + 20.0 - gsEye.y);
         upHit = TraceSolid(gsEye, float3(0.0, 1.0, 0.0), 1.0, upMax);
      }
      if ((hitT < 0.0 && gsEye.y < origLook.y - 10.0) || upHit >= 0.0)
      {
         // Camera is underneath an elevated terrace/floor slab or underground hill: lift cleanly above the slab.
         startY = origLook.y + 15.0;
         hitT = TraceSolid(float3(gsEye.x, startY, gsEye.z), float3(0.0, -1.0, 0.0), 1.0, 600.0);
      }
      gsFloorY = (hitT >= 0.0) ? (startY - hitT) : -1.0e6;
   }
   else if (lane == 15u)
   {
      float hitT = TraceSolid(gsEye, float3(0.0, 1.0, 0.0), 2.0, 380.0);
      gsCeilY = (hitT >= 0.0) ? (gsEye.y + hitT) : 1.0e6;
   }

   GroupMemoryBarrierWithGroupSync();

   if (lane == 0u)
   {
      float3 safeEye = gsEye;
      // +right hit pushes -right, -right hit pushes +right; +up hit pushes -up, -up hit pushes +up
      safeEye += right * clamp(gsPush[1] - gsPush[0], -26.0, 26.0);
      safeEye += up    * clamp(gsPush[3] - gsPush[2], -20.0, 20.0);
      if (gsFloorY > -1.0e5)
         safeEye.y = max(safeEye.y, gsFloorY + 14.0);
      if (gsCeilY < 1.0e5 && gsCeilY > origLook.y + 50.0)
         safeEye.y = min(safeEye.y, gsCeilY - 20.0);
      uCollideOut[0] = float4(safeEye, gsWallFrac);
   }
}
