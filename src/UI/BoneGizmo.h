#pragma once

#include "imgui.h"

namespace UI::BoneGizmo
{
	// The bone the gizmo is on, one at a time
	[[nodiscard]] bool IsOn(RE::FormID a_actor, std::string_view a_bone);
	void Toggle(RE::FormID a_actor, std::string_view a_bone);
	[[nodiscard]] RE::FormID Actor();
	[[nodiscard]] const std::string& Bone();

	// Or one handle alone, for an editor's value: the owner is what holds it
	[[nodiscard]] bool IsOn(const void* a_owner);
	void Toggle(const void* a_owner, std::string_view a_bone, std::string_view a_property);

	// The colour of a bone row's handle: x, y and z, then move x, move y and move z, as the axes go
	[[nodiscard]] std::optional<ImU32> ColourOf(std::string_view a_property);

	// Over the game: the arrows move along the parent's axes, the rings turn about the bone's own. The three angles then
	// the three moves, true when a drag changed them
	bool Draw(RE::NiAVObject* a_bone, std::array<float, 6>& a_values);

	// The one handle on the actor's bone, true when a drag changed the value
	bool DrawOne(RE::TESObjectREFR* a_refr, float& a_value);
}
