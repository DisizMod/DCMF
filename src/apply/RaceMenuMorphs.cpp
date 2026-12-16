#include "RaceMenuMorphs.h"

#include "ActorState.h"
#include "Settings.h"

namespace Apply::RaceMenuMorphs
{
	namespace
	{
		// skee's interfaces, as its IPluginInterface.h declares them, as far as this file calls
		class IPluginInterface
		{
		public:
			virtual ~IPluginInterface() = default;
			virtual std::uint32_t GetVersion() = 0;
			virtual void Revert() = 0;
		};

		class IInterfaceMap
		{
		public:
			virtual IPluginInterface* QueryInterface(const char* a_name) = 0;
			virtual bool AddInterface(const char* a_name, IPluginInterface* a_interface) = 0;
			virtual IPluginInterface* RemoveInterface(const char* a_name) = 0;
		};

		struct InterfaceExchangeMessage
		{
			static constexpr std::uint32_t kExchangeInterface = 0x9E3779B9;
			IInterfaceMap* interfaceMap = nullptr;
		};

		class IBodyMorphInterface : public IPluginInterface
		{
		public:
			class MorphKeyVisitor;
			class MorphVisitor;
			class MorphValueVisitor;

			virtual void SetMorph(RE::TESObjectREFR* a_actor, const char* a_morphName, const char* a_morphKey, float a_relative) = 0;
			virtual float GetMorph(RE::TESObjectREFR* a_actor, const char* a_morphName, const char* a_morphKey) = 0;
			virtual void ClearMorph(RE::TESObjectREFR* a_actor, const char* a_morphName, const char* a_morphKey) = 0;
			virtual float GetBodyMorphs(RE::TESObjectREFR* a_actor, const char* a_morphName) = 0;
			virtual void ClearBodyMorphNames(RE::TESObjectREFR* a_actor, const char* a_morphName) = 0;
			virtual void VisitMorphs(RE::TESObjectREFR* a_actor, MorphVisitor& a_visitor) = 0;
			virtual void VisitKeys(RE::TESObjectREFR* a_actor, const char* a_name, MorphKeyVisitor& a_visitor) = 0;
			virtual void VisitMorphValues(RE::TESObjectREFR* a_actor, MorphValueVisitor& a_visitor) = 0;
			virtual void ClearMorphs(RE::TESObjectREFR* a_actor) = 0;
			virtual void ApplyVertexDiff(RE::TESObjectREFR* a_refr, RE::NiAVObject* a_rootNode, bool a_erase) = 0;
			virtual void ApplyBodyMorphs(RE::TESObjectREFR* a_refr, bool a_deferUpdate) = 0;
			virtual void UpdateModelWeight(RE::TESObjectREFR* a_refr, bool a_immediate) = 0;
			virtual void SetCacheLimit(std::uint64_t a_limit) = 0;
			virtual bool HasMorphs(RE::TESObjectREFR* a_actor) = 0;
			virtual std::uint32_t EvaluateBodyMorphs(RE::TESObjectREFR* a_actor) = 0;
			virtual bool HasBodyMorph(RE::TESObjectREFR* a_actor, const char* a_morphName, const char* a_morphKey) = 0;
			virtual bool HasBodyMorphName(RE::TESObjectREFR* a_actor, const char* a_morphName) = 0;
			virtual bool HasBodyMorphKey(RE::TESObjectREFR* a_actor, const char* a_morphKey) = 0;
			virtual void ClearBodyMorphKeys(RE::TESObjectREFR* a_actor, const char* a_morphKey) = 0;
		};

		// OBody's keys: its body presets and markers, and its clothing refit; XPMSE and every other mod's stay
		constexpr std::array kObodyKeys{ "OBody", "OClothe" };
		constexpr std::uint32_t kLowestVersion = 4;

		// Asked of skee once, on first need; none when RaceMenu is not loaded or too old
		IBodyMorphInterface* Interface()
		{
			static bool bAsked = false;
			static IBodyMorphInterface* bodyMorph = nullptr;
			if (bAsked) {
				return bodyMorph;
			}
			bAsked = true;
			if (!GetModuleHandleW(L"skee64.dll")) {
				logger::info("racemenu morphs: RaceMenu is not loaded; nothing to clear");
				return nullptr;
			}
			InterfaceExchangeMessage exchange;
			SKSE::GetMessagingInterface()->Dispatch(InterfaceExchangeMessage::kExchangeInterface, &exchange, sizeof(exchange), "skee");
			auto* found = exchange.interfaceMap ? static_cast<IBodyMorphInterface*>(exchange.interfaceMap->QueryInterface("BodyMorph")) : nullptr;
			if (!found) {
				logger::error("racemenu morphs: skee gave no body morph interface; OBody's morphs are left as they are");
				return nullptr;
			}
			if (const auto version = found->GetVersion(); version < kLowestVersion) {
				logger::error("racemenu morphs: skee's body morph interface is version {}, {} or later is needed; OBody's morphs are left as they are", version, kLowestVersion);
				return nullptr;
			}
			bodyMorph = found;
			return bodyMorph;
		}

		void Clear(RE::TESObjectREFR* a_refr)
		{
			if (!Settings::bPatchClearObodyMorphs || !a_refr || !a_refr->As<RE::Actor>()) {
				return;
			}
			auto* bodyMorph = Interface();
			if (!bodyMorph) {
				return;
			}
			std::string cleared;
			for (const auto* key : kObodyKeys) {
				if (bodyMorph->HasBodyMorphKey(a_refr, key)) {
					bodyMorph->ClearBodyMorphKeys(a_refr, key);
					cleared += cleared.empty() ? key : std::format(", {}", key);
				}
			}
			if (cleared.empty()) {
				return;
			}
			bodyMorph->ApplyBodyMorphs(a_refr, true);
			bodyMorph->UpdateModelWeight(a_refr, false);
			logger::info("racemenu morphs: {:08X} '{}' had OBody's morphs ({}) cleared", a_refr->GetFormID(), a_refr->GetDisplayFullName(), cleared);
		}

		// A RaceMenu preset loaded on the player can bring OBody's keys back
		class RaceMenuSink : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				if (a_event && !a_event->opening && a_event->menuName == RE::RaceSexMenu::MENU_NAME) {
					SKSE::GetTaskInterface()->AddTask([] { Clear(RE::PlayerCharacter::GetSingleton()); });
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};
	}

	void WatchRaceMenu()
	{
		static RaceMenuSink sink;
		if (auto* ui = RE::UI::GetSingleton()) {
			ui->AddEventSink<RE::MenuOpenCloseEvent>(&sink);
		}
	}

	void OnTracked(RE::TESObjectREFR* a_refr)
	{
		Clear(a_refr);
	}

	void ClearTracked()
	{
		ActorState::ForEach([](ActorState::State& a_state) {
			if (const auto refr = a_state.handle.get()) {
				Clear(refr.get());
			}
		});
	}
}
