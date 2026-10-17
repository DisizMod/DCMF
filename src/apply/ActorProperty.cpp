#include "ActorProperty.h"

#include "ActorState.h"
#include "Originals.h"

namespace Apply
{
	namespace
	{
		// The fade and the one it is drawn at (0x18), which the game eases toward the fade only while it runs
		void SetFade(RE::BSFadeNode* a_node, float a_fade)
		{
			auto& runtime = a_node->GetRuntimeData();
			runtime.currentFade = a_fade;
			runtime.unk140 = a_fade;
		}

		// The neck morph counts from the head as built, not from the last fit: an NPC's baked head is built at its record's
		// weight, the player's at the weight it had when built
		void FitNeck(RE::Actor* a_actor, ActorPropertyData& a_data, float a_from, float a_to)
		{
			using AdjustHeadMorph_t = void(RE::BSFaceGenNiNode*, std::uint32_t, std::uint32_t, float);
			static REL::Relocation<AdjustHeadMorph_t> adjustHeadMorph{ RELOCATION_ID(26412, 26993) };
			using UpdateModelFace_t = void(RE::NiNode*);
			static REL::Relocation<UpdateModelFace_t> updateModelFace{ RELOCATION_ID(26458, 27044) };
			constexpr std::uint32_t kNeck = 3;

			auto* face = a_actor->GetFaceNode();
			if (!face) {
				return;
			}
			if (face != a_data.neckFace) {
				a_data.neckFace = face;
				a_data.neckBuiltWeight = a_actor->IsPlayerRef() ? a_from : a_data.originalWeight;
			}
			adjustHeadMorph(face, kNeck, 0, (a_data.neckBuiltWeight - a_to) / 100.f);
			updateModelFace(face);
		}

		// As SKSE's Actor.UpdateWeight: the worn models rebuilt at the weight, the head kept and its neck fitted
		void UpdateWeight(RE::Actor* a_actor, ActorPropertyData& a_data, float a_from, float a_to)
		{
			using QueueNiNodeUpdate_t = void(RE::Actor*, bool);
			static REL::Relocation<QueueNiNodeUpdate_t> queueNiNodeUpdate{ RELOCATION_ID(39181, 40255) };
			queueNiNodeUpdate(a_actor, true);
			FitNeck(a_actor, a_data, a_from, a_to);
		}
	}

	void ActorProperty::Apply(Pass, ActorState::State& a_state)
	{
		const auto refr = a_state.handle.get();
		auto* actor = refr ? refr->As<RE::Actor>() : nullptr;
		auto* base = actor ? actor->GetActorBase() : nullptr;
		if (!actor || !base) {
			return;
		}
		const auto sampled = a_state.sampled.With([](const auto& a_sampled) { return a_sampled; });
		const bool bRetired = a_state.bRetired.load();

		a_state.actorProperty.With([&](ActorPropertyData& a_data) {
			const auto& samples = sampled ? sampled->numbers[static_cast<std::size_t>(Kind::kActorProperty)] : std::vector<NumberSample>{};
			const auto find = [&](Slot a_slot) -> const NumberSample* {
				const auto it = std::ranges::find(samples, static_cast<std::uint32_t>(a_slot), &NumberSample::index);
				return it != samples.end() ? &*it : nullptr;
			};

			// The player's weight the save kept, once per load, where the record still has ours
			if (actor->IsPlayerRef()) {
				if (const auto generation = Originals::Generation(); generation != a_data.keptGeneration) {
					a_data.keptGeneration = generation;
					const auto kept = Originals::Get().weight;
					a_data.bWeightHeld = kept && base->weight == kept->applied;
					if (a_data.bWeightHeld) {
						a_data.originalWeight = kept->original;
						a_data.appliedWeight = kept->applied;
					}
				}
			}

			// Weight: the base's own value, then a reset of the 3D to take it; never on a dead or unloaded actor
			if (const auto* weight = bRetired ? nullptr : find(Slot::kWeight); weight && actor->Is3DLoaded() && !actor->IsDead()) {
				if (!a_data.bWeightHeld) {
					a_data.bWeightHeld = true;
					a_data.originalWeight = base->weight;
					a_data.appliedWeight = base->weight;
				}
				const auto value = std::clamp(weight->value, 0.f, 100.f);
				if (value != a_data.appliedWeight) {
					const float from = base->weight;
					base->weight = value;
					a_data.appliedWeight = value;
					UpdateWeight(actor, a_data, from, value);
				} else if (actor->GetFaceNode() && actor->GetFaceNode() != a_data.neckFace) {
					// A head built again while held, a cell change or a reset: its neck fitted anew
					FitNeck(actor, a_data, value, value);
				}
			} else if (a_data.bWeightHeld) {
				if (base->weight == a_data.appliedWeight) {
					base->weight = a_data.originalWeight;
					if (actor->Is3DLoaded()) {
						UpdateWeight(actor, a_data, a_data.appliedWeight, a_data.originalWeight);
					}
				}
				a_data.bWeightHeld = false;
				a_data.neckFace = nullptr;
			}

			// Alpha: the target set when something else moved it, the fade written each frame so it shows at once, paused too
			if (const auto* alpha = bRetired ? nullptr : find(Slot::kAlpha); alpha && actor->Is3DLoaded()) {
				if (!a_data.bAlphaHeld) {
					a_data.bAlphaHeld = true;
					a_data.originalAlpha = actor->GetAlpha();
					a_data.appliedAlpha = a_data.originalAlpha;
				}
				const auto value = std::clamp(alpha->value, 0.f, 1.f);
				if (actor->GetAlpha() != value) {
					actor->SetAlpha(value);
				}
				a_data.appliedAlpha = value;
				if (auto* root = actor->Get3D(false); root && root->AsFadeNode()) {
					SetFade(root->AsFadeNode(), value);
				}
			} else if (a_data.bAlphaHeld) {
				if (actor->Is3DLoaded()) {
					actor->SetAlpha(a_data.originalAlpha);
					if (auto* root = actor->Get3D(false); root && root->AsFadeNode()) {
						SetFade(root->AsFadeNode(), a_data.originalAlpha);
					}
				}
				a_data.bAlphaHeld = false;
			}
		});
	}
}
