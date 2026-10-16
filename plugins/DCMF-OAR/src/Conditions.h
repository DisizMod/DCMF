#pragma once

#include "OpenAnimationReplacerAPI-Conditions.h"

namespace DcmfOar
{
	// DCMF's query interface, asked for once the game's data is loaded; null when DCMF is not there
	void RequestDcmf();

	class IsModifierActiveCondition : public Conditions::CustomCondition
	{
	public:
		constexpr static inline std::string_view CONDITION_NAME = "DCMF_IsModifierActive"sv;

		IsModifierActiveCondition();

		[[nodiscard]] RE::BSString GetName() const override { return CONDITION_NAME.data(); }
		[[nodiscard]] RE::BSString GetDescription() const override { return "Checks if a DCMF modifier is active on the ref, its exit transition included."sv.data(); }
		[[nodiscard]] constexpr REL::Version GetRequiredVersion() const override { return { 1, 0, 0 }; }

		[[nodiscard]] RE::BSString GetArgument() const override { return nameComponent->GetTextValue(); }
		[[nodiscard]] RE::BSString GetCurrent(RE::TESObjectREFR* a_refr) const override;

	protected:
		bool EvaluateImpl(RE::TESObjectREFR* a_refr, RE::hkbClipGenerator* a_clipGenerator, void* a_subMod) const override;

		Conditions::ITextConditionComponent* nameComponent;
	};

	class IsClipPlayingCondition : public Conditions::CustomCondition
	{
	public:
		constexpr static inline std::string_view CONDITION_NAME = "DCMF_IsClipPlaying"sv;

		IsClipPlayingCondition();

		[[nodiscard]] RE::BSString GetName() const override { return CONDITION_NAME.data(); }
		[[nodiscard]] RE::BSString GetDescription() const override { return "Checks if a DCMF clip is playing on the ref."sv.data(); }
		[[nodiscard]] constexpr REL::Version GetRequiredVersion() const override { return { 1, 0, 0 }; }

		[[nodiscard]] RE::BSString GetArgument() const override { return nameComponent->GetTextValue(); }
		[[nodiscard]] RE::BSString GetCurrent(RE::TESObjectREFR* a_refr) const override;

	protected:
		bool EvaluateImpl(RE::TESObjectREFR* a_refr, RE::hkbClipGenerator* a_clipGenerator, void* a_subMod) const override;

		Conditions::ITextConditionComponent* nameComponent;
	};
}
