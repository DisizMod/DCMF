#pragma once

#include "Applier.h"

namespace Apply
{
	// Weight and alpha, on the main thread, only on change; weight rebuilds the 3D and is never blended
	class ActorProperty : public IApplier
	{
	public:
		[[nodiscard]] Kind GetKind() const override { return Kind::kActorProperty; }
		void Apply(Pass a_pass, ActorState::State& a_state) override;

		enum class Slot : std::uint32_t
		{
			kWeight,
			kAlpha,
			kTngAddon,
			kTngSize,
			kTotal
		};

		// TNG's addon names for a sex, asked of TNG once; empty until it has answered or when TNG is not loaded
		[[nodiscard]] static std::vector<std::string> TngAddons(bool a_bFemale);
	};
}
