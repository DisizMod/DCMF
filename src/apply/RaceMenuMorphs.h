#pragma once

namespace Apply::RaceMenuMorphs
{
	// OBody's body morphs left in RaceMenu's per-actor store, under its keys, taken off an NPC or the player that DCMF tracks while the patch is
	// on, the body updated; every other mod's keys kept. Main thread
	void OnTracked(RE::TESObjectREFR* a_refr);

	// The same for every actor tracked now, as when the patch is turned on
	void ClearTracked();
}
