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
}
