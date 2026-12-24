// Shared by the passes of our ambient occlusion and bounce light. See "ambient_occlusion.h" for where they run.
// Positions are in view space: x right, y up, looking along -z, in world units (a character is about 155 high).

// The game's constants of the deferred lighting of the scene (0x130D9397, package "ds-cll")
cbuffer _Globals : register(b0)
{
  float4 litDir[2];
  float4 litCol[2];
  float4 vEye;
  float fOccAlbScl;
  float emScl;
  float4 vClstZPrm;
  int nClstPtch[2];
  float2 vFadeDist;
  row_major float4x4 mV2W;
  row_major float4x4 mP2W;
  float4 vAmbOccRat;
}

// The game's constants of its own AO (0xDEA3D80A, package "hbao"), copied when it runs: radius, strength and the distance where it ends are the artists'.
// It has two sets of everything, for materials with and without a stencil bit. They were the same in all saved frames, so only the first is used
cbuffer GameAO : register(b1)
{
  float4 vResolutionParam;
  float4 vDepthParam;     // Scale and offset that turn depth into 1 / distance
  float4 vViewParam;      // Scale and offset that turn the position on screen into a view direction
  float4 vRadiusParam[2]; // w: largest radius in pixels of half the resolution
  float4 vRadiusParam2[2];// x: radius. zw: scale and offset of the distance where it ends
  float4 vRayParam[2];
  float4 vOccParam[2];    // x: strength, y: largest darkening
  uint nSwitchRef;
}

cbuffer AOSettings : register(b2)
{
  float2 size;            // Of the half resolution buffers
  float2 fullSize;
  float strength;         // Sliders, 1 = default
  float bounce;
  uint frame;             // Changes the pattern of the samples in every frame. 0: it always stays the same
  uint level;             // Of the depth pyramid
  float2 dlJitter;        // Full-res DLAA viewport jitter in pixels (0 when DLAA is off or in standalone ao_test)
  float contactShadows;   // 1 = enable full-res screen-space contact shadows into shadow mask alpha, 0 = off
  float dlPad;
}

static const float PI = 3.14159265;
static const float kSky = 1e-7; // 1 / distance of the sky: so far away that nothing reaches it

float InverseDistance(float depth) { return depth == 1.0 ? kSky : max(depth * vDepthParam.x + vDepthParam.y, kSky); } // Linear on screen, so averages of a flat surface stay on it

float3 ViewPosition(float2 uv, float inverseDistance) { return float3((uv - dlJitter / fullSize) * vViewParam.xy + vViewParam.zw, -1.0) / inverseDistance; }

float2 ProjectViewToUV(float3 vp) { return ((vp.xy / max(-vp.z, 1e-4) - vViewParam.zw) / vViewParam.xy) + dlJitter / fullSize; }

float3 DecodeNormal(float2 e) // Of the GBuffer, 0 to 1
{
  e = e * 2.0 - 1.0;
  float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
  if (n.z < 0.0) n.xy = (1.0 - abs(n.yx)) * (n.xy >= 0.0 ? 1.0 : -1.0);
  return normalize(n);
}

float Luminance(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
