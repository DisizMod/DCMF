#include "Functions.h"

#include "AnimationGraph.h"
#include "ClipPlayer.h"
#include "DialoguePlay.h"
#include "Conditions.h"
#include "Offsets.h"
#include "ModRegistry.h"
#include "RegisteredMods.h"
#include "Resolve.h"
#include "Triggers.h"
#include "UI/UIManager.h"
#include "UI/UICommon.h"

#include <algorithm>
#include <format>
#include <random>

#include <imgui.h>
#include <rapidjson/document.h>

namespace Functions
{
	namespace
	{
		float RandomFloat(float a_min, float a_max)
		{
			static thread_local std::mt19937 generator{ std::random_device{}() };
			std::uniform_real_distribution<float> distribution(a_min, a_max);
			return distribution(generator);
		}
	}

	void RegisterFunctions()
	{
		auto& registry = ModRegistry::GetSingleton();

		registry.AddFunctionFactory("CONDITION"sv, []() -> IFunction* { return new CONDITIONFunction(); });
		registry.AddFunctionFactory("RANDOM"sv, []() -> IFunction* { return new RANDOMFunction(); });
		registry.AddFunctionFactory("ONE"sv, []() -> IFunction* { return new ONEFunction(); });
		registry.AddFunctionFactory("PlaySound"sv, []() -> IFunction* { return new PlaySoundFunction(); });
		registry.AddFunctionFactory("SendAnimEvent"sv, []() -> IFunction* { return new SendAnimEventFunction(); });
		registry.AddFunctionFactory("PlayDialogue"sv, []() -> IFunction* { return new PlayDialogueFunction(); });
		registry.AddFunctionFactory("PlayVoiceLine"sv, []() -> IFunction* { return new PlayVoiceLineFunction(); });
		registry.AddFunctionFactory("EquipItem"sv, []() -> IFunction* { return new EquipItemFunction(); });
		registry.AddFunctionFactory("UnequipSlot"sv, []() -> IFunction* { return new UnequipSlotFunction(); });
	}

	std::unique_ptr<IFunction> CreateFunction(std::string_view a_functionName)
	{
		return ModRegistry::GetSingleton().CreateFunction(a_functionName);
	}

	// As CreateConditionFromJson, for the function sets.
	std::unique_ptr<IFunction> CreateFunctionFromJson(rapidjson::Value& a_value, FunctionSet* a_parentFunctionSet)
	{
		if (!a_value.IsObject()) {
			logger::error("storage: a function that is not an object is not read");
			return nullptr;
		}

		const auto object = a_value.GetObj();

		const auto functionNameIt = object.FindMember("function");
		if (functionNameIt == object.MemberEnd() || !functionNameIt->value.IsString()) {
			logger::error("storage: a function with no name is not read");
			return nullptr;
		}

		auto function = CreateFunction(functionNameIt->value.GetString());
		if (!function) {
			logger::error("storage: function '{}' is not one this plugin or another registered; it is not read", functionNameIt->value.GetString());
			return nullptr;
		}

		if (a_parentFunctionSet) {
			function->SetParentSet(a_parentFunctionSet);
		}

		if (const auto disabledIt = object.FindMember("disabled"); disabledIt != object.MemberEnd() && disabledIt->value.IsBool()) {
			function->SetDisabled(disabledIt->value.GetBool());
		}

		function->Initialize(&a_value);
		function->PostInitialize();

		return function;
	}

	std::unique_ptr<IFunction> DuplicateFunction(const std::unique_ptr<IFunction>& a_function)
	{
		if (!a_function) {
			return nullptr;
		}

		auto duplicate = CreateFunction(a_function->GetName().data());
		if (!duplicate) {
			return nullptr;
		}

		rapidjson::Document doc(rapidjson::kObjectType);
		rapidjson::Value object(rapidjson::kObjectType);
		a_function->Serialize(&object, &doc.GetAllocator());
		duplicate->Initialize(&object);

		duplicate->SetDisabled(a_function->IsDisabled());

		return duplicate;
	}

	std::unique_ptr<FunctionSet> DuplicateFunctionSet(FunctionSet* a_functionSetToDuplicate)
	{
		auto duplicate = std::make_unique<FunctionSet>(FunctionSetType::kNone);

		if (a_functionSetToDuplicate) {
			a_functionSetToDuplicate->ForEach([&](std::unique_ptr<IFunction>& a_function) {
				if (auto copy = DuplicateFunction(a_function)) {
					duplicate->Add(copy);
				}
				return RE::BSVisit::BSVisitControl::kContinue;
			});
		}

		return duplicate;
	}

	// ---- structure -------------------------------------------------------

	bool CONDITIONFunction::RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const
	{
		return conditionComponent->TryRun(a_refr, a_parentSubMod);
	}

	void RANDOMFunctionComponent::InitializeComponent(void* a_value)
	{
		MultiFunctionComponent::InitializeComponent(a_value);

		UpdateWeightCache();

		WriteLocker locker(_lock);

		auto& value = *static_cast<rapidjson::Value*>(a_value);
		const auto object = value.GetObj();
		if (const auto weightsIt = object.FindMember("weights"); weightsIt != object.MemberEnd() && weightsIt->value.IsArray()) {
			size_t i = 0;
			for (const auto weightsArray = weightsIt->value.GetArray(); auto& weightValue : weightsArray) {
				if (i < weights.size()) {
					weights[i] = weightValue.GetFloat();
				}
				++i;
			}
		}
	}

	void RANDOMFunctionComponent::SerializeComponent(void* a_value, void* a_allocator)
	{
		MultiFunctionComponent::SerializeComponent(a_value, a_allocator);

		auto& value = *static_cast<rapidjson::Value*>(a_value);
		auto& allocator = *static_cast<rapidjson::Document::AllocatorType*>(a_allocator);

		rapidjson::Value weightArrayValue(rapidjson::kArrayType);

		ReadLocker locker(_lock);
		for (auto& weight : weights) {
			weightArrayValue.PushBack(weight, allocator);
		}

		value.AddMember("weights", weightArrayValue, allocator);
	}

	bool RANDOMFunctionComponent::DisplayInUI(bool a_bEditable, float a_firstColumnWidthPercent)
	{
		bool bSetDirty = false;

		{
			ReadLocker locker(_lock);

			size_t i = 0;
			functionSet->ForEach([&](const std::unique_ptr<IFunction>& a_function) {
				if (i >= weights.size()) {
					return RE::BSVisit::BSVisitControl::kStop;
				}

				ImGui::TextUnformatted(a_function->GetName().c_str());
				UI::UICommon::SecondColumn(a_firstColumnWidthPercent);
				if (a_bEditable) {
					std::string label = std::format("Weight##{}", reinterpret_cast<uintptr_t>(a_function.get()));
					ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
					if (ImGui::InputFloat(label.c_str(), &weights[i], .01f, 1.0f, "%.3f", ImGuiInputTextFlags_EnterReturnsTrue)) {
						bSetDirty = true;
					}
				} else {
					std::string text = std::format("Weight: {}", weights[i]);
					ImGui::TextUnformatted(text.data());
				}

				ImGui::SameLine();
				UI::UICommon::HelpMarker("The weight of this function used for the weighted random selection (e.g. a function with a weight of 2 will be twice as likely to be picked than a function with a weight of 1)");

				++i;
				return RE::BSVisit::BSVisitControl::kContinue;
			});
		}

		return bSetDirty;
	}

	bool RANDOMFunctionComponent::Run(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const
	{
		ReadLocker locker(_lock);

		if (_cumulativeWeights.empty()) {
			return false;
		}

		bool bRanFunction = false;

		const float random = RandomFloat(0.f, _cumulativeWeights.back());
		const size_t index = static_cast<size_t>(std::distance(_cumulativeWeights.begin(),
			std::lower_bound(_cumulativeWeights.begin(), _cumulativeWeights.end(), random)));

		size_t i = 0;
		functionSet->ForEach([&](const std::unique_ptr<IFunction>& a_function) {
			if (i == index) {
				if (a_function->Run(a_refr, a_parentSubMod)) {
					bRanFunction = true;
				}
				return RE::BSVisit::BSVisitControl::kStop;
			}
			++i;
			return RE::BSVisit::BSVisitControl::kContinue;
		});

		return bRanFunction;
	}

	void RANDOMFunctionComponent::UpdateWeightCache()
	{
		WriteLocker locker(_lock);

		UpdateWeightCacheImpl();
	}

	void RANDOMFunctionComponent::UpdateWeightCacheImpl()
	{
		std::vector<IFunction*> newPointers;
		std::vector<float> newWeights;

		functionSet->ForEach([&](const std::unique_ptr<IFunction>& a_function) {
			IFunction* function = a_function.get();
			const auto it = std::find(_functions.begin(), _functions.end(), function);
			if (it != _functions.end()) {
				const size_t idx = static_cast<size_t>(std::distance(_functions.begin(), it));
				newPointers.push_back(function);
				newWeights.push_back(idx < weights.size() ? weights[idx] : 1.f);
			} else {
				newPointers.push_back(function);
				newWeights.push_back(1.f);
			}
			return RE::BSVisit::BSVisitControl::kContinue;
		});

		_functions = std::move(newPointers);
		weights = std::move(newWeights);

		_cumulativeWeights.clear();
		float sum = 0.f;
		for (const float weight : weights) {
			sum += weight;
			_cumulativeWeights.push_back(sum);
		}
	}

	bool RANDOMFunction::RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const
	{
		return functionsComponent->Run(a_refr, a_parentSubMod);
	}

	bool ONEFunction::RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const
	{
		return functionsComponent->Run(a_refr, a_parentSubMod);
	}

	namespace
	{
		struct PlayingSound
		{
			RE::BSSoundHandle handle;
			RE::ObjectRefHandle refr;
			const SubMod* subMod = nullptr;
			std::optional<float> endsAt;
		};

		std::mutex g_soundsLock;
		std::vector<PlayingSound> g_sounds;
		constexpr std::uint16_t kSoundFadeMS = 250;

		// The set a function sits in at the top, through any CONDITION, RANDOM or ONE above it
		FunctionSetType RootSetType(const IFunction* a_function)
		{
			for (auto* set = a_function ? a_function->GetParentSet() : nullptr; set;) {
				if (set->GetFunctionSetType() != FunctionSetType::kNone) {
					return set->GetFunctionSetType();
				}
				const auto* parent = set->GetParentFunction();
				set = parent ? parent->GetParentSet() : nullptr;
			}
			return FunctionSetType::kNone;
		}

		bool Loops(const RE::BGSSoundDescriptorForm* a_descriptor)
		{
			using Looping = RE::BGSStandardSoundDef::LengthCharacteristics::Looping;
			const auto* standard = a_descriptor ? skyrim_cast<RE::BGSStandardSoundDef*>(a_descriptor->soundDescriptor) : nullptr;
			return standard && standard->lengthCharacteristics.looping.any(Looping::kLoop, Looping::kEnvelopeFast, Looping::kEnvelopeSlow);
		}
	}

	void StopSounds(RE::TESObjectREFR* a_refr, const SubMod* a_subMod)
	{
		if (!a_refr || !a_subMod) {
			return;
		}
		const auto refr = a_refr->GetHandle();
		std::scoped_lock guard(g_soundsLock);
		std::erase_if(g_sounds, [&](PlayingSound& a_sound) {
			if (a_sound.subMod != a_subMod || a_sound.refr != refr || a_sound.endsAt) {
				return false;
			}
			a_sound.handle.FadeOutAndRelease(kSoundFadeMS);
			return true;
		});
	}

	void UpdateSounds(float a_now)
	{
		std::scoped_lock guard(g_soundsLock);
		std::erase_if(g_sounds, [&](PlayingSound& a_sound) {
			if (!a_sound.handle.IsValid()) {
				return true;
			}
			if (a_sound.endsAt && a_now >= *a_sound.endsAt) {
				a_sound.handle.FadeOutAndRelease(kSoundFadeMS);
				return true;
			}
			return false;
		});
	}

	void SoundStopFunctionComponent::InitializeComponent(void* a_value)
	{
		auto& value = *static_cast<rapidjson::Value*>(a_value);
		if (const auto it = value.FindMember(rapidjson::StringRef(_name.data(), _name.length())); it != value.MemberEnd() && it->value.IsString()) {
			stop = std::string_view(it->value.GetString()) == "time"sv ? Stop::kTime : Stop::kDeactivate;
		}
	}

	void SoundStopFunctionComponent::SerializeComponent(void* a_value, void* a_allocator)
	{
		auto& value = *static_cast<rapidjson::Value*>(a_value);
		auto& allocator = *static_cast<rapidjson::Document::AllocatorType*>(a_allocator);
		value.AddMember(rapidjson::StringRef(_name.data(), _name.length()), rapidjson::StringRef(stop == Stop::kTime ? "time" : "deactivate"), allocator);
	}

	bool SoundStopFunctionComponent::DisplayInUI(bool a_bEditable, float a_firstColumnWidthPercent)
	{
		static constexpr std::array kStopNames{ "Until deactivate", "After time" };
		const bool bOnDeactivate = RootSetType(_parentFunction) == FunctionSetType::kOnDeactivate;
		int index = static_cast<int>(GetStop());
		bool bEdited = false;
		ImGui::PushID(this);
		ImGui::BeginDisabled(!a_bEditable);
		ImGui::SetNextItemWidth(UI::UICommon::FirstColumnWidth(a_firstColumnWidthPercent));
		if (ImGui::SliderInt("##stop", &index, bOnDeactivate ? 1 : 0, 1, kStopNames[index]) && !bOnDeactivate) {
			stop = static_cast<Stop>(index);
			bEdited = true;
		}
		ImGui::EndDisabled();
		ImGui::PopID();
		return bEdited;
	}

	RE::BSString SoundStopFunctionComponent::GetArgument() const
	{
		return GetStop() == Stop::kTime ? "after time"sv.data() : "until deactivate"sv.data();
	}

	bool SoundStopFunctionComponent::IsShown() const
	{
		const auto* sound = static_cast<const PlaySoundFunction*>(_parentFunction);
		return sound && sound->IsLooping();
	}

	SoundStopFunctionComponent::Stop SoundStopFunctionComponent::GetStop() const
	{
		return RootSetType(_parentFunction) == FunctionSetType::kOnDeactivate ? Stop::kTime : stop;
	}

	bool SoundDurationFunctionComponent::IsShown() const
	{
		const auto* sound = static_cast<const PlaySoundFunction*>(_parentFunction);
		return sound && sound->IsLooping() && sound->stopComponent->GetStop() == SoundStopFunctionComponent::Stop::kTime;
	}

	void ChoiceFunctionComponent::InitializeComponent(void* a_value)
	{
		auto& value = *static_cast<rapidjson::Value*>(a_value);
		if (const auto it = value.FindMember(rapidjson::StringRef(_name.data(), _name.length())); it != value.MemberEnd() && it->value.IsString()) {
			const std::string_view key = it->value.GetString();
			if (const auto found = std::ranges::find(choices, key, &Choice::key); found != choices.end()) {
				index = static_cast<std::size_t>(std::distance(choices.begin(), found));
			} else {
				logger::warn("storage: '{}' has no choice '{}'; '{}' kept", _name, key, choices[index].key);
			}
		}
	}

	void ChoiceFunctionComponent::SerializeComponent(void* a_value, void* a_allocator)
	{
		auto& value = *static_cast<rapidjson::Value*>(a_value);
		auto& allocator = *static_cast<rapidjson::Document::AllocatorType*>(a_allocator);
		const auto key = choices[index].key;
		value.AddMember(rapidjson::StringRef(_name.data(), _name.length()), rapidjson::StringRef(key.data(), key.size()), allocator);
	}

	bool ChoiceFunctionComponent::DisplayInUI(bool a_bEditable, float a_firstColumnWidthPercent)
	{
		const auto first = firstAllowed ? firstAllowed() : 0;
		int at = static_cast<int>(Get());
		bool bEdited = false;
		ImGui::PushID(this);
		ImGui::BeginDisabled(!a_bEditable);
		ImGui::SetNextItemWidth(UI::UICommon::FirstColumnWidth(a_firstColumnWidthPercent));
		if (ImGui::SliderInt("##choice", &at, static_cast<int>(first), static_cast<int>(choices.size()) - 1, choices[at].label.data()) && at >= static_cast<int>(first)) {
			index = static_cast<std::size_t>(at);
			bEdited = true;
		}
		ImGui::EndDisabled();
		ImGui::PopID();
		return bEdited;
	}

	std::size_t ChoiceFunctionComponent::Get() const
	{
		const auto first = firstAllowed ? firstAllowed() : 0;
		return (std::max)(index, first);
	}

	namespace
	{
		// A worn item and the copy of it worn: its extra data, only a key until found again in the inventory
		struct Replaced
		{
			RE::TESBoundObject* object = nullptr;
			const RE::BGSEquipSlot* slot = nullptr;
			const RE::ExtraDataList* extra = nullptr;
		};

		struct EquippedItem
		{
			RE::ActorHandle actor;
			RE::TESBoundObject* object = nullptr;
			const RE::BGSEquipSlot* slot = nullptr;
			const SubMod* subMod = nullptr;
			std::optional<float> endsAt;
			bool bAdded = false;
			bool bRemoveAdded = true;
			bool bLocked = false;
			bool bSkipLocked = false;
			std::vector<struct Replaced> replaced;  // what it took the place of, put back when it comes off
		};

		std::mutex g_equippedLock;
		std::vector<EquippedItem> g_equipped;

		// Equipped with prevent removal: the engine marks the item's entry so it cannot be taken off
		bool IsLocked(RE::Actor* a_actor, RE::TESBoundObject* a_object)
		{
			const auto inventory = a_actor->GetInventory([&](RE::TESBoundObject& a_candidate) { return &a_candidate == a_object; });
			for (const auto& [object, data] : inventory) {
				if (const auto& entry = data.second; entry && entry->extraLists) {
					for (auto* list : *entry->extraLists) {
						if (list && list->HasType(RE::ExtraDataType::kCannotWear)) {
							return true;
						}
					}
				}
			}
			return false;
		}

		// What the actor wears locked where the item would go: an armor's slots, or the weapon's hand
		const RE::TESBoundObject* LockedInPlaceOf(RE::Actor* a_actor, const RE::TESBoundObject* a_object, const RE::BGSEquipSlot* a_slot)
		{
			if (const auto* armor = a_object->As<RE::TESObjectARMO>()) {
				const auto slots = static_cast<std::uint32_t>(armor->GetSlotMask().underlying());
				for (std::uint32_t bit = 0; bit < 32; ++bit) {
					if (!(slots & (1u << bit))) {
						continue;
					}
					auto* worn = a_actor->GetWornArmor(static_cast<RE::BGSBipedObjectForm::BipedObjectSlot>(1u << bit));
					if (worn && worn != a_object && IsLocked(a_actor, worn)) {
						return worn;
					}
				}
				return nullptr;
			}
			if (a_object->As<RE::TESObjectWEAP>()) {
#pragma push_macro("GetObject")
#undef GetObject
				const auto* leftHand = RE::BGSDefaultObjectManager::GetSingleton()->GetObject<RE::BGSEquipSlot>(RE::DEFAULT_OBJECT::kLeftHandEquip);
#pragma pop_macro("GetObject")
				const bool bLeft = a_slot && a_slot == leftHand;
				auto* held = a_actor->GetEquippedObject(bLeft);
				auto* bound = held ? held->As<RE::TESBoundObject>() : nullptr;
				if (bound && bound != a_object && IsLocked(a_actor, bound)) {
					return bound;
				}
			}
			return nullptr;
		}

		bool IsOneHanded(const RE::TESBoundObject* a_object)
		{
			const auto* weapon = a_object ? a_object->As<RE::TESObjectWEAP>() : nullptr;
			return weapon && (weapon->IsHandToHandMelee() || weapon->IsOneHandedSword() || weapon->IsOneHandedDagger() || weapon->IsOneHandedAxe() || weapon->IsOneHandedMace() || weapon->IsStaff());
		}

		const RE::BGSEquipSlot* HandSlot(bool a_bLeft)
		{
#pragma push_macro("GetObject")
#undef GetObject
			return RE::BGSDefaultObjectManager::GetSingleton()->GetObject<RE::BGSEquipSlot>(a_bLeft ? RE::DEFAULT_OBJECT::kLeftHandEquip : RE::DEFAULT_OBJECT::kRightHandEquip);
#pragma pop_macro("GetObject")
		}

		// The object's extra data lists in the actor's inventory, the one matching or the first that does
		RE::ExtraDataList* ExtraOf(RE::Actor* a_actor, const RE::TESBoundObject* a_object, const std::function<bool(RE::ExtraDataList*)>& a_match)
		{
			const auto inventory = a_actor->GetInventory([&](RE::TESBoundObject& a_candidate) { return &a_candidate == a_object; });
			for (const auto& [object, data] : inventory) {
				if (const auto& entry = data.second; entry && entry->extraLists) {
					for (auto* list : *entry->extraLists) {
						if (list && a_match(list)) {
							return list;
						}
					}
				}
			}
			return nullptr;
		}

		// What the actor wears where the item goes, each with the hand it is held in and the copy worn: an armor's slots, a
		// weapon's hand or both
		std::vector<Replaced> WornInPlaceOf(RE::Actor* a_actor, const RE::TESBoundObject* a_object, const RE::BGSEquipSlot* a_slot)
		{
			std::vector<Replaced> worn;
			const auto add = [&](RE::TESBoundObject* a_worn, const RE::BGSEquipSlot* a_hand, bool a_bLeft = false) {
				if (!a_worn || a_worn == a_object || std::ranges::find(worn, a_worn, &Replaced::object) != worn.end()) {
					return;
				}
				const auto type = a_bLeft ? RE::ExtraDataType::kWornLeft : RE::ExtraDataType::kWorn;
				worn.push_back({ a_worn, a_hand, ExtraOf(a_actor, a_worn, [&](RE::ExtraDataList* a_list) { return a_list->HasType(type); }) });
			};
			if (const auto* armor = a_object->As<RE::TESObjectARMO>()) {
				const auto slots = static_cast<std::uint32_t>(armor->GetSlotMask().underlying());
				for (std::uint32_t bit = 0; bit < 32; ++bit) {
					if (slots & (1u << bit)) {
						add(a_actor->GetWornArmor(static_cast<RE::BGSBipedObjectForm::BipedObjectSlot>(1u << bit)), nullptr);
					}
				}
			} else if (a_object->As<RE::TESObjectWEAP>()) {
				for (const bool bLeft : { false, true }) {
					if (IsOneHanded(a_object) && (a_slot == HandSlot(true)) != bLeft) {
						continue;
					}
					auto* held = a_actor->GetEquippedObject(bLeft);
					auto* bound = held ? held->As<RE::TESBoundObject>() : nullptr;
					add(bound, IsOneHanded(bound) ? HandSlot(bLeft) : nullptr, bLeft);
				}
			}
			return worn;
		}

		bool IsWearing(RE::Actor* a_actor, const RE::TESBoundObject* a_object)
		{
			if (const auto* armor = a_object->As<RE::TESObjectARMO>()) {
				const auto slots = static_cast<std::uint32_t>(armor->GetSlotMask().underlying());
				for (std::uint32_t bit = 0; bit < 32; ++bit) {
					if ((slots & (1u << bit)) && a_actor->GetWornArmor(static_cast<RE::BGSBipedObjectForm::BipedObjectSlot>(1u << bit)) == armor) {
						return true;
					}
				}
				return false;
			}
			return a_actor->GetEquippedObject(false) == a_object || a_actor->GetEquippedObject(true) == a_object;
		}

		// Main thread: taken off unless someone else locked it and that is to be left alone; the item added for it, removed
		void TakeOff(const EquippedItem& a_item)
		{
			const auto actor = a_item.actor.get();
			if (!actor) {
				return;
			}
			if (!a_item.bLocked && a_item.bSkipLocked && IsLocked(actor.get(), a_item.object)) {
				logger::info("EquipItem: {:08X} left on {:08X}: it is locked", a_item.object->GetFormID(), actor->GetFormID());
				return;
			}
			RE::ActorEquipManager::GetSingleton()->UnequipObject(actor.get(), a_item.object, nullptr, 1, a_item.slot, false, true, true, true);
			if (a_item.bAdded && a_item.bRemoveAdded) {
				actor->RemoveItem(a_item.object, 1, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
			}
			// What it replaced back on, where the actor still has it and does not wear it already
			for (const auto& [object, slot, extra] : a_item.replaced) {
				const auto counts = actor->GetInventoryCounts([&](RE::TESBoundObject& a_candidate) { return &a_candidate == object; });
				if (counts.empty() || counts.begin()->second <= 0 || IsWearing(actor.get(), object)) {
					continue;
				}
				// The same copy where its data is still there; sold, dropped or stacked away, any copy
				auto* list = extra ? ExtraOf(actor.get(), object, [&](RE::ExtraDataList* a_list) { return a_list == extra; }) : nullptr;
				RE::ActorEquipManager::GetSingleton()->EquipObject(actor.get(), object, list, 1, slot, false, false, true, true);
				logger::info("EquipItem: {:08X} back on {:08X}{}", object->GetFormID(), actor->GetFormID(), !extra ? "" : list ? ", the same copy" : ", its copy gone, any");
			}
		}
	}

	void StopEquips(RE::TESObjectREFR* a_refr, const SubMod* a_subMod)
	{
		if (!a_refr || !a_subMod) {
			return;
		}
		// Queued behind any equip still waiting, so one made this frame is taken off too
		const auto refr = a_refr->GetHandle();
		SKSE::GetTaskInterface()->AddTask([refr, a_subMod] {
			std::vector<EquippedItem> due;
			{
				std::scoped_lock guard(g_equippedLock);
				std::erase_if(g_equipped, [&](const EquippedItem& a_item) {
					if (a_item.subMod != a_subMod || a_item.endsAt || a_item.actor.native_handle() != refr.native_handle()) {
						return false;
					}
					due.push_back(a_item);
					return true;
				});
			}
			for (const auto& item : due) {
				TakeOff(item);
			}
		});
	}

	void UpdateEquips(float a_now)
	{
		std::vector<EquippedItem> due;
		{
			std::scoped_lock guard(g_equippedLock);
			std::erase_if(g_equipped, [&](const EquippedItem& a_item) {
				if (!a_item.endsAt || a_now < *a_item.endsAt) {
					return false;
				}
				due.push_back(a_item);
				return true;
			});
		}
		if (!due.empty()) {
			SKSE::GetTaskInterface()->AddTask([due = std::move(due)] {
				for (const auto& item : due) {
					TakeOff(item);
				}
			});
		}
	}

	EquipItemFunction::EquipItemFunction()
	{
		itemComponent = AddComponent<FormFunctionComponent>("Item", "The item to equip. Pick lists what the reference wears on top.");
		itemComponent->form.SetFormTypeFilter({ RE::FormType::Armor, RE::FormType::Weapon, RE::FormType::Ammo, RE::FormType::Light });
		Conditions::SetWornFormPicker(itemComponent->form);
		unequipComponent = AddComponent<ChoiceFunctionComponent>("Unequip", "When the item comes off: as this clip or modifier ends, after a time, or never by this function. In On Deactivate, not as it ends.",
			std::vector<ChoiceFunctionComponent::Choice>{ { "deactivate", "Until deactivate" }, { "time", "After time" }, { "unequipped", "Until unequipped" } });
		unequipComponent->index = kUntilUnequipped;
		unequipComponent->firstAllowed = [this]() -> std::size_t { return RootSetType(this) == FunctionSetType::kOnDeactivate ? kAfterTime : kUntilDeactivate; };
		durationComponent = AddComponent<ShownWhenFunctionComponent<NumericFunctionComponent>>("Duration", "Seconds the item stays on. Right click to type a longer time.");
		durationComponent->SetForcedType(Components::NumericValue::Type::kStaticValue);
		durationComponent->SetStaticRange(0.f, 10.f);
		durationComponent->SetStaticValue(1.f);
		durationComponent->shownWhen = [this] { return unequipComponent->Get() == kAfterTime; };
		handComponent = AddComponent<ChoiceFunctionComponent>("Hand", "The hand a one-handed weapon goes in.", std::vector<ChoiceFunctionComponent::Choice>{ { "right", "Right" }, { "left", "Left" } });
		handComponent->shownWhen = [this] { return IsOneHanded(itemComponent->GetTESFormValue() ? itemComponent->GetTESFormValue()->As<RE::TESBoundObject>() : nullptr); };
		addComponent = AddComponent<BoolFunctionComponent>("Add if missing", "Adds the item when the ref does not have it.");
		addComponent->bValue = false;
		removeAddedComponent = AddComponent<ShownWhenFunctionComponent<BoolFunctionComponent>>("Remove added", "Removes the item again as it comes off, when it was added for this.");
		removeAddedComponent->bValue = true;
		removeAddedComponent->shownWhen = [this] { return addComponent->bValue && unequipComponent->Get() != kUntilUnequipped; };
		lockedComponent = AddComponent<ShownWhenFunctionComponent<BoolFunctionComponent>>("Locked", "The item cannot be taken off until this function takes it off.");
		lockedComponent->shownWhen = [this] { return unequipComponent->Get() != kUntilUnequipped; };
		skipLockedComponent = AddComponent<ShownWhenFunctionComponent<BoolFunctionComponent>>("Skip locked", "Leaves a locked item alone: one the slot already holds locked is not replaced, the function doing nothing; and the item is left on when something else locked it.");
		skipLockedComponent->bValue = true;
		skipLockedComponent->shownWhen = [this] { return !lockedComponent->bValue || unequipComponent->Get() == kUntilUnequipped; };
	}

	bool EquipItemFunction::RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const
	{
		auto* actor = a_refr ? a_refr->As<RE::Actor>() : nullptr;
		auto* form = itemComponent->GetTESFormValue();
		auto* object = form ? form->As<RE::TESBoundObject>() : nullptr;
		if (!actor || !object) {
			logger::warn("EquipItem: {}", !actor ? "the reference is not an actor" : "its item is not in the load order");
			return false;
		}
		const auto unequip = unequipComponent->Get();
		EquippedItem item{ actor->GetHandle(), object, nullptr, static_cast<const SubMod*>(a_parentSubMod) };
		if (IsOneHanded(object)) {
#pragma push_macro("GetObject")
#undef GetObject
			item.slot = RE::BGSDefaultObjectManager::GetSingleton()->GetObject<RE::BGSEquipSlot>(handComponent->Get() == 1 ? RE::DEFAULT_OBJECT::kLeftHandEquip : RE::DEFAULT_OBJECT::kRightHandEquip);
#pragma pop_macro("GetObject")
		}
		item.bRemoveAdded = removeAddedComponent->bValue;
		item.bLocked = unequip != kUntilUnequipped && lockedComponent->bValue;
		item.bSkipLocked = skipLockedComponent->bValue;
		if (unequip == kAfterTime) {
			item.endsAt = Resolve::Now() + (std::max)(durationComponent->GetNumericValue(a_refr), 0.f);
		}
		bool bKeep = unequip != kUntilUnequipped;
		if (unequip == kUntilDeactivate && !item.subMod) {
			logger::warn("EquipItem: {:08X} has no clip or modifier to take it off; it stays on", object->GetFormID());
			bKeep = false;
		}
		const bool bAdd = addComponent->bValue;
		SKSE::GetTaskInterface()->AddTask([item, bAdd, bKeep]() mutable {
			const auto actor = item.actor.get();
			if (!actor) {
				return;
			}
			// A locked item where this one goes stays, and this one is not put on
			if (item.bSkipLocked) {
				if (const auto* locked = LockedInPlaceOf(actor.get(), item.object, item.slot)) {
					logger::info("EquipItem: {:08X} not put on {:08X}: '{}' is locked where it goes", item.object->GetFormID(), actor->GetFormID(), locked->GetName());
					return;
				}
			}
			const auto counts = actor->GetInventoryCounts([&](RE::TESBoundObject& a_candidate) { return &a_candidate == item.object; });
			if (counts.empty() || counts.begin()->second <= 0) {
				if (!bAdd) {
					logger::warn("EquipItem: {:08X} does not have {:08X}; not equipped", actor->GetFormID(), item.object->GetFormID());
					return;
				}
				actor->AddObjectToContainer(item.object, nullptr, 1, nullptr);
				item.bAdded = true;
			}
			if (bKeep) {
				item.replaced = WornInPlaceOf(actor.get(), item.object, item.slot);
			}
			RE::ActorEquipManager::GetSingleton()->EquipObject(actor.get(), item.object, nullptr, 1, item.slot, false, item.bLocked, true, true);
			logger::info("EquipItem: {:08X} on {:08X}{}{}, {} replaced", item.object->GetFormID(), actor->GetFormID(), item.bAdded ? ", added" : "", item.bLocked ? (IsLocked(actor.get(), item.object) ? ", locked" : ", asked locked but not marked") : "", item.replaced.size());
			if (bKeep) {
				std::scoped_lock guard(g_equippedLock);
				g_equipped.push_back(item);
			}
		});
		return true;
	}

	UnequipSlotFunction::UnequipSlotFunction()
	{
		slotComponent = AddComponent<NumericFunctionComponent>("Slot", "The slot to empty.");
		skipLockedComponent = AddComponent<BoolFunctionComponent>("Skip locked", "Leave the item on when it is locked.");
		// The slots by name, as IsWornInSlot lists them: set here, a function made in the editor never post-initialised
		slotComponent->value.getEnumMap = &Conditions::IsWornInSlotHasKeywordCondition::GetEnumMap;
	}

	RE::BSString UnequipSlotFunction::GetArgument() const
	{
		const auto& map = Conditions::IsWornInSlotHasKeywordCondition::GetEnumMap();
		const auto it = map.find(static_cast<std::int32_t>(slotComponent->GetNumericValue(nullptr)));
		return it != map.end() ? it->second.data() : "(Invalid)";
	}

	bool UnequipSlotFunction::RunImpl(RE::TESObjectREFR* a_refr, void*) const
	{
		auto* actor = a_refr ? a_refr->As<RE::Actor>() : nullptr;
		const auto slot = static_cast<std::int32_t>(slotComponent->GetNumericValue(a_refr));
		if (!actor || slot < 0 || slot > 31) {
			logger::warn("UnequipSlot: {}", !actor ? "the reference is not an actor" : "its slot is not one of the 32");
			return false;
		}
		const bool bSkipLocked = skipLockedComponent->bValue;
		SKSE::GetTaskInterface()->AddTask([handle = actor->GetHandle(), slot, bSkipLocked] {
			const auto actor = handle.get();
			if (!actor) {
				return;
			}
			auto* armor = actor->GetWornArmor(static_cast<RE::BGSBipedObjectForm::BipedObjectSlot>(1u << slot));
			if (!armor) {
				return;
			}
			if (bSkipLocked && IsLocked(actor.get(), armor)) {
				logger::info("UnequipSlot: {:08X} left on {:08X}: it is locked", armor->GetFormID(), actor->GetFormID());
				return;
			}
			RE::ActorEquipManager::GetSingleton()->UnequipObject(actor.get(), armor, nullptr, 1, nullptr, false, true, true, true);
		});
		return true;
	}

	bool PlaySoundFunction::IsLooping() const
	{
		const auto form = formComponent->GetTESFormValue();
		return form && Loops(form->As<RE::BGSSoundDescriptorForm>());
	}

	bool PlaySoundFunction::RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const
	{
		// The descriptor's sound, following the ref's 3D
		if (const auto form = formComponent->GetTESFormValue()) {
			if (const auto descriptor = form->As<RE::BGSSoundDescriptorForm>()) {
				RE::BSSoundHandle handle;
				RE::BSAudioManager::GetSingleton()->GetSoundHandle(handle, descriptor);
				if (a_refr) {
					handle.SetObjectToFollow(a_refr->Get3D());
				}
				handle.Play();
				// A looping one kept, to be stopped as its clip or modifier ends or after its time
				if (a_refr && Loops(descriptor)) {
					PlayingSound playing{ handle, a_refr->GetHandle(), static_cast<const SubMod*>(a_parentSubMod) };
					if (stopComponent->GetStop() == SoundStopFunctionComponent::Stop::kTime) {
						playing.endsAt = Resolve::Now() + (std::max)(durationComponent->GetNumericValue(a_refr), 0.f);
					} else if (!playing.subMod) {
						logger::warn("PlaySound: looping sound {:08X} has no clip or modifier to end it", descriptor->GetFormID());
						return true;
					}
					std::scoped_lock guard(g_soundsLock);
					g_sounds.push_back(std::move(playing));
				}
				return true;
			}
		}
		return false;
	}

	SendAnimEventFunction::SendAnimEventFunction()
	{
		eventNameComponent = AddComponent<TextFunctionComponent>("Event name", "The behavior graph event to send. Pick lists the reference actor's.");
		eventNameComponent->SetAllowSpaces(false);
		AnimationGraph::SetEventPicker(eventNameComponent->text);
	}

	bool SendAnimEventFunction::RunImpl(RE::TESObjectREFR* a_refr, void*) const
	{
		if (!a_refr) {
			logger::warn("SendAnimEvent: no reference to send '{}' to", eventNameComponent->GetTextValue().c_str());
			return false;
		}
		ModRegistry::GetSingleton().QueueJob<Jobs::NotifyAnimationGraphJob>(a_refr, eventNameComponent->GetTextValue());
		return true;
	}

	PlayVoiceLineFunction::PlayVoiceLineFunction()
	{
		sourceComponent = AddComponent<ChoiceFunctionComponent>("Source", "Vanilla: a dialogue line in a voice type. DBVO: a player line by its text, in the DBVO pack chosen for the save. DBReV: a player line, in the DBReV pack chosen for the character.",
			std::vector<ChoiceFunctionComponent::Choice>{ { "vanilla", "Vanilla" }, { "voiceover", "DBVO" }, { "dbrev", "DBReV" } });
		lineComponent = AddComponent<ShownWhenFunctionComponent<OptionalFormFunctionComponent>>("Line", "The dialogue line to say. Pick lists the topics; opening one reads its lines.", RE::FormType::Info);
		lineComponent->shownWhen = [this] { return sourceComponent->Get() == kVanilla; };
		Triggers::SetLinePicker(lineComponent->form);
		voiceComponent = AddComponent<ShownWhenFunctionComponent<OptionalFormFunctionComponent>>("Voice type", "Optional. The voice the line is said in; empty, the ref's own. Pick lists the voice types that recorded the line.", RE::FormType::VoiceType);
		voiceComponent->shownWhen = [this] { return sourceComponent->Get() == kVanilla; };
		voiceComponent->form.pickOverride = [this](RE::FormID a_current, std::uint64_t& a_picked) {
			return UI::UICommon::AsyncPicker("VoiceOfLine", [this] {
				const bool bLine = lineComponent->GetTESFormValue() && lineComponent->GetTESFormValue()->As<RE::TESTopicInfo>();
				return std::vector<UI::UICommon::AsyncPickerGroup>{ { "Voices that recorded the line", 0, {}, bLine ? "(no voice type recorded it)" : "(no line picked)" } };
			}, [this](std::uint64_t) {
				std::vector<UI::UICommon::PickerItem> items;
				auto* form = lineComponent->GetTESFormValue();
				auto* line = form ? form->As<RE::TESTopicInfo>() : nullptr;
				auto* data = RE::TESDataHandler::GetSingleton();
				if (!line || !data) {
					return items;
				}
				for (auto* voice : data->GetFormArray<RE::BGSVoiceType>()) {
					if (voice && !DialoguePlay::VoiceFileOf(line, voice, 1).empty()) {
						items.push_back({ std::format("{} ({:08X})", voice->GetFormEditorID(), voice->GetFormID()), {}, voice->GetFormID() });
					}
				}
				std::ranges::sort(items, {}, &UI::UICommon::PickerItem::label);
				return items;
			}, a_current, a_picked);
		};
		inHeadComponent = AddComponent<ShownWhenFunctionComponent<BoolFunctionComponent>>("In head", "Heard flat wherever the player is, as a thought, rather than from the ref; its lips do not move.");
		inHeadComponent->shownWhen = [this] { return sourceComponent->Get() == kVanilla; };
		textComponent = AddComponent<ShownWhenFunctionComponent<TextFunctionComponent>>("Player line", "The player line, as the dialogue menu shows it. Pick lists the player topics, those the active voice pack has not recorded greyed; it is kept as text, so another pack's recording of it plays.");
		textComponent->shownWhen = [this] { return sourceComponent->Get() == kDbvo; };
		textComponent->text.SetPickerItems([] {
			// The player's dialogue topics by plugin, each once
			std::vector<UI::UICommon::PickerItem> items;
			auto* data = RE::TESDataHandler::GetSingleton();
			if (!data) {
				return items;
			}
			const auto pack = DialoguePlay::ActivePack();
			std::unordered_set<std::string> seen;
			for (auto* topic : data->GetFormArray<RE::TESTopic>()) {
				const char* name = topic ? topic->GetFullName() : nullptr;
				const auto* file = topic ? topic->GetFile(0) : nullptr;
				// A name with no letter, "...", is no line anyone says
				if (!name || !file || topic->data.type.get() != RE::DIALOGUE_TYPES::kPlayerDialogue || std::ranges::none_of(std::string_view(name), [](char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0; })) {
					continue;
				}
				const std::string group(file->GetFilename());
				if (!seen.insert(group + "|" + name).second) {
					continue;
				}
				UI::UICommon::PickerItem item{ name, group };
				if (pack.empty()) {
					item.greyed = "No DBVO voice pack is installed.";
				} else if (DialoguePlay::PackLineFile(name).empty()) {
					item.greyed = std::format("'{}' has not recorded it.", pack);
				}
				items.push_back(std::move(item));
			}
			// By plugin, then text; each item's value its place, which is what the text box reads back
			std::ranges::stable_sort(items, [](const UI::UICommon::PickerItem& a, const UI::UICommon::PickerItem& b) { return a.group != b.group ? a.group < b.group : a.label < b.label; });
			for (std::size_t i = 0; i < items.size(); ++i) {
				items[i].value = i;
			}
			return items;
		},
			[](std::string_view a_text) -> std::string {
				if (a_text.empty()) {
					return {};
				}
				return DialoguePlay::PackLineFile(a_text).empty() ? std::format("{} (not recorded)", a_text) : std::string(a_text);
			});
		dbrevLineComponent = AddComponent<ShownWhenFunctionComponent<OptionalFormFunctionComponent>>("Player topic", "The player topic, which DBReV names its file after. Pick lists the player topics by plugin, those the character's DBReV pack has not recorded greyed.", RE::FormType::Dialogue);
		dbrevLineComponent->shownWhen = [this] { return sourceComponent->Get() == kDbrev; };
		dbrevLineComponent->form.pickOverride = [](RE::FormID a_current, std::uint64_t& a_picked) {
			// The plugins with player topics, in load order
			const auto plugins = [] {
				std::vector<std::string> out;
				for (const auto& group : Triggers::TopicGroups()) {
					const auto* topic = RE::TESForm::LookupByID<RE::TESTopic>(static_cast<RE::FormID>(group.key));
					if (topic && topic->data.type.get() == RE::DIALOGUE_TYPES::kPlayerDialogue && (out.empty() || out.back() != group.section)) {
						out.push_back(group.section);
					}
				}
				return out;
			};
			return UI::UICommon::AsyncPicker("DbrevTopic", [plugins] {
				std::vector<UI::UICommon::AsyncPickerGroup> groups;
				for (auto& plugin : plugins()) {
					groups.push_back({ std::move(plugin), groups.size(), {} });
				}
				return groups;
			}, [plugins](std::uint64_t a_plugin) {
				std::vector<UI::UICommon::PickerItem> items;
				const auto names = plugins();
				if (a_plugin >= names.size()) {
					return items;
				}
				const auto pack = DialoguePlay::DbrevPack();
				for (const auto& group : Triggers::TopicGroups()) {
					const auto* topic = group.section == names[a_plugin] ? RE::TESForm::LookupByID<RE::TESTopic>(static_cast<RE::FormID>(group.key)) : nullptr;
					if (!topic || topic->data.type.get() != RE::DIALOGUE_TYPES::kPlayerDialogue) {
						continue;
					}
					UI::UICommon::PickerItem item{ group.label, {}, topic->GetFormID() };
					if (!pack) {
						item.greyed = "Waiting for DBReV to name the character's pack; open the list again.";
					} else if (pack->empty()) {
						item.greyed = "The character has no DBReV voice pack.";
					} else if (DialoguePlay::DbrevTopicFile(topic, *pack).empty()) {
						item.greyed = std::format("'{}' has not recorded it.", *pack);
					}
					items.push_back(std::move(item));
				}
				return items;
			}, a_current, a_picked, "Search plugins...");
		};
	}

	RE::BSString PlayVoiceLineFunction::GetArgument() const
	{
		switch (sourceComponent->Get()) {
		case kDbvo:
			return textComponent->GetTextValue();
		case kDbrev:
			return dbrevLineComponent->GetArgument();
		default:
			return lineComponent->GetArgument();
		}
	}

	bool PlayVoiceLineFunction::RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const
	{
		auto* actor = a_refr ? a_refr->As<RE::Actor>() : nullptr;
		if (!actor) {
			logger::warn("PlayVoiceLine: the reference is not an actor to say it");
			return false;
		}
		const auto source = sourceComponent->Get();
		if (source == kDbvo) {
			DialoguePlay::PlayPackLine(actor, textComponent->GetTextValue().c_str());
			return true;
		}
		if (source == kDbrev) {
			auto* form = dbrevLineComponent->GetTESFormValue();
			auto* topic = form ? form->As<RE::TESTopic>() : nullptr;
			if (!topic) {
				logger::warn("PlayVoiceLine: its player topic is not in the load order");
				return false;
			}
			DialoguePlay::PlayDbrevTopic(actor, topic);
			return true;
		}
		auto* form = lineComponent->GetTESFormValue();
		auto* line = form ? form->As<RE::TESTopicInfo>() : nullptr;
		if (!line) {
			logger::warn("PlayVoiceLine: its line is not a dialogue line in the load order");
			return false;
		}
		auto* voiceForm = voiceComponent->GetTESFormValue();
		DialoguePlay::Play(actor, line, voiceForm ? voiceForm->As<RE::BGSVoiceType>() : nullptr, inHeadComponent->bValue);
		// Its line fires OnDialogueLine, not on the clip that said it
		if (auto* clip = dynamic_cast<const Clip*>(static_cast<SubMod*>(a_parentSubMod)); clip && line->parentTopic) {
			ClipPlayer::NoteSaid(a_refr, line->parentTopic->GetFormID(), clip);
		}
		ClipPlayer::Queue(a_refr, ClipPlayer::Event::kDialogueLine, line->GetFormID());
		return true;
	}

	PlayDialogueFunction::PlayDialogueFunction()
	{
		topicComponent = AddComponent<FormFunctionComponent>("Topic", "The dialogue topic to say. Pick lists every topic with a line.", RE::FormType::Dialogue);
		topicComponent->form.pickOverride = [](RE::FormID a_current, std::uint64_t& a_picked) {
			// The plugins in load order, each one's topics read, and checked against the reference actor, only once it is opened
			const auto plugins = [] {
				std::vector<std::string> out;
				for (const auto& group : Triggers::TopicGroups()) {
					if (out.empty() || out.back() != group.section) {
						out.push_back(group.section);
					}
				}
				return out;
			};
			return UI::UICommon::AsyncPicker("Topic", [plugins] {
				// The reference actor's last topics on top
				std::vector<UI::UICommon::AsyncPickerGroup> groups{ { "Recently played", Triggers::kRecentGroup, {}, UI::UIManager::GetSingleton().GetRefrToEvaluate() ? "" : "(no reference selected)" } };
				for (auto& plugin : plugins()) {
					groups.push_back({ std::move(plugin), groups.size() - 1, {} });
				}
				return groups;
			}, [plugins](std::uint64_t a_plugin) {
				// A topic none of whose lines the reference actor can say greyed
				std::vector<UI::UICommon::PickerItem> items;
				auto* refr = UI::UIManager::GetSingleton().GetRefrToEvaluate();
				std::vector<UI::UICommon::AsyncPickerGroup> topics;
				if (a_plugin == Triggers::kRecentGroup) {
					for (const auto id : ClipPlayer::RecentLines(refr)) {
						const auto* info = RE::TESForm::LookupByID<RE::TESTopicInfo>(id);
						const auto* topic = info ? info->parentTopic : nullptr;
						if (topic && std::ranges::none_of(topics, [&](const auto& a_group) { return a_group.key == topic->GetFormID(); })) {
							topics.push_back({ Triggers::TopicLabel(topic), topic->GetFormID(), {} });
						}
					}
				} else {
					const auto names = plugins();
					if (a_plugin >= names.size()) {
						return items;
					}
					for (auto& group : Triggers::TopicGroups()) {
						if (group.section == names[a_plugin]) {
							topics.push_back(std::move(group));
						}
					}
				}
				for (auto& group : topics) {
					UI::UICommon::PickerItem item{ std::move(group.label), {}, group.key };
					const auto* topic = RE::TESForm::LookupByID<RE::TESTopic>(static_cast<RE::FormID>(group.key));
					if (auto idle = Triggers::TopicIdle(topic); !idle.empty()) {
						item.greyed = std::move(idle);
					} else if (refr && topic && topic->topicInfos) {
						const bool bAny = std::ranges::any_of(std::span(topic->topicInfos, topic->numTopicInfos), [&](RE::TESTopicInfo* a_info) { return a_info && Triggers::LineHoldsFor(a_info, refr); });
						if (!bAny) {
							item.greyed = std::format("None of its lines can be said by {}.", refr->GetDisplayFullName());
						}
					}
					items.push_back(std::move(item));
				}
				return items;
			}, a_current, a_picked);
		};
		inHeadComponent = AddComponent<BoolFunctionComponent>("In head", "Spoken in the player's head, as a thought, rather than from the ref.");
	}

	bool PlayDialogueFunction::RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const
	{
		auto* topic = topicComponent->GetTESFormValue() ? topicComponent->GetTESFormValue()->As<RE::TESTopic>() : nullptr;
		if (!a_refr || !topic) {
			logger::warn("PlayDialogue: {}", !a_refr ? "no reference to say it" : "its topic is not a topic in the load order");
			return false;
		}
		if (auto* actor = a_refr->As<RE::Actor>(); actor && Actor_IsTalking(actor)) {
			logger::info("PlayDialogue: {:08X} is talking already; topic {:08X} not said", a_refr->GetFormID(), topic->GetFormID());
			return false;
		}
		auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
		if (!vm) {
			logger::error("PlayDialogue: no Papyrus VM");
			return false;
		}
		// ObjectReference.Say on the ref's script object, bound as a Papyrus argument binds it
		RE::BSScript::Variable self;
		self.Pack(a_refr);
#pragma push_macro("GetObject")
#undef GetObject
		auto object = self.GetObject();
#pragma pop_macro("GetObject")
		if (!object) {
			logger::warn("PlayDialogue: {:08X} has no script object to call Say on; topic {:08X} not said", a_refr->GetFormID(), topic->GetFormID());
			return false;
		}
		// Its line does not fire the clip that said it
		if (auto* clip = dynamic_cast<const Clip*>(static_cast<SubMod*>(a_parentSubMod))) {
			ClipPlayer::NoteSaid(a_refr, topic->GetFormID(), clip);
		}
		auto* args = RE::MakeFunctionArguments(std::move(topic), static_cast<RE::Actor*>(nullptr), static_cast<bool>(inHeadComponent->bValue));
		RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> callback;
		// The topic's lines whose conditions hold for the speaker: with none, Say has nothing to say
		const auto* said = topicComponent->GetTESFormValue()->As<RE::TESTopic>();
		std::uint32_t passing = 0;
		for (std::uint32_t i = 0; i < said->numTopicInfos; ++i) {
			if (auto* info = said->topicInfos[i]; info && Triggers::LineHoldsFor(info, a_refr)) {
				++passing;
			}
		}
		const bool bSent = vm->DispatchMethodCall1(object, "Say"sv, args, callback);
		const char* editorID = Utils::EditorID(said);
		logger::info("PlayDialogue: Say topic {:08X} '{}' on {:08X} {}: {} of its {} line(s) open to the speaker, judged on who it is", said->GetFormID(), editorID ? editorID : "", a_refr->GetFormID(), bSent ? "sent" : "not sent, the VM refused the call", passing, said->numTopicInfos);
		return bSent;
	}
}
