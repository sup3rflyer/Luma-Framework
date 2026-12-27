// Light from battle effects, spells, fragments and particles, and from the glowing surfaces of the world (vending machines, corals, lamps), on what is around them. See "vfx_lights.h".
// All of it stays on the graphics card, only the number of lights is read back for the statistics.
//   VFX_PASS == 0: Reduces the picture to 32x18 tiles of up to two emitters each (one group per tile). VFX_EMISSION == 0: the effects layer and its depth. 1: the glow in the GBuffer.
//   VFX_PASS == 1: Gathers the emitters into lights in world space, that live on from frame to frame. VFX_EMISSION == 0: 8 for the effects. 1: 14 for the surfaces. Neither can take one from the other.
//   VFX_PASS == 2: The game's lists of point and spot lights with ours behind them, and the constants of the light culling with the higher counts.
//   VFX_PASS == 3: The same for the five lists that the lighting shaders read. Here our lights lose what the game's own lights nearby already do.
// Units: centimeters, and the game's linear light before exposure. The game's lighting has no 1 / pi: color = albedo * light * falloff * N.L

#ifndef VFX_EMISSION
#define VFX_EMISSION 0
#endif

static const uint TilesX = 32, TilesY = 18, Layers = 2;
static const uint EmitterCount = TilesX * TilesY * Layers;
static const uint EffectCount = 8, EmissionCount = 14, LightTotal = EffectCount + EmissionCount; // The same as in "vfx_lights.h"
static const float Pi = 3.14159265;
static const float FadeStart = 4000.0, FadeEnd = 6000.0; // Emitters further away than this don't light anything

struct Emitter
{
	float3 Position;
	float Spread;    // Standard deviation of the position
	float3 Flux;     // Radiance * area
	float Luminance; // Of the flux. 0: empty
	float3 Normal;   // Average, so it is short if they point everywhere. 0 for effects
	float Padding;
};

struct VfxLight
{
	float3 Position;
	float Size;
	float3 Flux;
	float Hold;    // Seconds until it may get darker
	float3 Normal; // As above
	float Retired; // Above 0: makes room for something more important. This is what its luminance was
};
// In the buffer: the lights of the effects, those of the surfaces, and one more for each of the two: Position = (limit of the total flux, its hold time, total flux of all lights)

cbuffer Settings : register(b0)
{
	float EffectStrength;   // 1 is the brightness of the game's own spell lights. 0: there are none
	float EmissionStrength;
	float DeltaTime;        // Seconds since the last update
	uint HasEmitters;       // 0: nothing was drawn, the lights only fade out
	uint ResetHistory;      // The lights are from long ago, or were never written
	uint GameLights;        // Sizes of the game's lists
	uint GameSpots;
	uint SceneOffset;       // Where the matrices are, see "Scene"
}

float Luminance(float3 color)
{
	return dot(color, float3(0.2126, 0.7152, 0.0722));
}

// "isfinite()" is removed by the compiler
bool IsFinite(float4 v)
{
	return all((asuint(v) & 0x7F800000u) != 0x7F800000u);
}

float GetExposure(Texture2D<float> tex)
{
	const float exposure = tex.Load(int3(0, 0, 0)); // 0 if it isn't there
	return IsFinite(exposure.xxxx) && exposure > 0.001 ? clamp(exposure, 0.05, 20.0) : 1.0;
}

#if VFX_PASS == 0 || VFX_PASS == 1

ByteAddressBuffer Scene : register(t2); // Constants of the game's deferred lighting. "ds-cll", the matrices of "ds-cllrr" are 160 bytes further back

struct View
{
	float3 Eye, Forward;
	float3 Center, X, Y; // Center + X * ndc.x + Y * ndc.y is where a pixel looks at, at a view depth of 1
	float3x3 Rotation;   // Normals to the world
	float4x4 ToWorld;    // From the normalized device coordinates, depth included
};

float3 GetEye()
{
	return asfloat(Scene.Load3(64)); // vEye
}

View GetView()
{
	View view;
	view.Eye = GetEye();
	view.Rotation[0] = asfloat(Scene.Load3(SceneOffset + 144)); // mV2W
	view.Rotation[1] = asfloat(Scene.Load3(SceneOffset + 160));
	view.Rotation[2] = asfloat(Scene.Load3(SceneOffset + 176));
	view.Forward = -normalize(view.Rotation[2]);        // The camera looks along -Z
	float4x4 m;                                         // mP2W
	m[0] = asfloat(Scene.Load4(SceneOffset + 208));
	m[1] = asfloat(Scene.Load4(SceneOffset + 224));
	m[2] = asfloat(Scene.Load4(SceneOffset + 240));
	m[3] = asfloat(Scene.Load4(SceneOffset + 256));
	view.ToWorld = m;
	float3 rays[3];
	[unroll]
	for (uint i = 0; i < 3; i++)
	{
		const float4 p = mul(float4(i == 1, i == 2, 0.5, 1.0), m); // Any depth will do
		const float3 ray = p.xyz / p.w - view.Eye;
		rays[i] = ray / dot(ray, view.Forward);
	}
	view.Center = rays[0];
	view.X = rays[1] - rays[0];
	view.Y = rays[2] - rays[0];
	return view;
}

float GetFade(float distance)
{
	return 1.0 - smoothstep(FadeStart, FadeEnd, distance);
}

#endif

#if VFX_PASS == 0

RWStructuredBuffer<Emitter> Emitters : register(u0);

static const uint TileCells = 16, CellCount = TileCells * TileCells; // Many threads with little to do each are a lot faster than few with a long loop
SamplerState LinearClamp : register(s0);

groupshared float4 gsPosition[CellCount]; // w = depth
groupshared float4 gsFlux[CellCount];     // w = luminance
groupshared float4 gsNormal[CellCount];   // w = variance of the position

#if VFX_EMISSION

groupshared float2 gsUp[CellCount];       // How far everything that glows points up, also what is too dark to be an emitter, and the weight of that

// As the deferred lighting of the scene ("ds-cll") reads them
Texture2D<float4> Albedo : register(t0);
Texture2D<float4> Specular : register(t1); // F0, and in bit 0 of the alpha whether the pixel glows
Texture2D<float4> Normals : register(t3);
Texture2D<float4> Emission : register(t4);
Texture2D<float> Depth : register(t5);
Texture2D<uint2> Stencil : register(t6);   // 1: what "ds-cll" lights. 2: characters, 66: their skin, 4: water, 0: sky

// The glow of the leaves on the ground is painted light, not a lamp, and there is a lot of it: what points up has to be brighter to count
float GetEmissionWeight(float brightness, float up)
{
	const float ground = smoothstep(0.1, 0.4, up);
	return smoothstep(lerp(0.22, 0.80, ground), lerp(0.40, 1.50, ground), brightness);
}

// The bumps of the ground have sides that get past this. But as a whole, a tile of ground points up (0.53 and more), and one of corals, windows or lamps doesn't (0.45 and less)
float GetTileWeight()
{
	float2 sum = 0.0;
	[loop]
	for (uint i = 0; i < CellCount; i++)
		sum += gsUp[i];
	return 1.0 - smoothstep(0.42, 0.58, sum.x / max(sum.y, 1e-9));
}

float3 DecodeNormal(float2 encoded, View view)
{
	const float2 e = encoded * 2.0 - 1.0;
	float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
	if (n.z < 0.0)
		n.xy = (1.0 - abs(e.yx)) * float2(e.x >= 0.0 ? 1.0 : -1.0, e.y >= 0.0 ? 1.0 : -1.0);
	return normalize(mul(n, view.Rotation));
}

void ReadCell(uint2 cell, uint index)
{
	uint2 size;
	Depth.GetDimensions(size.x, size.y);
	const View view = GetView();
	const uint2 cells = uint2(TilesX, TilesY) * TileCells;
	const uint2 first = cell * size / cells & ~3u, last = (cell + 1) * size / cells & ~3u; // Whole groups of 4x4 pixels (4x faster emission tile reduction for 14 smooth lights)
	const float pixelArea = 8.0 * length(view.X) * length(view.Y) * 4.0 / (float(size.x) * float(size.y)); // Of eight pixels (2 samples standing for 4x4=16), at a depth of 1
	const bool timesAlbedo = asfloat(Scene.Load(84)) >= 0.0; // emScl. The game has both

	float4 sum = 0.0;      // w = luminance
	float4 position = 0.0; // From the camera, w = depth
	float3 normal = 0.0;
	float square = 0.0;
	float2 up = 0.0;
	[loop]
	for (uint y = first.y; y < last.y; y += 4)
	{
		[loop]
		for (uint x = first.x; x < last.x; x += 4)
		{
			// Hardly anything glows, and this looks at four pixels at once
			const uint4 flags = (uint4)(Specular.GatherAlpha(LinearClamp, float2(x + 1, y + 1) / size) * 255.0 + 0.5) & 1;
			if (!any(flags))
				continue;
			// Two of them are enough, in a chequered pattern. Each stands for eight pixels of the 4x4 block
			const bool odd = (((x ^ y) >> 1) & 2) != 0;
			[unroll]
			for (uint i = 0; i < 2; i++)
			{
				const uint flag = i == 0 ? (odd ? flags.z : flags.w) : (odd ? flags.x : flags.y);
				if (flag == 0)
					continue;
				const uint2 at = uint2(x + (odd ? 1 - i : i), y + i);
				const int3 pixel = int3(at, 0);
				const float depth = Depth.Load(pixel);
				if (!(depth < 0.9999) || (Stencil.Load(pixel).y & 3) != 1)
					continue;
				const float4 emission = Emission.Load(pixel);
				float3 light = emission.rgb * (emission.a * 32.0);
				if (timesAlbedo)
				{
					const float3 reflected = Albedo.Load(pixel).rgb * (1.0 - Specular.Load(pixel).rgb);
					light *= reflected;
				}
				light = clamp(light, 0.0, 64.0); // Also removes NaN
				const float brightness = max(light.r, max(light.g, light.b));
				if (brightness <= 0.05)
					continue;
				const float3 n = DecodeNormal(Normals.Load(pixel).xy, view);
				const float2 ndc = (float2(at) + 0.5) / size * float2(2.0, -2.0) + float2(-1.0, 1.0);
				const float4 world = view.ToWorld[0] * ndc.x + view.ToWorld[1] * ndc.y + view.ToWorld[2] * depth + view.ToWorld[3];
				const float3 offset = world.xyz / world.w - view.Eye;
				const float z = dot(offset, view.Forward);
				light *= pixelArea * z * z * GetFade(length(offset));
				if (!IsFinite(float4(offset, Luminance(light))) || !IsFinite(n.xyzz))
					continue;
				up += float2(n.y, 1.0) * Luminance(light);
				light *= GetEmissionWeight(brightness, n.y);
				const float l = Luminance(light);
				sum += float4(light, l);
				position += float4(offset, z) * l;
				square += dot(offset, offset) * l;
				normal += n * l;
			}
		}
	}
	gsUp[index] = up;
	if (sum.w > 0.0)
	{
		position /= sum.w;
		gsPosition[index] = float4(view.Eye + position.xyz, position.w);
		gsFlux[index] = sum;
		gsNormal[index] = float4(normal / sum.w, max(square / sum.w - dot(position.xyz, position.xyz), 0.0));
	}
}

#else

Texture2D<float4> Effects : register(t0);
Texture2D<float4> Moments : register(t1); // Luminance * (n, n * n, 1), and the same alpha as the effects. n = depth / (depth + 400), so it can't leave the range of 16 bits before the effects do
Texture2D<float> Exposure : register(t3);

// What covers the scene is no light, if it is grey: smoke. Coloured effects cover it just as much, and do glow.
// Faint haze in front of everything would add up to a lot of flux, so it loses weight.
float3 GetLight(float4 effects)
{
	const float3 color = clamp(effects.rgb, 0.0, 32.0);
	const float grey = min(color.r, min(color.g, color.b)) / max(max(color.r, max(color.g, color.b)), 1e-4);
	const float3 light = max(color - (1.0 - saturate(effects.a)) * 0.5 * grey, 0.0);
	const float m = max(light.r, max(light.g, light.b)), m4 = m * m * m * m;
	return light * (m4 / (m4 + 0.3 * 0.3 * 0.3 * 0.3));
}

void ReadCell(uint2 cell, uint index)
{
	uint2 size;
	Effects.GetDimensions(size.x, size.y);
	const View view = GetView();
	const float2 cells = float2(TilesX, TilesY) * TileCells;
	const float2 cellStart = cell / cells, cellSize = 1.0 / cells;
	const float2 cellNdc = (cellStart + cellSize * 0.5) * float2(2.0, -2.0) + float2(-1.0, 1.0);
	const float rayLength = length(view.Center + view.X * cellNdc.x + view.Y * cellNdc.y);
	// Every sample is a 2x2 bilinear average; 2x2 taps per cell = 1024 bilinear taps per 32x18 tile (4x faster at 4K for 8 smooth lights)
	const uint2 steps = clamp((uint2)ceil(cellSize * size * 0.25), 1, 2);

	float3 sum = 0.0;
	float2 center = 0.0;
	float3 depth = 0.0; // Sums of n, n * n and their weight
	[loop]
	for (uint y = 0; y < steps.y; y++)
	{
		[loop]
		for (uint x = 0; x < steps.x; x++)
		{
			const float2 uv = cellStart + (float2(x, y) + 0.5) / steps * cellSize;
			const float4 effects = Effects.SampleLevel(LinearClamp, uv, 0);
			const float4 moments = Moments.SampleLevel(LinearClamp, uv, 0);
			if (!IsFinite(effects) || !IsFinite(moments) || moments.z <= 1e-4)
				continue;
			const float2 n = saturate(moments.xy / moments.z);
			// The haze far away is as bright as what is near, and covers a hundred times the area: it must not count, and neither must the sky
			const float3 light = GetLight(effects) * GetFade(400.0 * n.x / max(1.0 - n.x, 1e-3) * rayLength);
			const float l = Luminance(light);
			sum += light;
			center += uv * l;
			depth += float3(n, 1.0) * l;
		}
	}
	if (depth.z > 1e-6)
	{
		const float n = clamp(depth.x / depth.z, 0.002, 0.99);
		const float z = 400.0 * n / (1.0 - n);
		const float slope = 400.0 / ((1.0 - n) * (1.0 - n)); // Of the depth over n
		const float2 ndc = center / depth.z * float2(2.0, -2.0) + float2(-1.0, 1.0);
		const float area = length(view.X) * length(view.Y) * 4.0 * cellSize.x * cellSize.y / (steps.x * steps.y) * z * z;
		const float3 flux = sum * area / GetExposure(Exposure);
		const float4 position = float4(view.Eye + (view.Center + view.X * ndc.x + view.Y * ndc.y) * z, z);
		if (IsFinite(position) && IsFinite(flux.rgbb))
		{
			gsPosition[index] = position;
			gsFlux[index] = float4(flux, Luminance(flux));
			// Several sprites behind each other. No wider than the depth itself, the precision ends somewhere
			gsNormal[index] = float4(0.0, 0.0, 0.0, min(max(depth.y / depth.z - n * n - 2e-4, 0.0) * slope * slope, z * z * 0.25));
		}
	}
}

#endif

[numthreads(TileCells, TileCells, 1)]
void main(uint3 group : SV_GroupID, uint3 cell : SV_GroupThreadID, uint index : SV_GroupIndex)
{
	gsPosition[index] = 0.0;
	gsFlux[index] = 0.0;
	gsNormal[index] = 0.0;
	ReadCell(group.xy * TileCells + cell.xy, index);
	GroupMemoryBarrierWithGroupSync();
	if (index >= Layers)
		return;

	// Something near and something far in the same tile become two emitters
	float weight = 0.0, mean = 0.0, square = 0.0;
	uint i;
	[loop]
	for (i = 0; i < CellCount; i++)
	{
		const float l = gsFlux[i].w, d = log(max(gsPosition[i].w, 1.0));
		weight += l;
		mean += l * d;
		square += l * d * d;
	}
	mean /= max(weight, 1e-9);
	const bool split = square / max(weight, 1e-9) - mean * mean > 0.25 * 0.25;

	float4 flux = 0.0;
	float3 position = 0.0;
	float4 normal = 0.0;
	[loop]
	for (i = 0; i < CellCount; i++)
	{
		const uint layer = split && log(max(gsPosition[i].w, 1.0)) > mean;
		if (layer != index)
			continue;
		flux += gsFlux[i];
		position += gsPosition[i].xyz * gsFlux[i].w;
		normal += gsNormal[i] * gsFlux[i].w;
	}
	Emitter emitter = (Emitter)0;
	if (flux.w > 0.0)
	{
		position /= flux.w;
		normal /= flux.w;
		[loop]
		for (i = 0; i < CellCount; i++)
		{
			const uint layer = split && log(max(gsPosition[i].w, 1.0)) > mean;
			const float3 d = gsPosition[i].xyz - position;
			if (layer == index)
				normal.w += dot(d, d) * gsFlux[i].w / flux.w;
		}
		emitter.Position = position;
		emitter.Spread = sqrt(normal.w);
		emitter.Flux = flux.rgb;
		emitter.Luminance = flux.w;
		emitter.Normal = normal.xyz;
#if VFX_EMISSION
		const float tileWeight = GetTileWeight();
		emitter.Flux *= tileWeight;
		emitter.Luminance *= tileWeight;
#endif
	}
	Emitters[(group.y * TilesX + group.x) * Layers + index] = emitter;
}

#elif VFX_PASS == 1

StructuredBuffer<Emitter> Emitters : register(t0);
RWStructuredBuffer<VfxLight> Lights : register(u0);

#if VFX_EMISSION
static const uint LightCount = EmissionCount, FirstLight = EffectCount, StateIndex = LightTotal + 1;
#else
static const uint LightCount = EffectCount, FirstLight = 0, StateIndex = LightTotal;
#endif

static const uint Threads = 192, Share = EmitterCount / Threads; // Each thread has a few emitters
static const uint Helpers = Threads / LightCount;                 // Each light has some threads that sum up its emitters
static const float FarApart = 300.0;     // From here on, emitters are apart for certain
static const float SeedShare = 0.004;    // Of all importance, for a light of its own
static const float LeastFlux = 1.5e-5;   // Over the square of the distance to the camera, for any importance
static const float Faintest = 0.5;       // Flux at which a light is gone. A tenth of a percent of white at 30 cm
// Time constants in seconds. A light doesn't get darker for "HoldTime" after it was at its brightest, so anything that flashes 4 times per second or more is steady
static const float AttackTime = 0.03, ReleaseTime = 0.09, HoldTime = 0.12, MoveTime = 0.05, FullSwingTime = 0.1, RetireTime = 0.04;
static const float RetireGain = 2.0;     // How much more important the new one has to be. Without this, two of them could take turns

groupshared float4 gsEmitter[EmitterCount]; // w = luminance
groupshared float gsNearest[EmitterCount];  // Square of the distance to the nearest light
groupshared float4 gsSeed[LightCount];      // w = 1: used, -1: retired, 0: free
groupshared uint gsValue[LightCount];       // What would be missing without the light, as in "gsBest"
groupshared float4 gsTarget[LightCount];    // Center of the emitters of a light, their luminance
groupshared float4 gsSum[Threads];
groupshared float3 gsNormalSum[Threads];
groupshared float2 gsTotal;                 // Flux, importance
groupshared float3 gsLimit;
groupshared uint gsBest;

// Of what the player sees, not of what the lamp emits: a coral forest 40 m away has a hundred times the flux of the orb next to Hinako
float GetImportance(float4 emitter, float3 eye)
{
	const float3 d = emitter.xyz - eye;
	const float squared = dot(d, d), flux = emitter.w / (squared + 300.0 * 300.0);
	return flux > LeastFlux ? sqrt(flux * GetFade(sqrt(squared))) : 0.0; // The flux has faded with the distance already, so this is linear
}

// x = nearest light, y and z = squares of the distances to it and to the one after it
uint GetNearest(float3 position, out float2 distances)
{
	uint nearest = 0;
	distances = 1e30;
	[loop]
	for (uint k = 0; k < LightCount; k++)
	{
		const float3 d = gsSeed[k].xyz - position;
		const float distance = gsSeed[k].w > 0.0 ? dot(d, d) : 2e30;
		if (distance < distances.x)
		{
			distances = float2(distance, distances.x);
			nearest = k;
		}
		else
			distances.y = min(distances.y, distance);
	}
	return nearest;
}

uint GetNearest(float3 position)
{
	float2 distances;
	return GetNearest(position, distances);
}

bool IsOnScreen(float3 position)
{
	const View view = GetView();
	const float3 offset = position - view.Eye;
	const float z = dot(offset, view.Forward);
	const float3 ray = offset / max(z, 1.0) - view.Center;
	const float2 ndc = float2(dot(ray, view.X) / dot(view.X, view.X), dot(ray, view.Y) / dot(view.Y, view.Y));
	return z > 1.0 && all(abs(ndc) < 0.97);
}

[numthreads(Threads, 1, 1)]
void main(uint thread : SV_GroupIndex)
{
	const float dt = clamp(DeltaTime, 0.0, 0.1);
	const uint first = thread * Share;
	const float3 eye = GetEye();
	uint i, k;

	float importance[Share];
	float2 mine = 0.0;
	[loop]
	for (i = 0; i < Share; i++)
	{
		Emitter emitter = (Emitter)0;
		if (HasEmitters != 0)
			emitter = Emitters[first + i];
		gsEmitter[first + i] = float4(emitter.Position, emitter.Luminance);
		importance[i] = GetImportance(float4(emitter.Position, emitter.Luminance), eye);
		mine += float2(emitter.Luminance, importance[i]);
	}
	gsSum[thread] = mine.xyyy;

	VfxLight light = (VfxLight)0;
	if (thread <= LightCount && ResetHistory == 0)
	{
		light = Lights[thread < LightCount ? FirstLight + thread : StateIndex];
		if (!IsFinite(float4(light.Position, light.Size)) || !IsFinite(float4(light.Flux, light.Hold)) || !IsFinite(float4(light.Normal, light.Retired)))
			light = (VfxLight)0;
	}
	const float current = Luminance(light.Flux); // For the lights
	const bool used = thread < LightCount && current > 0.0;
	if (thread < LightCount)
	{
		gsSeed[thread] = float4(light.Position, !used ? 0.0 : light.Retired > 0.0 ? -1.0 : 1.0);
		gsValue[thread] = 0;
	}
	else if (thread == LightCount)
		gsLimit = light.Position;
	GroupMemoryBarrierWithGroupSync();

	if (thread == 0)
	{
		float2 total = 0.0;
		[loop]
		for (i = 0; i < Threads; i++)
			total += gsSum[i].xy;
		gsTotal = total;
		gsBest = 0;
	}
	GroupMemoryBarrierWithGroupSync();

	// If all lights are taken, the least important one makes room for something that is far from all of them and matters more
	const float scale = 1048575.0 / max(gsTotal.y * FarApart * FarApart, 1e-9);
	[loop]
	for (i = 0; i < Share; i++)
	{
		float2 distances;
		const uint nearest = GetNearest(gsEmitter[first + i].xyz, distances);
		const uint2 values = min(importance[i] * min(distances, FarApart * FarApart) * scale, 1048575.0);
		InterlockedMax(gsBest, values.x);
		InterlockedMax(gsValue[nearest], values.y);
	}
	GroupMemoryBarrierWithGroupSync();
	if (thread == 0)
	{
		uint weakest = 0;
		bool full = true;
		[loop]
		for (k = 0; k < LightCount; k++)
		{
			full = full && gsSeed[k].w > 0.0;
			if (gsValue[k] < gsValue[weakest])
				weakest = k;
		}
		if (full && float(gsBest) > max(SeedShare * 1048575.0, gsValue[weakest] * RetireGain))
			gsSeed[weakest].w = -1.0;
		gsBest = 0;
	}
	GroupMemoryBarrierWithGroupSync();
	const bool retired = used && gsSeed[min(thread, LightCount - 1)].w < 0.0;
	if (retired && light.Retired <= 0.0)
		light.Retired = current;
	[loop]
	for (i = 0; i < Share; i++)
	{
		float2 distances;
		GetNearest(gsEmitter[first + i].xyz, distances);
		gsNearest[first + i] = distances.x;
	}
	GroupMemoryBarrierWithGroupSync();

	// Free lights go to the most important emitter that is far from all others
	[loop]
	for (k = 0; k < LightCount; k++)
	{
		const bool free = gsSeed[k].w == 0.0;
		uint best = 0;
		[loop]
		for (i = 0; i < Share; i++)
			best = max(best, (uint)min(importance[i] * min(gsNearest[first + i], FarApart * FarApart) * scale, 1048575.0) << 11 | (first + i));
		if (free)
			InterlockedMax(gsBest, best);
		GroupMemoryBarrierWithGroupSync();
		if (thread == 0 && free && float(gsBest >> 11) > SeedShare * 1048575.0)
			gsSeed[k] = float4(gsEmitter[gsBest & 2047].xyz, 1.0);
		GroupMemoryBarrierWithGroupSync();
		if (thread == 0)
			gsBest = 0;
		if (free && gsSeed[k].w > 0.0)
		{
			[loop]
			for (i = first; i < first + Share; i++)
			{
				const float3 d = gsSeed[k].xyz - gsEmitter[i].xyz;
				gsNearest[i] = min(gsNearest[i], dot(d, d));
			}
		}
		GroupMemoryBarrierWithGroupSync();
	}

	// Every light moves to the center of the emitters that are closest to it. From here on, "gsNearest" is the index of the light
	float4 target = 0.0;
	const uint helped = thread / Helpers; // The light that this thread helps
	[loop]
	for (uint round = 0; round < 3; round++)
	{
		[loop]
		for (i = first; i < first + Share; i++)
			gsNearest[i] = GetNearest(gsEmitter[i].xyz);
		GroupMemoryBarrierWithGroupSync();
		float4 part = 0.0;
		if (helped < LightCount && gsSeed[helped].w > 0.0)
		{
			[loop]
			for (i = thread % Helpers; i < EmitterCount; i += Helpers)
			{
				if ((uint)gsNearest[i] == helped)
					part += float4((gsEmitter[i].xyz - eye) * gsEmitter[i].w, gsEmitter[i].w);
			}
		}
		gsSum[thread] = part;
		GroupMemoryBarrierWithGroupSync();
		if (thread < LightCount)
		{
			target = 0.0;
			[loop]
			for (i = 0; i < Helpers; i++)
				target += gsSum[thread * Helpers + i];
			target.xyz = target.w > 0.0 ? target.xyz / target.w + eye : light.Position;
			gsTarget[thread] = target;
			if (target.w > 0.0 && round < 2)
				gsSeed[thread].xyz = target.xyz;
		}
		GroupMemoryBarrierWithGroupSync();
	}

	// What the emitters of each light have in common
	float4 fluxPart = 0.0; // w = variance
	float3 normalPart = 0.0;
	if (helped < LightCount && gsTarget[helped].w > 0.0)
	{
		const float4 center = gsTarget[helped];
		[loop]
		for (i = thread % Helpers; i < EmitterCount; i += Helpers)
		{
			if ((uint)gsNearest[i] != helped || gsEmitter[i].w <= 0.0)
				continue;
			const Emitter emitter = Emitters[i];
			const float3 d = gsEmitter[i].xyz - center.xyz;
			fluxPart += float4(emitter.Flux, (dot(d, d) + emitter.Spread * emitter.Spread) * gsEmitter[i].w / center.w);
			normalPart += emitter.Normal * (gsEmitter[i].w / center.w);
		}
	}
	gsSum[thread] = fluxPart;
	gsNormalSum[thread] = normalPart;
	GroupMemoryBarrierWithGroupSync();

	// Over time
	const float release = exp(-dt / ReleaseTime), attack = 1.0 - exp(-dt / AttackTime);
	if (thread < LightCount)
	{
		float3 flux = 0.0, normal = 0.0;
		float variance = 0.0;
		[loop]
		for (i = 0; i < Helpers; i++)
		{
			flux += gsSum[thread * Helpers + i].rgb;
			variance += gsSum[thread * Helpers + i].w;
			normal += gsNormalSum[thread * Helpers + i];
		}
		if (target.w > 0.0)
		{
			const float move = used ? 1.0 - exp(-dt / MoveTime) : 1.0;
			light.Position = lerp(light.Position, target.xyz, move);
			light.Size = lerp(light.Size, sqrt(variance), move);
			light.Normal = lerp(light.Normal, normal, move);
		}
		if (retired)
		{
			light.Flux *= exp(-dt / RetireTime);
			light.Hold = 0.0;
		}
		else if (target.w >= current && target.w > 0.0)
		{
			light.Flux = lerp(light.Flux, flux, attack);
			light.Hold = HoldTime;
		}
		else
		{
			// The camera looks away: the light is likely still there for a moment
			light.Hold -= target.w > 0.0 || IsOnScreen(light.Position) ? dt : dt * 0.25;
			if (light.Hold <= 0.0)
				light.Flux = lerp(flux, light.Flux, release);
			light.Hold = max(light.Hold, 0.0);
		}
		if (target.w <= 0.0 && Luminance(light.Flux) < max(Faintest, light.Retired * 0.02))
			light = (VfxLight)0;
		gsTarget[thread] = float4(light.Flux, Luminance(light.Flux)); // "gsSum" is still being read
	}
	GroupMemoryBarrierWithGroupSync();
	if (thread > LightCount)
		return;

	// Emitters that change from one light to another would count twice for a moment: together, the lights are never brighter than all emitters, with the same smoothing
	float limit = gsLimit.x, hold = gsLimit.y;
	if (gsTotal.x >= limit)
	{
		limit = lerp(limit, gsTotal.x, attack);
		hold = HoldTime;
	}
	else
	{
		hold -= dt * (gsTotal.x > 0.0 ? 1.0 : 0.25);
		if (hold <= 0.0)
			limit = lerp(gsTotal.x, limit, release);
		hold = max(hold, 0.0);
	}
	if (limit < Faintest && gsTotal.x <= 0.0)
		limit = 0.0;
	// And as a flash can fill the whole picture, all light needs some time to get brighter
	float sum = 0.0;
	[unroll]
	for (k = 0; k < LightCount; k++)
		sum += gsTarget[k].w;
	const float total = min(min(sum, limit), gsLimit.z + max(gsLimit.z, gsTotal.x) * dt / FullSwingTime);

	if (thread < LightCount)
	{
		light.Flux *= sum > total ? total / sum : 1.0;
		Lights[FirstLight + thread] = light;
	}
	else
	{
		light.Position = float3(limit, hold, total);
		Lights[StateIndex] = light;
	}
}

#else

Buffer<float4> GamePositions : register(t0); // w = radius, 0: off
ByteAddressBuffer GameConstants : register(t1); // Of the light culling, 400 bytes. 48: number of point lights, 52: of spot lights
StructuredBuffer<VfxLight> Lights : register(t2);
Texture2D<float> Exposure : register(t5);

static const uint CountOffset = 48, SpotCountOffset = 52;
// Over the physical flux of what is visible. That of the effects fits the light that the game's artists place next to their brightest spell
static const float EffectGain = 16.0, EmissionGain = 10.0;
static const float BrightestLight = 2.5; // On a surface right at the light

// Our lights are points, or spots without an edge for surfaces that face one way: the light of a vending machine goes to where its window looks, and nothing gets behind it.
// Without a lobe, a spot is the same as a point. So nothing changes in the moment when a light goes from one list to the other.
struct WorldLight
{
	float3 Position;
	float Radius;
	float3 Color;
	float Offset; // Falloff: 1 / (Offset + distance * distance), the game's type 1
	float3 Direction; // Where it shines to
	float Lobe;       // 0: point, 1: cosine
};

WorldLight GetLight(uint index)
{
	const VfxLight light = Lights[index];
	WorldLight result = (WorldLight)0;
	const bool emission = index >= EffectCount;
	const float flux = Luminance(light.Flux);
	// What is small on the screen would never be seen in the light around it
	const float boost = clamp(sqrt((emission ? 1500.0 : 4000.0) / max(flux, 1.0)), 1.0, emission ? 4.0 : 3.0);
	const float strength = emission ? EmissionGain * max(EmissionStrength, 0.0) : EffectGain * max(EffectStrength, 0.0);
	result.Color = lerp(flux, light.Flux, 0.75) * (strength * boost / Pi); // A bit less colour, for the skin
	const float l = Luminance(result.Color);
	const bool valid = l > 0.0 && IsFinite(float4(light.Position, l));
	result.Position = valid ? light.Position : 0.0;
	const float coherence = valid ? length(light.Normal) : 0.0;
	if (!emission && valid)
		result.Position.y += min(light.Size * 0.5, 80.0); // A circle on the ground would only light it at a grazing angle
	else if (coherence > 0.1)
	{
		result.Direction = light.Normal / coherence;
		result.Position += result.Direction * 20.0;
		result.Lobe = smoothstep(0.5, 0.9, coherence);
	}
	result.Offset = max(max(light.Size * light.Size, 400.0), l / BrightestLight);
	// The game cuts lights off at their radius: at 0.002 incident irradiance (<= 0.0007 after albedo*N.L), invisible in dark rooms
	// while keeping 3D cluster footprint ~2.5x tighter than 0.0008 / 100 m in crystal-dense Commons!
	const float strongest = max(result.Color.r, max(result.Color.g, result.Color.b));
	result.Radius = valid ? min(sqrt(max(strongest * GetExposure(Exposure) / 0.002 - result.Offset, 0.0)), 4500.0) : 0.0;
	result.Color = valid ? result.Color : 0.0;
	return result;
}

uint GetGameLightCount()
{
	return min(GameConstants.Load(CountOffset), GameLights);
}

uint GetGameSpotCount()
{
	return min(GameConstants.Load(SpotCountOffset), GameSpots);
}

#if VFX_PASS == 2

Buffer<float4> GameSpotPositions : register(t6);
RWBuffer<float4> Positions : register(u0);
RWByteAddressBuffer Constants : register(u1);
RWBuffer<float4> SpotPositions : register(u2);

[numthreads(64, 1, 1)]
void main(uint id : SV_DispatchThreadID)
{
	// Every light has a place in both lists, and is off in one of them
	const uint count = GetGameLightCount(), spots = GetGameSpotCount();
	if (id < count)
		Positions[id] = GamePositions[id];
	else if (id < count + LightTotal)
	{
		const WorldLight light = GetLight(id - count);
		Positions[id] = float4(light.Position, light.Lobe > 0.0 ? 0.0 : light.Radius);
	}
	if (id < spots)
		SpotPositions[id] = GameSpotPositions[id];
	else if (id < spots + EmissionCount)
	{
		const WorldLight light = GetLight(id - spots + EffectCount);
		SpotPositions[id] = float4(light.Position, light.Lobe > 0.0 ? light.Radius : 0.0);
	}
	if (id < 100)
		Constants.Store(id * 4, id * 4 == CountOffset ? count + LightTotal : id * 4 == SpotCountOffset ? spots + EmissionCount : GameConstants.Load(id * 4));
}

#else

Buffer<float3> GameAttributes : register(t3); // Two for each light: color, falloff
Buffer<uint> GameTypes : register(t4);
Buffer<float3> GameSpotAttributes : register(t6); // Five: position, direction from the lit side to the light, color, falloff, (square of the radius, y, z). saturate(cosine * z + y) is the cone
Buffer<uint> GameSpotTypes : register(t7);
RWBuffer<float4> Positions : register(u0);
RWBuffer<float4> Attributes : register(u1);
RWBuffer<uint> Types : register(u2);
RWBuffer<float4> SpotAttributes : register(u3);
RWBuffer<uint> SpotTypes : register(u4);

// Next to an effect or a lamp, the game often has a light for it already. Both light the surroundings at this distance, so that is where they are compared
static const float CompareDistance = 150.0;

float GetAmount(float3 color, float3 falloff, uint type)
{
	const float d = CompareDistance;
	const float amount = type == 2 ? saturate(exp(-d * d * falloff.x) * falloff.y) : 1.0 / max(dot(falloff, float3(1.0, d, d * d)), 1e-6);
	return max(Luminance(color) * amount, 0.0);
}

float GetOverlap(WorldLight light, float3 position)
{
	const float reach = clamp(sqrt(light.Offset) * 1.5, 200.0, 600.0);
	const float x = saturate(1.0 - length(light.Position - position) / reach);
	return light.Radius > 0.0 ? smoothstep(0.0, 0.7, x) : 0.0;
}

[numthreads(64, 1, 1)]
void main(uint id : SV_DispatchThreadID)
{
	const uint count = GetGameLightCount(), spots = GetGameSpotCount();
	uint i, k;
	if (id < count)
	{
		Positions[id] = GamePositions[id];
		Attributes[id * 2] = float4(GameAttributes[id * 2], 0.0);
		Attributes[id * 2 + 1] = float4(GameAttributes[id * 2 + 1], 0.0);
		Types[id] = GameTypes[id];
	}
	if (id < spots)
	{
		[unroll]
		for (i = 0; i < 5; i++)
			SpotAttributes[id * 5 + i] = float4(GameSpotAttributes[id * 5 + i], 0.0);
		SpotTypes[id] = GameSpotTypes[id];
	}
	const bool isPoint = id >= count && id < count + LightTotal, isSpot = id >= spots && id < spots + EmissionCount;
	if (!isPoint && !isSpot)
		return;
	WorldLight ours[LightTotal];
	[unroll]
	for (k = 0; k < LightTotal; k++)
		ours[k] = GetLight(k);

	[loop]
	for (uint list = 0; list < 2; list++)
	{
		if (list == 0 ? !isPoint : !isSpot)
			continue;
		const WorldLight light = ours[list == 0 ? id - count : id - spots + EffectCount];
		const bool on = light.Radius > 0.0 && (list == 1) == (light.Lobe > 0.0);

		// Every light of the game is only taken off once, shared by those of ours that are close to it
		float left = 1.0;
		[loop]
		for (i = 0; on && i < min(count, 1024) + min(spots, 1024); i++)
		{
			const bool spot = i >= min(count, 1024);
			const uint s = i - min(count, 1024);
			float4 game;
			if (spot)
				game = float4(GameSpotAttributes[s * 5], GameSpotAttributes[s * 5 + 4].x);
			else
				game = GamePositions[i];
			const float overlap = game.w > 0.0 ? GetOverlap(light, game.xyz) : 0.0;
			if (overlap <= 0.0)
				continue;
			float amount;
			if (spot)
				amount = GetAmount(GameSpotAttributes[s * 5 + 2], GameSpotAttributes[s * 5 + 3], GameSpotTypes[s]) * saturate(GameSpotAttributes[s * 5 + 4].y + GameSpotAttributes[s * 5 + 4].z);
			else
				amount = GetAmount(GameAttributes[i * 2], GameAttributes[i * 2 + 1], GameTypes[i]);
			float sum = 0.0;
			[loop]
			for (k = 0; k < LightTotal; k++)
				sum += GetOverlap(ours[k], game.xyz) * Luminance(ours[k].Color) / (ours[k].Offset + CompareDistance * CompareDistance);
			if (IsFinite(float4(sum, amount, overlap, 0.0)))
				left -= overlap * saturate(amount / max(sum, 1e-6));
		}
		const float3 color = on ? light.Color * saturate(left) : 0.0;
		const float3 falloff = float3(max(light.Offset, 1.0), 0.0, 1.0);
		if (list == 0)
		{
			Positions[id] = float4(light.Position, on ? light.Radius : 0.0);
			Attributes[id * 2] = float4(color, 0.0);
			Attributes[id * 2 + 1] = float4(falloff, 0.0);
			Types[id] = 1;
		}
		else
		{
			SpotAttributes[id * 5] = float4(light.Position, 0.0);
			SpotAttributes[id * 5 + 1] = float4(-light.Direction, 0.0);
			SpotAttributes[id * 5 + 2] = float4(color, 0.0);
			SpotAttributes[id * 5 + 3] = float4(falloff, 0.0);
			SpotAttributes[id * 5 + 4] = float4(on ? light.Radius * light.Radius : 0.0, 1.0 - light.Lobe, light.Lobe, 0.0);
			SpotTypes[id] = 1;
		}
	}
}

#endif

#endif
