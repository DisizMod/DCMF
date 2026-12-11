#pragma once

#include "Data.h"

namespace Apply::OverlayTransform
{
	// The transformation targets in their mode order, None first
	[[nodiscard]] const std::vector<std::string>& TargetNames();
	// The reveal effects in their mode order, None first
	[[nodiscard]] const std::vector<std::string>& RevealNames();
	// Main thread, every frame: the layer's overlay projected from target a_target, turned a_rotation degrees round its centre, the ray turned a_x degrees round
	// the target and moved a_y cm along it, scaled a_scale times from its centre, and revealed by effect a_reveal to a_progress; its own textures back when neither moved, scaled nor being revealed
	void Write(OverlayLayer& a_layer, std::uint32_t a_target, float a_rotation, float a_x, float a_y, float a_scale, std::uint32_t a_reveal, float a_progress);
	// TODO: drop once the transform works in game
	// The moved overlay's own surface as flattened, its centre in the middle, as a shader resource view; none while it is not moved
	[[nodiscard]] void* SurfaceOf(const OverlayLayer& a_layer);
	// TODO: drop once the transform works in game
	// The target's line, the ray and the decal's plane in the world, for drawing over the game
	struct DebugShape
	{
		RE::NiPoint3 axisFrom;
		RE::NiPoint3 axisTo;
		RE::NiPoint3 rayFrom;
		RE::NiPoint3 hit;
		RE::NiPoint3 right;  // the overlay's right and up on the plane, as long as its reach
		RE::NiPoint3 up;
		bool bHit = false;
	};
	[[nodiscard]] std::optional<DebugShape> DebugOf(const OverlayLayer& a_layer);
}
