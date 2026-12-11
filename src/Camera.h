#pragma once

namespace Camera
{
	// What the free camera frames while the menu is open
	enum class Framing : std::uint8_t
	{
		kDefault,
		kFace,
		kBody
	};

	// Hooks FreeCameraState::Update; false when the slot could not be patched
	bool Install();

	// Any thread: the framing the menu asks for, applied at the next frame
	void Request(Framing a_framing);
	[[nodiscard]] Framing Requested();
	// The wheel while looking: out is positive
	void Zoom(int a_notches);

	// Main thread, every frame: the request on the reference; the game's camera back once the menu closes or it changes
	void Update(bool a_bMenuOpen, RE::TESObjectREFR* a_reference);
}
