#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
// This include is needed to allow reading shader types from c++.
#include "../../../Source/Core/includes/shader_types.h"
#endif

// Mirrors c++ name spaces.
namespace CB
{
	// Define the game specific cbuffer settings here. They don't need 4 bytes alignment.
	struct LumaGameSettings
	{
		float HDRHighlights; // Strength of the light above SDR white, 0 turns HDR off
		float HDREffects; // Extra light of effects and glowing surfaces, 0 for none
		float HDRHighlightDechroma; // MacLeod-Boynton cone-space highlight desaturation (0 = pure chroma, 1 = filmic dechroma)
	};
	
	// Define the game specific cbuffer (instance/pass) data here
	struct LumaGameData
	{
		float DLAA; // 1 if the scene of this frame is already free of jagged edges
		float JitterX; // Then the depth buffer and everything made from it is moved by this many pixels
		float JitterY;
	};
}

#endif // LUMA_GAME_CB_STRUCTS
