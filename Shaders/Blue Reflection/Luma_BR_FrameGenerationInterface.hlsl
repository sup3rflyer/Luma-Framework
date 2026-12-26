// For the frame generation: puts the interface back onto the generated picture.
// The generated one is made from pictures without the interface, and of the last real frame there is one with and one without it. Where they differ is interface, but how much of the scene shows through it?
// Around each pixel this fits "with = share * without + color", which is what blending does. Then the scene below moves on by that share, and the interface stays where it is:
//  - opaque interface: the picture with it doesn't follow the scene at all, the share is 0, and the pixel is the one of the real frame
//  - see-through panels: the scene below them moves like the one next to them
//  - no interface: the generated picture, unchanged

Texture2D<float4> generated : register(t0);
Texture2D<float4> with_interface : register(t1);
Texture2D<float4> without_interface : register(t2);
RWTexture2D<float4> result : register(u0);

cbuffer Constants : register(b0)
{
   float interface_white; // The brightest that the interface can be, in gamma space
};

static const int size = 8, border = 4, block = size + 2 * border;
groupshared float3 with_block[block * block];
groupshared float3 without_block[block * block];
groupshared uint differs;

// The game blends its interface in gamma space
float3 Encode(float3 color)
{
   return sign(color) * pow(abs(color), 1.0 / 2.2);
}

float3 Decode(float3 color)
{
   return sign(color) * pow(abs(color), 2.2);
}

[numthreads(size, size, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint index : SV_GroupIndex)
{
   uint2 dimensions;
   with_interface.GetDimensions(dimensions.x, dimensions.y);
   const int2 origin = int2(group.xy * size) - border;
   if (index == 0) differs = 0;
   GroupMemoryBarrierWithGroupSync();
   // Every thread loads 4 of the 256 pixels
   [unroll]
   for (uint i = 0; i < 4; i++)
   {
      const uint at = index + i * size * size;
      const int2 pixel = clamp(origin + int2(at % block, at / block), 0, int2(dimensions) - 1);
      const float3 a = with_interface[pixel].rgb, b = without_interface[pixel].rgb;
      with_block[at] = Encode(a);
      without_block[at] = Encode(b);
      if (any(a != b)) InterlockedOr(differs, 1);
   }
   GroupMemoryBarrierWithGroupSync();

   const int2 pixel = int2(group.xy * size + thread.xy);
   if (any(pixel >= int2(dimensions))) return;
   const float4 between = generated[pixel];
   if (differs == 0)
   {
      result[pixel] = between;
      return;
   }
   float3 mean_with = 0.0, mean_without = 0.0;
   float with_squares = 0.0, without_squares = 0.0, products = 0.0, difference = 0.0;
   const int2 center = int2(thread.xy) + border;
   int x, y;
   [unroll]
   for (y = -4; y <= 4; y += 2)
   {
      [unroll]
      for (x = -4; x <= 4; x += 2)
      {
         const uint at = (center.y + y) * block + center.x + x;
         const float3 a = with_block[at], b = without_block[at];
         mean_with += a;
         mean_without += b;
         with_squares += dot(a, a);
         without_squares += dot(b, b);
         products += dot(a, b);
         difference = max(difference, max(abs(a.r - b.r), max(abs(a.g - b.g), abs(a.b - b.b))));
      }
   }
   const uint at = center.y * block + center.x;
   const float3 full = with_block[at], scene = without_block[at];
   difference = max(difference, max(abs(full.r - scene.r), max(abs(full.g - scene.g), abs(full.b - scene.b))));
   if (difference == 0.0 || all(full == scene)) // The second one: next to the interface
   {
      result[pixel] = between;
      return;
   }
   mean_with /= 25.0;
   mean_without /= 25.0;
   const float with_variance = max(with_squares / 25.0 - dot(mean_with, mean_with), 0.0);
   const float without_variance = max(without_squares / 25.0 - dot(mean_without, mean_without), 0.0);
   const float covariance = max(products / 25.0 - dot(mean_with, mean_without), 0.0);
   float share = covariance / (without_variance + 1e-6);
   share *= covariance * covariance / (with_variance * without_variance + 1e-10); // How well that fits. It doesn't at the edges of letters, and they have to stay
   // Whatever the interface adds is between black and white. So a dark panel in front of a bright sky lets hardly anything through, or it would be brighter, and the same goes for bright letters in front of something dark.
   // Without this, an edge of the scene that happens to run along a letter leaves dark or bright splinters there
   const float3 not_black = scene > 0.02 ? full / max(scene, 0.02) : 1.0;
   const float3 room = interface_white - scene;
   const float3 not_white = room > 0.02 ? (interface_white - full) / max(room, 0.02) : 1.0;
   const float3 limit = min(not_black, not_white);
   share = min(share, min(limit.r, min(limit.g, limit.b)));
   result[pixel] = float4(Decode(full + saturate(share) * (Encode(between.rgb) - scene)), 1.0);
}
