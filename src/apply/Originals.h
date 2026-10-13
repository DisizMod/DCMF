#pragma once

#include "Data.h"

namespace Apply::Originals
{
	struct Weight
	{
		float original = 0.f;
		float applied = 0.f;
	};

	struct SkinTone
	{
		RE::Color original;
		RE::Color applied;
		RE::Color bodyOriginal;  // the record's body colour under ours
	};

	// What the save held for the player, read back on load; a new game or another save drops it
	struct Kept
	{
		std::uint32_t generation = 0;  // bumped by every revert, so each applier takes a load's once
		std::vector<KeptPart> headParts;
		std::optional<Weight> weight;
		std::optional<SkinTone> skinTone;
	};

	// The SKSE save callbacks: the player's own head parts, weight and skin tone under what DCMF holds written with the game,
	// so a save made while a rule holds them still gives them back once none does
	void Install();

	[[nodiscard]] std::uint32_t Generation();
	[[nodiscard]] Kept Get();
}
