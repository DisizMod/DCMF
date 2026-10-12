#pragma once

#include "Applier.h"

namespace Scan
{
	struct Catalogue;
}

namespace Apply
{
	// Swaps a head part of a type for another, with the reset of the 3D that takes it; on the actor's base record, so
	// every actor of that base takes it. TODO: an NPC's baked face may show a swapped part grey
	class HeadPart : public IApplier
	{
	public:
		[[nodiscard]] Kind GetKind() const override { return Kind::kHeadPart; }
		void Apply(Pass a_pass, ActorState::State& a_state) override;

		// The table's entries, in index order
		struct Slot
		{
			std::string_view name;
			RE::BGSHeadPart::HeadPartType type;
		};
		[[nodiscard]] static const std::vector<Slot>& Slots();

		// A type no slot names, a mod's horns or tail: its channel, "headpart_<type>", and the name shown, with the first
		// RaceMenu slider for it
		[[nodiscard]] static std::string CustomName(std::uint32_t a_type);
		[[nodiscard]] static std::string CustomDisplay(std::uint32_t a_type, const Scan::Catalogue& a_catalogue);

		// Whether a part is made for the actor: its sex flags and its races, as the setting has them followed
		[[nodiscard]] static bool Fits(const RE::BGSHeadPart* a_part, RE::Actor* a_actor);

		// The type a table index swaps: a slot's, or a custom entry's from its name; none past the table
		[[nodiscard]] static std::optional<RE::BGSHeadPart::HeadPartType> TypeOf(std::uint32_t a_index);
	};
}
