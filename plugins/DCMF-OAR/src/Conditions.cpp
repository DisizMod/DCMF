#include "Conditions.h"

#include "DCMF-QueryAPI.h"

namespace DcmfOar
{
	namespace
	{
		DCMF_API::Query::IQueryInterface* g_dcmf = nullptr;

		// The names DCMF lists for the ref, joined, for the editor's current-value line
		RE::BSString Listed(RE::TESObjectREFR* a_refr, bool a_bModifiers)
		{
			auto* actor = a_refr ? a_refr->As<RE::Actor>() : nullptr;
			if (!g_dcmf) {
				return "DCMF is not loaded";
			}
			if (!actor) {
				return "not an actor";
			}
			std::string out;
			const auto add = [](const char* a_name, void* a_out) {
				auto& text = *static_cast<std::string*>(a_out);
				text += text.empty() ? a_name : std::format(", {}", a_name);
			};
			if (a_bModifiers) {
				g_dcmf->ForEachActiveModifier(actor, add, &out);
			} else {
				g_dcmf->ForEachPlayingClip(actor, add, &out);
			}
			return out.empty() ? "(none)" : out.c_str();
		}
	}

	void RequestDcmf()
	{
		g_dcmf = DCMF_API::Query::GetAPI();
		if (g_dcmf) {
			logger::info("DCMF's query interface found");
		} else {
			logger::warn("DCMF's query interface was not found; every DCMF condition answers false");
		}
	}

	IsModifierActiveCondition::IsModifierActiveCondition()
	{
		nameComponent = static_cast<Conditions::ITextConditionComponent*>(AddBaseComponent(Conditions::ConditionComponentType::kText, "Modifier", "The DCMF mod's folder name and the modifier's name, mod:modifier."));
		nameComponent->SetAllowSpaces(true);
	}

	RE::BSString IsModifierActiveCondition::GetCurrent(RE::TESObjectREFR* a_refr) const
	{
		return Listed(a_refr, true);
	}

	bool IsModifierActiveCondition::EvaluateImpl(RE::TESObjectREFR* a_refr, RE::hkbClipGenerator*, void*) const
	{
		auto* actor = a_refr ? a_refr->As<RE::Actor>() : nullptr;
		return g_dcmf && actor && g_dcmf->IsModifierActive(actor, nameComponent->GetTextValue().c_str());
	}

	IsClipPlayingCondition::IsClipPlayingCondition()
	{
		nameComponent = static_cast<Conditions::ITextConditionComponent*>(AddBaseComponent(Conditions::ConditionComponentType::kText, "Clip", "The DCMF mod's folder name and the clip's name, mod:clip."));
		nameComponent->SetAllowSpaces(true);
	}

	RE::BSString IsClipPlayingCondition::GetCurrent(RE::TESObjectREFR* a_refr) const
	{
		return Listed(a_refr, false);
	}

	bool IsClipPlayingCondition::EvaluateImpl(RE::TESObjectREFR* a_refr, RE::hkbClipGenerator*, void*) const
	{
		auto* actor = a_refr ? a_refr->As<RE::Actor>() : nullptr;
		return g_dcmf && actor && g_dcmf->IsClipPlaying(actor, nameComponent->GetTextValue().c_str());
	}
}
