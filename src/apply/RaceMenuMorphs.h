#pragma once

namespace Apply::RaceMenuMorphs
{
	// OBody's body morphs left in RaceMenu's per-actor store, under its keys, taken off an actor DCMF tracks, the player too,
	// while the patch is on, the body updated; every other mod's keys kept. Main thread
	void OnTracked(RE::TESObjectREFR* a_refr);

	// Main thread, once the game's data is loaded: the player cleared again each time RaceMenu closes
	void WatchRaceMenu();

	// The same for every actor tracked now, as when the patch is turned on
	void ClearTracked();
}
