#include "Triggers.h"

#include "AnimationGraph.h"
#include "ClipPlayer.h"
#include "DialoguePlay.h"
#include "ModRegistry.h"
#include "RegisteredMods.h"
#include "UI/UIManager.h"

#include <format>
#include <map>

namespace Triggers
{
	void TriggerPresetComponent::Parse(const rapidjson::Value& a_value)
	{
		if (a_value.IsString()) {
			presetName = a_value.GetString();
		}
	}

	rapidjson::Value TriggerPresetComponent::Serialize(rapidjson::Document::AllocatorType& a_allocator)
	{
		return rapidjson::Value(presetName.data(), static_cast<rapidjson::SizeType>(presetName.size()), a_allocator);
	}

	TriggerPreset* TriggerPresetComponent::GetPreset() const
	{
		return mod && !presetName.empty() ? mod->FindTriggerPreset(presetName) : nullptr;
	}

	bool TriggerPresetComponent::IsValid() const
	{
		// Unknown until the mod is known; then it has to name a preset with a trigger in it
		if (!mod) {
			return !presetName.empty();
		}
		const auto* preset = GetPreset();
		return preset && !preset->IsEmpty();
	}

	bool TriggerPresetComponent::DisplayInUI(bool a_bEditable, float a_firstColumnWidthPercent)
	{
		bool bEdited = false;
		if (a_bEditable && mod) {
			ImGui::SetNextItemWidth(UI::UICommon::FirstColumnWidth(a_firstColumnWidthPercent));
			ImGui::PushID(&presetName);
			if (ImGui::BeginCombo("##Preset", presetName.data())) {
				const auto list = [&](RegisteredMod* a_mod) {
					a_mod->ForEachTriggerPreset([&](TriggerPreset* a_preset) {
						const auto name = a_preset->GetName();
						const bool bSelected = GetPreset() == a_preset;
						if (ImGui::Selectable(std::format("{}##{}", name, reinterpret_cast<std::uintptr_t>(a_preset)).data(), bSelected) && !bSelected) {
							presetName = name;
							bEdited = true;
						}
						if (bSelected) {
							ImGui::SetItemDefaultFocus();
						}
						return RE::BSVisit::BSVisitControl::kContinue;
					});
				};
				// The mod's own, then each mod it requires under its name
				list(mod);
				mod->ForEachRequiredMod([&](RegisteredMod* a_required) {
					ImGui::SeparatorText(a_required->GetName().data());
					list(a_required);
				});
				ImGui::EndCombo();
			}
			ImGui::PopID();
			if (const auto* preset = GetPreset()) {
				UI::UICommon::SecondColumn(a_firstColumnWidthPercent);
				UI::UICommon::TextUnformattedEllipsis(preset->GetDescription().data());
			}
		} else {
			ImGui::TextUnformatted(presetName.data());
		}
		return bEdited;
	}

	PresetTrigger::PresetTrigger()
	{
		preset = AddComponent<TriggerPresetComponent>("Preset"sv, "The trigger preset whose triggers fire this clip."sv);
	}

	bool TriggerSetContainsPreset(TriggerSet* a_triggerSet, const TriggerPreset* a_preset)
	{
		bool bFound = false;
		a_triggerSet->ForEach([&](std::unique_ptr<TriggerBase>& a_trigger) {
			if (auto* presetTrigger = dynamic_cast<PresetTrigger*>(a_trigger.get()); presetTrigger && presetTrigger->preset->GetPreset() == a_preset) {
				bFound = true;
				return RE::BSVisit::BSVisitControl::kStop;
			}
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		return bFound;
	}

	// Every dialogue topic with a line, by its editor id or name and its plugin, in load order
	bool LineHoldsFor(RE::TESTopicInfo* a_info, RE::TESObjectREFR* a_refr)
	{
		// Only conditions on the speaker, a quest or a global are tested: any other needs the dialogue's own context, a
		// quest's aliases or a package, and crashes without it. Without an OR, one failing rules the line out
		using Function = RE::FUNCTION_DATA::FunctionID;
		using Object = RE::CONDITIONITEMOBJECT;
		constexpr std::array kFixed{ Function::kGetIsID, Function::kGetIsRace, Function::kGetIsSex, Function::kGetIsVoiceType, Function::kGetInFaction,
			Function::kGetFactionRank, Function::kGetIsClass, Function::kGetIsPlayableRace, Function::kHasKeyword, Function::kGetStage, Function::kGetStageDone,
			Function::kGetQuestRunning, Function::kGetQuestCompleted, Function::kGetGlobalValue, Function::kIsInDialogueWithPlayer };
		const auto checkable = [&](const RE::TESConditionItem* a_item) {
			const auto object = a_item->data.object.get();
			return std::ranges::find(kFixed, a_item->data.functionData.function.get()) != kFixed.end() && (object == Object::kSelf || object == Object::kTarget) &&
			       !a_item->data.flags.usesAliases && !a_item->data.flags.usePackData;
		};
		bool bAnyOr = false;
		for (auto* item = a_info->objConditions.head; item; item = item->next) {
			bAnyOr = bAnyOr || item->data.flags.isOR;
		}
		for (auto* item = a_info->objConditions.head; item; item = item->next) {
			if (bAnyOr) {
				// With an OR the list is tested whole, so every condition has to be one that can be
				if (!checkable(item)) {
					return true;
				}
			} else if (checkable(item)) {
				RE::ConditionCheckParams params(a_refr, a_refr);
				if (!item->IsTrue(params)) {
					return false;
				}
			}
		}
		return !bAnyOr || a_info->objConditions.IsTrue(a_refr, a_refr);
	}

	std::string TopicIdle(const RE::TESTopic* a_topic)
	{
		const auto* quest = a_topic ? a_topic->ownerQuest : nullptr;
		if (!quest || quest->IsRunning()) {
			return {};
		}
		const char* name = Utils::EditorID(quest);
		return std::format("Its quest, {}, is not running.", name && *name ? name : std::format("{:08X}", quest->GetFormID()));
	}

	std::string TopicLabel(const RE::TESTopic* a_topic)
	{
		std::string_view name = Utils::EditorID(a_topic);
		if (name.empty()) {
			name = a_topic->GetName();
		}
		const auto* file = a_topic->GetFile(0);
		const auto localID = !file ? a_topic->GetFormID() : file->IsLight() ? (a_topic->GetFormID() & 0xFFF) : (a_topic->GetFormID() & 0xFFFFFF);
		return std::format("{} ({:X})", name.empty() ? "No name"sv : name, localID);
	}

	std::vector<UI::UICommon::AsyncPickerGroup> TopicGroups()
	{
		struct Entry
		{
			std::uint32_t order;
			bool bUnnamed;
			UI::UICommon::AsyncPickerGroup group;
		};
		std::vector<Entry> entries;
		if (auto* dataHandler = RE::TESDataHandler::GetSingleton()) {
			for (auto* topic : dataHandler->GetFormArray<RE::TESTopic>()) {
				if (!topic || topic->numTopicInfos == 0) {
					continue;
				}
				std::string_view name = Utils::EditorID(topic);
				if (name.empty()) {
					name = topic->GetName();
				}
				const auto* file = topic->GetFile(0);
				UI::UICommon::AsyncPickerGroup group;
				group.label = TopicLabel(topic);
				group.key = topic->GetFormID();
				group.section = file ? std::string(file->GetFilename()) : std::string("Created in game");
				entries.push_back({ file ? file->GetPartialIndex() : 0xFFFFFFFF, name.empty(), std::move(group) });
			}
		}
		// By plugin in load order, each plugin's named topics before its unnamed ones
		std::ranges::sort(entries, [](const Entry& a, const Entry& b) {
			if (a.order != b.order) {
				return a.order < b.order;
			}
			if (a.bUnnamed != b.bUnnamed) {
				return !a.bUnnamed;
			}
			return a.group.label < b.group.label;
		});
		std::vector<UI::UICommon::AsyncPickerGroup> out;
		out.reserve(entries.size());
		for (auto& entry : entries) {
			out.push_back(std::move(entry.group));
		}
		return out;
	}

	namespace
	{
		// One line as the picker shows it, its first response's text read from its plugin, "<text> (ID)": greyed when its
		// conditions do not hold for the reference actor now, or when its topic's quest is not running; main thread only
		UI::UICommon::PickerItem LineItem(RE::TESTopicInfo* a_info, RE::TESObjectREFR* a_refr, const std::string& a_idle)
		{
			auto* info = a_info;
			{
				std::string text;
				RE::TESTopicInfo::TESResponseList list{ nullptr };
				info->GetResponseList(&list);
				if (list.head && list.head->responseText.c_str()) {
					text = list.head->responseText.c_str();
				}
				// TODO: the list's nodes are not freed: who owns them is not known, and freeing them corrupted the heap.
				// A few hundred bytes per line, read once per topic per session
				const auto* file = info->GetFile(0);
				const auto localID = !file ? info->GetFormID() : file->IsLight() ? (info->GetFormID() & 0xFFF) : (info->GetFormID() & 0xFFFFFF);
				UI::UICommon::PickerItem item;
				item.label = text.empty() ? std::format("(no text) ({:X})", localID) : std::format("{} ({:X})", text, localID);
				item.value = info->GetFormID();
				if (!a_idle.empty()) {
					item.greyed = a_idle;
				} else if (a_refr && !LineHoldsFor(info, a_refr)) {
					item.greyed = std::format("Its conditions do not hold for {} now.", a_refr->GetDisplayFullName());
				}
				return item;
			}
		}

		// A topic's lines; the Recently played group's, the reference actor's last lines
		std::vector<UI::UICommon::PickerItem> TopicLines(std::uint64_t a_topic)
		{
			std::vector<UI::UICommon::PickerItem> out;
			auto* refr = UI::UIManager::GetSingleton().GetRefrToEvaluate();
			if (a_topic == kRecentGroup) {
				for (const auto id : ClipPlayer::RecentLines(refr)) {
					if (auto* info = RE::TESForm::LookupByID<RE::TESTopicInfo>(id)) {
						out.push_back(LineItem(info, refr, TopicIdle(info->parentTopic)));
					}
				}
				return out;
			}
			auto* topic = RE::TESForm::LookupByID<RE::TESTopic>(static_cast<RE::FormID>(a_topic));
			if (!topic || !topic->topicInfos) {
				return out;
			}
			const auto idle = TopicIdle(topic);
			for (std::uint32_t i = 0; i < topic->numTopicInfos; ++i) {
				if (auto* info = topic->topicInfos[i]) {
					out.push_back(LineItem(info, refr, idle));
				}
			}
			return out;
		}

		// The topics, the Recently played group on top
		std::vector<UI::UICommon::AsyncPickerGroup> LineGroups()
		{
			auto groups = TopicGroups();
			groups.insert(groups.begin(), UI::UICommon::AsyncPickerGroup{ "Recently played", kRecentGroup, {}, UI::UIManager::GetSingleton().GetRefrToEvaluate() ? "" : "(no reference selected)" });
			return groups;
		}
	}

	OnDialogueLineTrigger::OnDialogueLineTrigger()
	{
		source = AddComponent<ChoiceTriggerComponent>("Source"sv, "Vanilla: a dialogue line the actor begins. DBVO: a player line DBVO voices, by its text. DBReV: a player topic DBReV voices."sv);
		source->choices = { { "vanilla", "Vanilla" }, { "dbvo", "DBVO" }, { "dbrev", "DBReV" } };
		topicInfo = AddComponent<FormTriggerComponent>("Topic info"sv, "The line to fire on, a topic info. Pick lists the dialogue topics; opening one reads its lines."sv);
		topicInfo->value.SetFormTypeFilter(RE::FormType::Info);
		SetLinePicker(topicInfo->value);
		topicInfo->shownWhen = [this] { return GetSource() == kVanilla; };
		line = AddComponent<TextTriggerComponent>("Player line"sv, "The player line DBVO voices, as the dialogue menu shows it; any case. Empty for any line."sv);
		line->value.SetAllowSpaces(true);
		SetDbvoLinePicker(line->value);
		line->shownWhen = [this] { return GetSource() == kDbvo; };
		topic = AddComponent<OptionalFormTriggerComponent>("Player topic"sv, "The player topic DBReV voices. Empty for any topic."sv);
		topic->value.SetFormTypeFilter(RE::FormType::Dialogue);
		SetDbrevTopicPicker(topic->value);
		topic->shownWhen = [this] { return GetSource() == kDbrev; };
	}

	void ChoiceTriggerComponent::Parse(const rapidjson::Value& a_value)
	{
		if (!a_value.IsString()) {
			return;
		}
		const std::string_view key = a_value.GetString();
		if (const auto found = std::ranges::find(choices, key, &Choice::key); found != choices.end()) {
			index = static_cast<std::size_t>(std::distance(choices.begin(), found));
		} else {
			logger::warn("storage: '{}' has no choice '{}'; '{}' kept", _name, key, choices[index].key);
		}
	}

	rapidjson::Value ChoiceTriggerComponent::Serialize(rapidjson::Document::AllocatorType&)
	{
		const auto key = choices[index].key;
		return rapidjson::Value(rapidjson::StringRef(key.data(), key.size()));
	}

	bool ChoiceTriggerComponent::DisplayInUI(bool a_bEditable, float a_firstColumnWidthPercent)
	{
		int at = static_cast<int>(index);
		bool bEdited = false;
		ImGui::PushID(this);
		ImGui::BeginDisabled(!a_bEditable);
		ImGui::SetNextItemWidth(UI::UICommon::FirstColumnWidth(a_firstColumnWidthPercent));
		if (ImGui::SliderInt("##choice", &at, 0, static_cast<int>(choices.size()) - 1, choices[at].label.data())) {
			index = static_cast<std::size_t>(at);
			bEdited = true;
		}
		ImGui::EndDisabled();
		ImGui::PopID();
		return bEdited;
	}

	void SetLinePicker(Components::TESFormValue<RE::TESForm>& a_value)
	{
		a_value.pickOverride = [](std::uint64_t a_current, std::uint64_t& a_picked) {
			return UI::UICommon::AsyncPicker("TopicInfo", LineGroups, TopicLines, a_current, a_picked, "Search topics...");
		};
	}

	void SetDbvoLinePicker(Components::TextValue& a_value)
	{
		a_value.SetPickerItems([] {
			// The player's dialogue topics by plugin, each once
			std::vector<UI::UICommon::PickerItem> items;
			auto* data = RE::TESDataHandler::GetSingleton();
			if (!data) {
				return items;
			}
			const auto pack = DialoguePlay::ActivePack();
			const auto greyed = [&](std::string_view a_text) -> std::string {
				return pack.empty() ? std::string("The save names no installed DBVO voice pack.") : DialoguePlay::PackLineFile(a_text).empty() ? std::format("'{}' has not recorded it.", pack) : std::string{};
			};
			// The reference actor's last lines on top, the player's when none is picked
			constexpr std::string_view kRecent = "Recently played";
			auto* refr = UI::UIManager::GetSingleton().GetRefrToEvaluate();
			for (const auto& text : ClipPlayer::RecentVoiceOver(refr ? refr : RE::PlayerCharacter::GetSingleton(), "dbvo")) {
				items.push_back({ text, std::string(kRecent), 0, {}, greyed(text) });
			}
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
				items.push_back({ name, group, 0, {}, greyed(name) });
			}
			// Recently played first as played, then by plugin and text; each item's value its place, which is what the
			// text box reads back
			std::ranges::stable_sort(items, [&](const UI::UICommon::PickerItem& a, const UI::UICommon::PickerItem& b) {
				const bool bRecentA = a.group == kRecent, bRecentB = b.group == kRecent;
				if (bRecentA || bRecentB) {
					return bRecentA && !bRecentB;
				}
				return a.group != b.group ? a.group < b.group : a.label < b.label;
			});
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
	}

	void SetDbrevTopicPicker(Components::TESFormValue<RE::TESForm>& a_value)
	{
		a_value.pickOverride = [](RE::FormID a_current, std::uint64_t& a_picked) {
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
				// The reference actor's last topics on top, the player's when none is picked
				std::vector<UI::UICommon::AsyncPickerGroup> groups{ { "Recently played", Triggers::kRecentGroup, {}, {} } };
				for (auto& plugin : plugins()) {
					groups.push_back({ std::move(plugin), groups.size() - 1, {} });
				}
				return groups;
			}, [plugins](std::uint64_t a_plugin) {
				std::vector<UI::UICommon::PickerItem> items;
				std::vector<std::pair<const RE::TESTopic*, std::string>> topics;
				if (a_plugin == Triggers::kRecentGroup) {
					auto* refr = UI::UIManager::GetSingleton().GetRefrToEvaluate();
					for (const auto& id : ClipPlayer::RecentVoiceOver(refr ? refr : RE::PlayerCharacter::GetSingleton(), "dbrev")) {
						RE::FormID formID = 0;
						std::from_chars(id.data(), id.data() + id.size(), formID, 16);
						if (const auto* topic = RE::TESForm::LookupByID<RE::TESTopic>(formID)) {
							topics.emplace_back(topic, Triggers::TopicLabel(topic));
						}
					}
				} else {
					const auto names = plugins();
					if (a_plugin >= names.size()) {
						return items;
					}
					for (const auto& group : Triggers::TopicGroups()) {
						const auto* topic = group.section == names[a_plugin] ? RE::TESForm::LookupByID<RE::TESTopic>(static_cast<RE::FormID>(group.key)) : nullptr;
						if (topic && topic->data.type.get() == RE::DIALOGUE_TYPES::kPlayerDialogue) {
							topics.emplace_back(topic, group.label);
						}
					}
				}
				const auto pack = DialoguePlay::DbrevPack();
				for (const auto& [topic, label] : topics) {
					UI::UICommon::PickerItem item{ label, {}, topic->GetFormID() };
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

	void ModifierTriggerComponent::Parse(const rapidjson::Value& a_value)
	{
		if (!a_value.IsObject()) {
			return;
		}
		if (const auto it = a_value.FindMember("mod"); it != a_value.MemberEnd() && it->value.IsString()) {
			modName = it->value.GetString();
		}
		if (const auto it = a_value.FindMember("modifier"); it != a_value.MemberEnd() && it->value.IsString()) {
			modifierName = it->value.GetString();
		}
	}

	rapidjson::Value ModifierTriggerComponent::Serialize(rapidjson::Document::AllocatorType& a_allocator)
	{
		rapidjson::Value object(rapidjson::kObjectType);
		object.AddMember("mod", rapidjson::Value(modName.data(), static_cast<rapidjson::SizeType>(modName.size()), a_allocator), a_allocator);
		object.AddMember("modifier", rapidjson::Value(modifierName.data(), static_cast<rapidjson::SizeType>(modifierName.size()), a_allocator), a_allocator);
		return object;
	}

	bool ModifierTriggerComponent::Names(const SubMod* a_modifier, const RegisteredMod* a_ownMod) const
	{
		if (!a_modifier || a_modifier->GetName() != modifierName) {
			return false;
		}
		const auto* parent = a_modifier->GetParentMod();
		return parent && (modName.empty() ? parent == a_ownMod : parent->GetName() == modName);
	}

	bool ModifierTriggerComponent::DisplayInUI(bool a_bEditable, float a_firstColumnWidthPercent)
	{
		bool bEdited = false;
		if (a_bEditable && mod) {
			// The clip's own mod first, then each mod it requires under its name
			ImGui::SetNextItemWidth(UI::UICommon::FirstColumnWidth(a_firstColumnWidthPercent));
			ImGui::PushID(this);
			if (ImGui::BeginCombo("##Modifier", GetArgument().data())) {
				const auto list = [&](RegisteredMod* a_mod, bool a_bOwn) {
					a_mod->ForEachSubMod([&](SubMod* a_subMod) {
						if (a_subMod->GetKind() != SubModKind::kModifier) {
							return RE::BSVisit::BSVisitControl::kContinue;
						}
						const bool bSelected = modifierName == a_subMod->GetName() && (a_bOwn ? modName.empty() : modName == a_mod->GetName());
						if (ImGui::Selectable(std::format("{}##{}", a_subMod->GetName(), reinterpret_cast<std::uintptr_t>(a_subMod)).data(), bSelected) && !bSelected) {
							modName = a_bOwn ? std::string{} : std::string(a_mod->GetName());
							modifierName = a_subMod->GetName();
							bEdited = true;
						}
						if (bSelected) {
							ImGui::SetItemDefaultFocus();
						}
						return RE::BSVisit::BSVisitControl::kContinue;
					});
				};
				list(mod, true);
				mod->ForEachRequiredMod([&](RegisteredMod* a_mod) {
					ImGui::SeparatorText(a_mod->GetName().data());
					list(a_mod, false);
				});
				ImGui::EndCombo();
			}
			ImGui::PopID();
		} else {
			ImGui::TextUnformatted(GetArgument().data());
		}
		return bEdited;
	}

	OnModifierActivatedTrigger::OnModifierActivatedTrigger()
	{
		modifier = AddComponent<ModifierTriggerComponent>("Modifier"sv, "A modifier of this mod, or of a mod this clip requires."sv);
	}

	OnModifierDeactivatedTrigger::OnModifierDeactivatedTrigger()
	{
		modifier = AddComponent<ModifierTriggerComponent>("Modifier"sv, "A modifier of this mod, or of a mod this clip requires."sv);
	}

	OnAnimationStartTrigger::OnAnimationStartTrigger()
	{
		animation = AddComponent<AnimationTriggerComponent>("Animation"sv, "The animation file, relative to the animations folder. Pick lists the reference's."sv);
		AnimationGraph::SetPickers(animation->value);
	}

	OnAnimationEndTrigger::OnAnimationEndTrigger()
	{
		animation = AddComponent<AnimationTriggerComponent>("Animation"sv, "The animation file, relative to the animations folder. Pick lists the reference's."sv);
		AnimationGraph::SetPickers(animation->value);
	}

	OnAnimationEventTrigger::OnAnimationEventTrigger()
	{
		event = AddComponent<TextTriggerComponent>("Event"sv, "The event's name, as the graph sends it; any case. Pick lists the reference's."sv);
		AnimationGraph::SetEventPicker(event->value);
	}

	OnModEventTrigger::OnModEventTrigger()
	{
		event = AddComponent<TextTriggerComponent>("Event"sv, "The mod event's name, as the mod sends it; any case."sv);
		text = AddComponent<TextTriggerComponent>("Text"sv, "Only when the event's text argument is this; any case. Empty for any."sv);
		text->value.SetAllowSpaces(true);
	}

	namespace
	{
		constexpr std::array kIntervalTypeNames{ "Static Value", "Global Variable", "Actor Value", "Random" };
		constexpr std::array kRerollNames{ "Per actor", "On activation" };
	}

	void IntervalTriggerComponent::Parse(const rapidjson::Value& a_value)
	{
		if (!a_value.IsObject()) {
			return;
		}
		if (const auto random = a_value.FindMember("random"); random != a_value.MemberEnd() && random->value.IsObject()) {
			bRandom = true;
			const auto& object = random->value;
			if (const auto it = object.FindMember("min"); it != object.MemberEnd() && it->value.IsNumber()) {
				minSeconds = it->value.GetFloat();
			}
			if (const auto it = object.FindMember("max"); it != object.MemberEnd() && it->value.IsNumber()) {
				maxSeconds = it->value.GetFloat();
			}
			if (const auto it = object.FindMember("reroll"); it != object.MemberEnd() && it->value.IsString()) {
				reroll = std::string_view(it->value.GetString()) == "actor"sv ? Reroll::kPerActor : Reroll::kOnActivation;
			}
			return;
		}
		bRandom = false;
		value.Parse(const_cast<rapidjson::Value&>(a_value));
	}

	rapidjson::Value IntervalTriggerComponent::Serialize(rapidjson::Document::AllocatorType& a_allocator)
	{
		if (!bRandom) {
			return value.Serialize(a_allocator);
		}
		rapidjson::Value random(rapidjson::kObjectType);
		random.AddMember("min", minSeconds, a_allocator);
		random.AddMember("max", maxSeconds, a_allocator);
		random.AddMember("reroll", rapidjson::StringRef(reroll == Reroll::kPerActor ? "actor" : "activation"), a_allocator);
		rapidjson::Value object(rapidjson::kObjectType);
		object.AddMember("random", random, a_allocator);
		return object;
	}

	bool IntervalTriggerComponent::DisplayInUI(bool a_bEditable, float a_firstColumnWidthPercent)
	{
		bool bEdited = false;
		// The value's own type slider, with Random after its three
		value.SetForcedType(value.GetType());
		if (a_bEditable) {
			int type = bRandom ? static_cast<int>(kIntervalTypeNames.size()) - 1 : static_cast<int>(value.GetType());
			ImGui::SetNextItemWidth(UI::UICommon::FirstColumnWidth(a_firstColumnWidthPercent));
			ImGui::PushID(this);
			if (ImGui::SliderInt("##IntervalType", &type, 0, static_cast<int>(kIntervalTypeNames.size()) - 1, kIntervalTypeNames[type])) {
				bRandom = type == static_cast<int>(kIntervalTypeNames.size()) - 1;
				if (!bRandom) {
					value.SetForcedType(static_cast<Components::NumericValue::Type>(type));
				}
				bEdited = true;
			}
			ImGui::PopID();
		}
		if (!bRandom) {
			return value.DisplayInUI(a_bEditable, a_firstColumnWidthPercent) || bEdited;
		}

		// The range rolled in, and when a roll is made again
		ImGui::PushID(this);
		ImGui::BeginDisabled(!a_bEditable);
		ImGui::SetNextItemWidth(UI::UICommon::FirstColumnWidth(a_firstColumnWidthPercent));
		if (ImGui::InputFloat("##Minimum", &minSeconds, 0.5f, 5.f, "%.2f s")) {
			minSeconds = (std::max)(minSeconds, 0.f);
			bEdited = true;
		}
		UI::UICommon::SecondColumn(a_firstColumnWidthPercent);
		ImGui::TextUnformatted("Minimum");
		ImGui::SetNextItemWidth(UI::UICommon::FirstColumnWidth(a_firstColumnWidthPercent));
		if (ImGui::InputFloat("##Maximum", &maxSeconds, 0.5f, 5.f, "%.2f s")) {
			maxSeconds = (std::max)(maxSeconds, 0.f);
			bEdited = true;
		}
		UI::UICommon::SecondColumn(a_firstColumnWidthPercent);
		ImGui::TextUnformatted("Maximum");
		int rerollIndex = static_cast<int>(reroll);
		ImGui::SetNextItemWidth(UI::UICommon::FirstColumnWidth(a_firstColumnWidthPercent));
		if (ImGui::SliderInt("##Reroll", &rerollIndex, 0, static_cast<int>(kRerollNames.size()) - 1, kRerollNames[rerollIndex])) {
			reroll = static_cast<Reroll>(rerollIndex);
			bEdited = true;
		}
		UI::UICommon::SecondColumn(a_firstColumnWidthPercent);
		ImGui::TextUnformatted("Reroll");
		ImGui::SameLine();
		UI::UICommon::HelpMarker("Per actor: each actor has its own interval, kept for good. On activation: a new interval is rolled each time the clip activates.");
		ImGui::EndDisabled();
		ImGui::PopID();
		return bEdited;
	}

	std::string IntervalTriggerComponent::GetArgument() const
	{
		if (bRandom) {
			return std::format("{:.2f}-{:.2f} s, {}", minSeconds, maxSeconds, reroll == Reroll::kPerActor ? "per actor" : "on activation");
		}
		return value.GetType() == Components::NumericValue::Type::kStaticValue ? value.GetArgument() + " s" : value.GetArgument();
	}

	bool IntervalTriggerComponent::IsValid() const
	{
		// An interval of nothing would fire every tick
		if (bRandom) {
			return minSeconds > 0.f && maxSeconds >= minSeconds;
		}
		return value.IsValid() && (value.GetType() != Components::NumericValue::Type::kStaticValue || value.GetValue(nullptr) > 0.f);
	}

	IntervalTrigger::IntervalTrigger()
	{
		interval = AddComponent<IntervalTriggerComponent>("Interval"sv, "The seconds between the clip's end and its next fire."sv);
		interval->value.SetStaticValue(30.f);
	}

	namespace
	{
		std::map<std::string, TriggerFactory, std::less<>>& Factories()
		{
			static std::map<std::string, TriggerFactory, std::less<>> factories;
			return factories;
		}

		std::vector<std::string>& TypeNames()
		{
			static std::vector<std::string> typeNames;
			return typeNames;
		}

		void Add(std::string_view a_typeName, TriggerFactory a_factory)
		{
			Factories().emplace(std::string(a_typeName), std::move(a_factory));
			TypeNames().emplace_back(a_typeName);
		}
	}

	void RegisterTriggers()
	{
		if (!TypeNames().empty()) {
			return;
		}

		Add("Interval"sv, []() { return std::make_unique<IntervalTrigger>(); });
		Add("OnHit"sv, []() { return std::make_unique<OnHitTrigger>(); });
		Add("OnDeath"sv, []() { return std::make_unique<OnDeathTrigger>(); });
		Add("OnConditionsTrue"sv, []() { return std::make_unique<OnConditionsTrueTrigger>(); });
		Add("OnDialogueLine"sv, []() { return std::make_unique<OnDialogueLineTrigger>(); });
		Add("OnAnimationStart"sv, []() { return std::make_unique<OnAnimationStartTrigger>(); });
		Add("OnAnimationEnd"sv, []() { return std::make_unique<OnAnimationEndTrigger>(); });
		Add("OnAnimationEvent"sv, []() { return std::make_unique<OnAnimationEventTrigger>(); });
		Add("OnModEvent"sv, []() { return std::make_unique<OnModEventTrigger>(); });
		Add("OnModifierActivated"sv, []() { return std::make_unique<OnModifierActivatedTrigger>(); });
		Add("OnModifierDeactivated"sv, []() { return std::make_unique<OnModifierDeactivatedTrigger>(); });
		Add("PRESET"sv, []() { return std::make_unique<PresetTrigger>(); });
	}

	std::unique_ptr<Trigger> CreateTrigger(std::string_view a_typeName)
	{
		const auto& factories = Factories();
		if (const auto it = factories.find(a_typeName); it != factories.end()) {
			return it->second();
		}

		return nullptr;
	}

	namespace
	{
		std::atomic<std::uint32_t> g_generation{ 1 };
	}

	void Changed()
	{
		++g_generation;
	}

	std::uint32_t Generation()
	{
		return g_generation.load();
	}

	const std::vector<std::string>& GetTriggerTypeNames()
	{
		return TypeNames();
	}

	std::unique_ptr<TriggerBase> CreateTriggerFromJson(const rapidjson::Value& a_value)
	{
		if (!a_value.IsObject()) {
			return nullptr;
		}
		const auto type = a_value.FindMember("type");
		if (type == a_value.MemberEnd() || !type->value.IsString()) {
			return nullptr;
		}
		std::unique_ptr<TriggerBase> trigger = CreateTrigger(type->value.GetString());
		if (trigger) {
			trigger->Parse(a_value);
		}
		return trigger;
	}

	std::string TriggerSet::NumTextImpl() const
	{
		ReadLocker locker(_lock);
		return _entries.size() == 1 ? "1 trigger" : std::format("{} triggers", _entries.size());
	}

	std::unique_ptr<TriggerSet> DuplicateTriggerSet(TriggerSet* a_triggerSet)
	{
		rapidjson::Document doc(rapidjson::kObjectType);
		const rapidjson::Value serialized = a_triggerSet->Serialize(doc.GetAllocator());
		auto out = std::make_unique<TriggerSet>();
		for (const auto& value : serialized.GetArray()) {
			if (auto trigger = CreateTriggerFromJson(value)) {
				out->Add(trigger);
			}
		}
		return out;
	}
}
