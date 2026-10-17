#include "ActorProperty.h"

#include "ActorState.h"
#include "Originals.h"

namespace Apply
{
	namespace
	{
		// A Papyrus call's answer, handed to a function
		class Answer : public RE::BSScript::IStackCallbackFunctor
		{
		public:
			explicit Answer(std::function<void(const RE::BSScript::Variable&)> a_then) :
				then(std::move(a_then)) {}
			void operator()(RE::BSScript::Variable a_result) override { then(a_result); }
			void SetObject(const RE::BSTSmartPointer<RE::BSScript::Object>&) override {}
			std::function<void(const RE::BSScript::Variable&)> then;
		};

		template <class... Args>
		bool CallTng(const char* a_function, std::function<void(const RE::BSScript::Variable&)> a_then, Args&&... a_args)
		{
			auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
			RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> callback(new Answer(std::move(a_then)));
			if (!vm || !vm->DispatchStaticCall("TNG_PapyrusUtil", a_function, RE::MakeFunctionArguments(std::forward<Args>(a_args)...), callback)) {
				logger::warn("tng: TNG_PapyrusUtil.{} could not be called", a_function);
				return false;
			}
			return true;
		}

		std::vector<std::string> Strings(const RE::BSScript::Variable& a_result)
		{
			std::vector<std::string> out;
			if (const auto array = a_result.IsArray() ? a_result.GetArray() : nullptr) {
				for (std::uint32_t i = 0; i < array->size(); ++i) {
					out.emplace_back((*array)[i].GetString());
				}
			}
			return out;
		}

		std::mutex g_tngLock;
		std::array<std::optional<std::vector<std::string>>, 2> g_tngAddons;  // by sex, once TNG answered
		std::array<bool, 2> g_tngAsked{};

		// TNG's choice for the addon: its place in the actor's own list, whose first two are TNG's special entries;
		// -2, TNG's own pick, when let go of
		void SetTng(RE::ActorHandle a_actor, std::string a_addon)
		{
			const auto set = [a_actor](std::int32_t a_choice, std::string a_name) {
				auto* actor = a_actor.get().get();
				CallTng("SetActorAddon", [a_actor, a_choice, a_name](const RE::BSScript::Variable& a_result) {
					const auto result = a_result.IsInt() ? a_result.GetSInt() : -1;
					if (result < 0) {
						logger::warn("tng: {} would not take '{}' ({}): TNG said {}", a_actor.get() ? a_actor.get()->GetFormID() : 0, a_name, a_choice, result);
						return;
					}
					// The worn models rebuilt, as TNG's own menu does
					SKSE::GetTaskInterface()->AddTask([a_actor] {
						if (const auto actor = a_actor.get(); actor && !actor->IsOnMount()) {
							using QueueNiNodeUpdate_t = void(RE::Actor*, bool);
							static REL::Relocation<QueueNiNodeUpdate_t> queueNiNodeUpdate{ RELOCATION_ID(39181, 40255) };
							queueNiNodeUpdate(actor.get(), false);
						}
					});
				}, std::move(actor), std::move(a_choice));
			};
			if (a_addon.empty()) {
				set(-2, "TNG's own pick");
				return;
			}
			auto* actor = a_actor.get().get();
			CallTng("GetActorAddons", [a_actor, a_addon, set](const RE::BSScript::Variable& a_result) {
				const auto names = Strings(a_result);
				for (std::size_t i = 2; i < names.size(); ++i) {
					if (_stricmp(names[i].c_str(), a_addon.c_str()) == 0) {
						set(static_cast<std::int32_t>(i) - 2, a_addon);
						return;
					}
				}
				logger::warn("tng: '{}' is not among the addons TNG offers {:08X}", a_addon, a_actor.get() ? a_actor.get()->GetFormID() : 0);
			}, std::move(actor));
		}

		// An actor's own TNG size, read before the first change, put back when let go of
		std::unordered_map<RE::FormID, std::int32_t> g_tngSizeOwn;

		void SetTngSize(RE::ActorHandle a_actor, std::int32_t a_size)
		{
			const auto actor = a_actor.get();
			if (!actor) {
				return;
			}
			const auto id = actor->GetFormID();
			const auto set = [a_actor, id](std::int32_t a_to) {
				CallTng("SetActorSize", [id, a_to](const RE::BSScript::Variable& a_result) {
					if (const auto result = a_result.IsInt() ? a_result.GetSInt() : -1; result < 0) {
						logger::warn("tng: {:08X} would not take size {}: TNG said {}", id, a_to, result);
					}
				}, a_actor.get().get(), std::int32_t(a_to));
			};
			// Let go of: its own size back, when it was read
			if (a_size < 0) {
				std::optional<std::int32_t> own;
				{
					std::scoped_lock lock(g_tngLock);
					if (const auto it = g_tngSizeOwn.find(id); it != g_tngSizeOwn.end()) {
						own = it->second;
						g_tngSizeOwn.erase(it);
					}
				}
				if (own && *own >= 0) {
					set(*own);
				} else {
					logger::warn("tng: {:08X}'s own size was never read; its size is left as it is", id);
				}
				return;
			}
			bool bKnown;
			{
				std::scoped_lock lock(g_tngLock);
				bKnown = g_tngSizeOwn.contains(id);
			}
			if (bKnown) {
				set(a_size);
				return;
			}
			// The first change: its own size read first, then set
			CallTng("GetActorSize", [id, a_size, set](const RE::BSScript::Variable& a_result) {
				{
					std::scoped_lock lock(g_tngLock);
					g_tngSizeOwn.emplace(id, a_result.IsInt() ? a_result.GetSInt() : -1);
				}
				set(a_size);
			}, actor.get());
		}

		// The fade and the one it is drawn at (0x18), which the game eases toward the fade only while it runs
		void SetFade(RE::BSFadeNode* a_node, float a_fade)
		{
			auto& runtime = a_node->GetRuntimeData();
			runtime.currentFade = a_fade;
			runtime.unk140 = a_fade;
		}

		// The neck morph counts from the head as built, not from the last fit: an NPC's baked head is built at its record's
		// weight; the player's is left to the game
		void FitNeck(RE::Actor* a_actor, ActorPropertyData& a_data, float a_from, float a_to)
		{
			using AdjustHeadMorph_t = void(RE::BSFaceGenNiNode*, std::uint32_t, std::uint32_t, float);
			static REL::Relocation<AdjustHeadMorph_t> adjustHeadMorph{ RELOCATION_ID(26412, 26993) };
			using UpdateModelFace_t = void(RE::NiNode*);
			static REL::Relocation<UpdateModelFace_t> updateModelFace{ RELOCATION_ID(26458, 27044) };
			constexpr std::uint32_t kNeck = 3;

			// The player's head is generated, not baked: the game rebuilds it at the weight with its neck fitted
			if (a_actor->IsPlayerRef()) {
				return;
			}
			auto* face = a_actor->GetFaceNode();
			if (!face) {
				return;
			}
			if (face != a_data.neckFace) {
				a_data.neckFace = face;
				a_data.neckBuiltWeight = a_data.originalWeight;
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

	std::vector<std::string> ActorProperty::TngAddons(bool a_bFemale)
	{
		if (!GetModuleHandleW(L"TheNewGentleman.dll")) {
			return {};
		}
		{
			std::scoped_lock lock(g_tngLock);
			if (auto& known = g_tngAddons[a_bFemale]) {
				return *known;
			}
			if (std::exchange(g_tngAsked[a_bFemale], true)) {
				return {};
			}
		}
		// Asked from the main thread; the picker shows them once TNG has answered
		SKSE::GetTaskInterface()->AddTask([a_bFemale] {
			CallTng("GetAllPossibleAddons", [a_bFemale](const RE::BSScript::Variable& a_result) {
				std::scoped_lock lock(g_tngLock);
				g_tngAddons[a_bFemale] = Strings(a_result);
			}, bool(a_bFemale));
		});
		return {};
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

			// TNG's addon: set on change, TNG's own pick again once let go of
			{
				const auto& texts = sampled ? sampled->texts[static_cast<std::size_t>(Kind::kActorProperty)] : std::vector<TextSample>{};
				const auto it = bRetired ? texts.end() : std::ranges::find(texts, static_cast<std::uint32_t>(Slot::kTngAddon), &TextSample::index);
				const std::string addon = it != texts.end() ? it->value : std::string{};
				static const bool bTng = GetModuleHandleW(L"TheNewGentleman.dll") != nullptr;
				if (bTng && addon != a_data.tngApplied && actor->Is3DLoaded()) {
					a_data.tngApplied = addon;
					SetTng(actor->GetHandle(), addon);
				}
			}

			// TNG's size category: its own read before the first change, put back once let go of
			{
				static const bool bTng = GetModuleHandleW(L"TheNewGentleman.dll") != nullptr;
				const auto* size = bRetired ? nullptr : find(Slot::kTngSize);
				const std::int32_t category = size ? std::clamp(static_cast<std::int32_t>(std::lround(size->value)), 0, 4) : -1;
				if (bTng && category != a_data.tngSizeApplied && actor->Is3DLoaded()) {
					a_data.tngSizeApplied = category;
					SetTngSize(actor->GetHandle(), category);
				}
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
