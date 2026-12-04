#pragma once

#include "API/DCMF-ResourcesAPI.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Values other plugins register for DCMF to read: stored, which they write, or gathered, which DCMF reads through them
namespace Resources
{
	using ValueType = DCMF_API::Resources::ValueType;
	using Scope = DCMF_API::Resources::Scope;
	using Refresh = DCMF_API::Resources::Refresh;
	using Result = DCMF_API::Resources::APIResult;
	using Gatherer = DCMF_API::Resources::IGatherer;

	struct Info
	{
		std::string key;
		std::string displayName;
		std::string description;
		std::string plugin;  // the plugin that registered it
		ValueType type = ValueType::Number;
		Scope scope = Scope::Actor;
		Refresh refresh = Refresh::Stored;
		float intervalSeconds = 1.f;
		bool bFeed = false;
		float defaultNumber = 0.f;
		RE::FormID defaultForm = 0;
		// DCMF's own: the engine events that make an Invalidated resource stale, and how old it may grow besides
		std::uint32_t events = 0;
		float safetySeconds = 0.f;
	};

	[[nodiscard]] std::string_view TypeName(ValueType a_type);
	[[nodiscard]] std::string_view ScopeName(Scope a_scope);
	[[nodiscard]] std::string RefreshName(const Info& a_info);

	// Any thread: a resource added, its gatherer kept; refused when the key is malformed or taken
	Result Register(Info a_info, Gatherer* a_gatherer);

	[[nodiscard]] bool Exists(std::string_view a_key);
	// Every resource registered, by key
	[[nodiscard]] std::vector<Info> List();
	// The keys of the resources of a type flagged as feeds, which channels may be driven by
	[[nodiscard]] std::vector<std::string> FeedKeys(ValueType a_type);

	// Any thread: a stored resource's value, for an actor or for every actor by its scope
	Result SetNumber(std::string_view a_key, RE::TESObjectREFR* a_subject, float a_value);
	Result SetForm(std::string_view a_key, RE::TESObjectREFR* a_subject, RE::TESForm* a_form);
	// Any thread: a gathered resource read again when next needed, for an actor or, with none, for everyone
	Result Invalidate(std::string_view a_key, RE::TESObjectREFR* a_subject);
	// Any thread: every resource naming one of the events read again when next needed, for the subject or, with none,
	// for everyone
	void InvalidateEvent(std::uint32_t a_events, RE::TESObjectREFR* a_subject);

	// Main thread: who a value may have changed for since the last call, a stored one set to a new value or a gathered
	// one made stale; the world when one held for every actor did
	void TakeTouched(std::vector<RE::FormID>& a_outActors, bool& a_bOutWorld);

	// What a number resource holds for a reference: gathered when due on the main thread, what was last held anywhere
	// else, its default when nothing is; none when no number resource has the key
	[[nodiscard]] std::optional<float> GetNumber(std::string_view a_key, RE::TESObjectREFR* a_refr);
	// What a form resource holds for a reference, as a number resource's; nullptr when no form resource has the key
	[[nodiscard]] RE::TESForm* GetForm(std::string_view a_key, RE::TESObjectREFR* a_refr);

	// What a form, form set or text set resource holds for a reference, sorted: form ids, or text keys; false when no
	// such resource has the key
	bool GetSet(std::string_view a_key, RE::TESObjectREFR* a_refr, std::vector<std::uint64_t>& a_out);
	// A text as a text set holds it: lowercased and hashed, so a row's text and a gathered one meet
	[[nodiscard]] std::uint64_t TextKey(std::string_view a_text);
	// Every gathered value dropped, as when another game is loaded over this one
	void InvalidateAll();

	// Any thread: a listener told as actors are tracked and untracked
	void AddActorListener(DCMF_API::Resources::IActorListener* a_listener);
	// Main thread: an actor DCMF began tracking, the listeners told
	void OnTracked(RE::TESObjectREFR* a_actor);
	// Main thread: an actor DCMF stopped tracking, every value held for it dropped, stored ones too, the listeners told
	void OnUntracked(RE::FormID a_actor);

	// Any thread: a texture provider kept under its name, with the plugin that registered it; refused when the name is empty or taken
	Result RegisterTextureProvider(std::string a_name, DCMF_API::Resources::ITextureProvider* a_provider, std::string a_plugin);
	// Every texture provider's name and the plugin that registered it
	[[nodiscard]] std::vector<std::pair<std::string, std::string>> TextureProviders();

	// A plugin that asked for one of DCMF's interfaces: its name, version and the interfaces it asked for
	struct PluginInfo
	{
		std::string name;
		REL::Version version;
		std::vector<std::string> interfaces;
	};
	// Any thread: a plugin asked for an interface
	void NotePlugin(std::string_view a_name, REL::Version a_version, std::string_view a_interface);
	// Every plugin that asked, in the order they first did
	[[nodiscard]] std::vector<PluginInfo> Plugins();

	// A plugin's setting as DCMF keeps it, its value as saved in DCMF.ini
	struct Setting
	{
		std::string plugin;
		std::string key;
		std::string section;
		std::string label;
		std::string description;
		std::string format;
		DCMF_API::Resources::SettingType type = DCMF_API::Resources::SettingType::Number;
		float value = 0.f;
		float defaultValue = 0.f;
		float min = 0.f;
		float max = 1.f;
		float step = 0.f;
		bool bLogarithmic = false;
		bool bSameLine = false;
		std::vector<std::pair<std::string, std::vector<float>>> visibleIf;  // shown only while each setting has one of its values; empty for always
		std::vector<std::string> choices;
	};
	// A plugin's section as registered
	struct Section
	{
		std::string plugin;
		std::string path;
		std::string label;
		std::string description;
		bool bClosed = false;
	};
	// Any thread: a plugin's section kept; refused for an empty or taken path
	Result RegisterSection(std::string_view a_plugin, const DCMF_API::Resources::SectionInfo& a_info);
	// A plugin's sections, in the order registered
	[[nodiscard]] std::vector<Section> PluginSections(std::string_view a_plugin);
	// Any thread: a plugin's setting kept, its saved value read, and the listener told it; refused for a bad or taken key
	Result RegisterSetting(std::string_view a_plugin, const DCMF_API::Resources::SettingInfo& a_info, DCMF_API::Resources::ISettingsListener* a_listener);
	// Any thread: a setting's value kept, saved and told its plugin, from the plugin or the menu
	Result SetSetting(std::string_view a_plugin, std::string_view a_key, float a_value);
	// An Action setting pressed
	void PressSetting(std::string_view a_plugin, std::string_view a_key);
	// A List setting's rows for an actor, from its plugin
	[[nodiscard]] std::vector<DCMF_API::Resources::SettingRow> SettingRows(std::string_view a_plugin, std::string_view a_key, RE::Actor* a_actor);
	// A List setting's row pressed
	void PressRow(std::string_view a_plugin, std::string_view a_key, std::uint64_t a_id);
	// Every setting of a plugin back to its default
	void ResetSettings(std::string_view a_plugin);
	// A plugin's settings, in the order registered
	[[nodiscard]] std::vector<Setting> PluginSettings(std::string_view a_plugin);
	// Any thread: a provider's textures asked again, for an actor or, with none, for everyone
	Result InvalidateTexture(std::string_view a_name, RE::TESObjectREFR* a_actor);
	// The provider a texture path names, "provider:<name>"; empty for a file
	[[nodiscard]] std::string_view ProviderOf(std::string_view a_path);
	// Main thread: a provider's texture for an actor's part; nullptr, the error saying why, when there is none
	[[nodiscard]] RE::NiPointer<RE::NiSourceTexture> ProvidedTexture(std::string_view a_name, RE::Actor* a_actor, std::string_view a_part, std::string_view a_uv, RE::BSGeometry* a_geometry, RE::NiSourceTexture* a_under, std::uint64_t a_underVersion, std::string& a_error);
	// How often a provider's textures were invalidated for an actor; a texture taken at another count is stale
	[[nodiscard]] std::uint64_t TextureGeneration(std::string_view a_name, RE::FormID a_actor);
	// Main thread: a provider told an actor started or stopped drawing its textures, and updated for one drawing them
	void ProviderUsing(std::string_view a_name, RE::FormID a_actor, bool a_bUsing);
	void ProviderUpdate(std::string_view a_name, RE::Actor* a_actor, float a_seconds);

	// Main thread, every frame: the thread gathering may run on
	void SetMainThread();

	// The DCMF script's natives: feeds a Papyrus script registers and sets
	bool RegisterPapyrus(RE::BSScript::IVirtualMachine* a_vm);
	// Main thread, at the start of each DCMF tick: what is gathered every tick is due again
	void BeginTick();
}
