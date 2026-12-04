#include "Resources.h"

#include "Conditions.h"
#include "Settings.h"
#include "apply/PluginChannel.h"

#include <SimpleIni.h>

#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>

namespace Resources
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		// One reference's value, or the world's under form id 0
		struct Held
		{
			float number = std::numeric_limits<float>::quiet_NaN();
			RE::FormID form = 0;
			std::vector<std::uint64_t> set;  // sorted; a form set's ids, a text set's keys
			std::uint64_t tick = 0;
			Clock::time_point at{};
			bool bFresh = false;  // set or gathered, and not invalidated since
		};

		struct Resource
		{
			Info info;
			Gatherer* gatherer = nullptr;
			std::unordered_map<RE::FormID, Held> held;  // the actors DCMF tracks, and the world's under 0
		};

		std::shared_mutex g_lock;

		// Texture providers, with how often each was invalidated
		struct Provider
		{
			DCMF_API::Resources::ITextureProvider* provider = nullptr;
			std::string plugin;  // the plugin that registered it
			std::uint64_t everyone = 0;  // invalidations for every actor
			std::unordered_map<RE::FormID, std::uint64_t> actors;  // and for each actor
		};
		std::mutex g_providerLock;
		std::map<std::string, Provider, std::less<>> g_providers;
		std::mutex g_pluginLock;
		std::vector<PluginInfo> g_plugins;
		std::map<std::string, Resource, std::less<>> g_resources;
		std::atomic<std::uint64_t> g_tick{ 1 };
		std::atomic<std::thread::id> g_mainThread;

		std::mutex g_listenerLock;
		std::vector<DCMF_API::Resources::IActorListener*> g_listeners;

		// Who a value may have changed for, until the scheduler takes them
		std::mutex g_touchLock;
		std::vector<RE::FormID> g_touched;
		bool g_bWorldTouched = false;

		void Touch(std::optional<RE::FormID> a_subject)
		{
			std::scoped_lock lock(g_touchLock);
			if (!a_subject || *a_subject == 0) {
				g_bWorldTouched = true;
			} else {
				g_touched.push_back(*a_subject);
			}
		}

		std::vector<DCMF_API::Resources::IActorListener*> Listeners()
		{
			std::scoped_lock lock(g_listenerLock);
			return g_listeners;
		}

		bool ValidKey(std::string_view a_key)
		{
			return !a_key.empty() && std::ranges::all_of(a_key, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-'; });
		}

		// Whose value a read or a write is: the world's for a resource for every actor, else the reference's; none for a
		// per-actor resource asked without one
		std::optional<RE::FormID> SubjectOf(Scope a_scope, RE::TESObjectREFR* a_refr)
		{
			if (a_scope == Scope::World) {
				return RE::FormID{ 0 };
			}
			return a_refr ? std::optional<RE::FormID>(a_refr->GetFormID()) : std::nullopt;
		}

		bool Due(const Info& a_info, const Held* a_held)
		{
			if (!a_held || !a_held->bFresh) {
				return true;
			}
			switch (a_info.refresh) {
			case Refresh::EveryTick:
				return a_held->tick != g_tick.load();
			case Refresh::Interval:
				return Clock::now() - a_held->at >= std::chrono::duration<float>(a_info.intervalSeconds);
			case Refresh::Invalidated:
				return a_info.safetySeconds > 0.f && Clock::now() - a_held->at >= std::chrono::duration<float>(a_info.safetySeconds);
			default:
				return false;
			}
		}

		Result Set(std::string_view a_key, RE::TESObjectREFR* a_subject, ValueType a_type, const Held& a_value)
		{
			std::unique_lock lock(g_lock);
			const auto it = g_resources.find(a_key);
			if (it == g_resources.end()) {
				return Result::NotFound;
			}
			auto& resource = it->second;
			if (resource.info.type != a_type) {
				return Result::WrongType;
			}
			if (resource.info.refresh != Refresh::Stored) {
				return Result::WrongRefresh;
			}
			if ((resource.info.scope == Scope::Actor) != (a_subject != nullptr)) {
				return Result::WrongScope;
			}
			auto& held = resource.held[a_subject ? a_subject->GetFormID() : 0];
			const bool bChanged = !held.bFresh || std::bit_cast<std::uint32_t>(held.number) != std::bit_cast<std::uint32_t>(a_value.number) || held.form != a_value.form;
			held = a_value;
			held.bFresh = true;
			lock.unlock();
			if (bChanged) {
				Touch(a_subject ? std::optional<RE::FormID>(a_subject->GetFormID()) : std::nullopt);
			}
			return Result::OK;
		}

		// A set's members as DCMF keeps them: form ids as they are, texts by their key
		class SetSink : public DCMF_API::Resources::ISetSink
		{
		public:
			explicit SetSink(std::vector<std::uint64_t>& a_out) :
				_out(a_out) {}

			void AddForm(RE::FormID a_form) noexcept override { _out.push_back(a_form); }
			void AddText(const char* a_text) noexcept override
			{
				if (a_text) {
					_out.push_back(TextKey(a_text));
				}
			}

		private:
			std::vector<std::uint64_t>& _out;
		};

		// What a resource holds for a reference, gathered first when due and this is the main thread; none when no
		// resource of an accepted type has the key
		template <class Accept>
		std::optional<Held> Read(std::string_view a_key, Accept a_accept, RE::TESObjectREFR* a_refr, Info& a_outInfo)
		{
			Gatherer* gatherer = nullptr;
			std::optional<Held> held;
			std::optional<RE::FormID> subject;
			{
				std::shared_lock lock(g_lock);
				const auto it = g_resources.find(a_key);
				if (it == g_resources.end() || !a_accept(it->second.info.type)) {
					return std::nullopt;
				}
				const auto& resource = it->second;
				a_outInfo.type = resource.info.type;
				a_outInfo.scope = resource.info.scope;
				a_outInfo.refresh = resource.info.refresh;
				a_outInfo.intervalSeconds = resource.info.intervalSeconds;
				a_outInfo.defaultNumber = resource.info.defaultNumber;
				a_outInfo.defaultForm = resource.info.defaultForm;
				a_outInfo.safetySeconds = resource.info.safetySeconds;
				gatherer = resource.gatherer;
				subject = SubjectOf(resource.info.scope, a_refr);
				if (!subject) {
					return Held{};
				}
				if (const auto found = resource.held.find(*subject); found != resource.held.end()) {
					held = found->second;
				}
			}
			if (gatherer && a_outInfo.refresh != Refresh::Stored && std::this_thread::get_id() == g_mainThread.load() && Due(a_outInfo, held ? &*held : nullptr)) {
				// Read outside the lock: it is another plugin's code
				Held fresh{ .tick = g_tick.load(), .at = Clock::now(), .bFresh = true };
				auto* target = a_outInfo.scope == Scope::World ? nullptr : a_refr;
				switch (a_outInfo.type) {
				case ValueType::Number:
					fresh.number = gatherer->GatherNumber(target);
					break;
				case ValueType::Form:
					{
						auto* form = gatherer->GatherForm(target);
						fresh.form = form ? form->GetFormID() : 0;
						break;
					}
				default:
					{
						SetSink sink(fresh.set);
						gatherer->GatherSet(target, sink);
						std::ranges::sort(fresh.set);
						fresh.set.erase(std::ranges::unique(fresh.set).begin(), fresh.set.end());
						break;
					}
				}
				std::unique_lock lock(g_lock);
				if (const auto it = g_resources.find(a_key); it != g_resources.end()) {
					it->second.held[*subject] = fresh;
				}
				held = fresh;
			}
			return held.value_or(Held{});
		}
	}

	std::string_view TypeName(ValueType a_type)
	{
		switch (a_type) {
		case ValueType::Form:
			return "Form"sv;
		case ValueType::FormSet:
			return "Form set"sv;
		case ValueType::TextSet:
			return "Text set"sv;
		case ValueType::Number:
		default:
			return "Number"sv;
		}
	}

	std::uint64_t TextKey(std::string_view a_text)
	{
		// FNV-1a over the lowercased text
		std::uint64_t hash = 14695981039346656037ull;
		for (const char c : a_text) {
			hash ^= static_cast<std::uint8_t>(std::tolower(static_cast<unsigned char>(c)));
			hash *= 1099511628211ull;
		}
		return hash;
	}

	std::string_view ScopeName(Scope a_scope)
	{
		return a_scope == Scope::World ? "Every actor"sv : "Per actor"sv;
	}

	std::string RefreshName(const Info& a_info)
	{
		switch (a_info.refresh) {
		case Refresh::EveryTick:
			return "Every tick";
		case Refresh::Interval:
			return std::format("Every {:g} s", a_info.intervalSeconds);
		case Refresh::Invalidated:
			if (a_info.events != 0) {
				return a_info.safetySeconds > 0.f ? std::format("On events, and every {:g} s", a_info.safetySeconds) : "On events";
			}
			return a_info.safetySeconds > 0.f ? std::format("When invalidated, and every {:g} s", a_info.safetySeconds) : "When invalidated";
		case Refresh::Stored:
		default:
			return "Stored";
		}
	}

	Result Register(Info a_info, Gatherer* a_gatherer)
	{
		if (!ValidKey(a_info.key)) {
			return Result::InvalidKey;
		}
		if (a_info.refresh != Refresh::Stored && !a_gatherer) {
			return Result::NoGatherer;
		}
		std::unique_lock lock(g_lock);
		if (g_resources.contains(a_info.key)) {
			return Result::InvalidKey;
		}
		auto key = a_info.key;
		g_resources.emplace(std::move(key), Resource{ std::move(a_info), a_gatherer, {} });
		return Result::OK;
	}

	bool Exists(std::string_view a_key)
	{
		std::shared_lock lock(g_lock);
		return g_resources.contains(a_key);
	}

	std::vector<Info> List()
	{
		std::shared_lock lock(g_lock);
		std::vector<Info> out;
		out.reserve(g_resources.size());
		for (const auto& [key, resource] : g_resources) {
			out.push_back(resource.info);
		}
		return out;
	}

	std::vector<std::string> FeedKeys(ValueType a_type)
	{
		std::shared_lock lock(g_lock);
		std::vector<std::string> out;
		for (const auto& [key, resource] : g_resources) {
			if (resource.info.bFeed && resource.info.type == a_type) {
				out.push_back(key);
			}
		}
		return out;
	}

	Result SetNumber(std::string_view a_key, RE::TESObjectREFR* a_subject, float a_value)
	{
		return Set(a_key, a_subject, ValueType::Number, Held{ .number = a_value });
	}

	Result SetForm(std::string_view a_key, RE::TESObjectREFR* a_subject, RE::TESForm* a_form)
	{
		return Set(a_key, a_subject, ValueType::Form, Held{ .form = a_form ? a_form->GetFormID() : 0 });
	}

	Result Invalidate(std::string_view a_key, RE::TESObjectREFR* a_subject)
	{
		std::unique_lock lock(g_lock);
		const auto it = g_resources.find(a_key);
		if (it == g_resources.end()) {
			return Result::NotFound;
		}
		auto& resource = it->second;
		if (resource.info.refresh == Refresh::Stored) {
			return Result::WrongRefresh;
		}
		const bool bEveryone = !a_subject || resource.info.scope == Scope::World;
		if (bEveryone) {
			for (auto& [id, held] : resource.held) {
				held.bFresh = false;
			}
		} else if (const auto found = resource.held.find(a_subject->GetFormID()); found != resource.held.end()) {
			found->second.bFresh = false;
		}
		lock.unlock();
		Touch(bEveryone ? std::nullopt : std::optional<RE::FormID>(a_subject->GetFormID()));
		return Result::OK;
	}

	void InvalidateEvent(std::uint32_t a_events, RE::TESObjectREFR* a_subject)
	{
		bool bAny = false;
		bool bEveryone = !a_subject;
		{
			std::unique_lock lock(g_lock);
			for (auto& [key, resource] : g_resources) {
				if ((resource.info.events & a_events) == 0) {
					continue;
				}
				bAny = true;
				if (!a_subject || resource.info.scope == Scope::World) {
					bEveryone = true;
					for (auto& [id, held] : resource.held) {
						held.bFresh = false;
					}
				} else if (const auto found = resource.held.find(a_subject->GetFormID()); found != resource.held.end()) {
					found->second.bFresh = false;
				}
			}
		}
		if (bAny) {
			Touch(bEveryone ? std::nullopt : std::optional<RE::FormID>(a_subject->GetFormID()));
		}
	}

	void TakeTouched(std::vector<RE::FormID>& a_outActors, bool& a_bOutWorld)
	{
		std::scoped_lock lock(g_touchLock);
		a_outActors.swap(g_touched);
		g_touched.clear();
		a_bOutWorld = g_bWorldTouched;
		g_bWorldTouched = false;
	}

	std::optional<float> GetNumber(std::string_view a_key, RE::TESObjectREFR* a_refr)
	{
		Info info;
		const auto held = Read(a_key, [](ValueType a_type) { return a_type == ValueType::Number; }, a_refr, info);
		if (!held) {
			return std::nullopt;
		}
		return held->bFresh && !std::isnan(held->number) ? held->number : info.defaultNumber;
	}

	RE::TESForm* GetForm(std::string_view a_key, RE::TESObjectREFR* a_refr)
	{
		Info info;
		const auto held = Read(a_key, [](ValueType a_type) { return a_type == ValueType::Form; }, a_refr, info);
		if (!held) {
			return nullptr;
		}
		const auto id = held->bFresh ? held->form : info.defaultForm;
		return id ? RE::TESForm::LookupByID(id) : nullptr;
	}

	bool GetSet(std::string_view a_key, RE::TESObjectREFR* a_refr, std::vector<std::uint64_t>& a_out)
	{
		a_out.clear();
		Info info;
		const auto held = Read(a_key, [](ValueType a_type) { return a_type != ValueType::Number; }, a_refr, info);
		if (!held) {
			return false;
		}
		if (info.type == ValueType::Form) {
			const auto id = held->bFresh ? held->form : info.defaultForm;
			if (id) {
				a_out.push_back(id);
			}
		} else if (held->bFresh) {
			a_out = held->set;
		}
		return true;
	}

	void InvalidateAll()
	{
		std::unique_lock lock(g_lock);
		for (auto& [key, resource] : g_resources) {
			if (resource.info.refresh != Refresh::Stored) {
				resource.held.clear();
			}
		}
		lock.unlock();
		Touch(std::nullopt);
	}

	void AddActorListener(DCMF_API::Resources::IActorListener* a_listener)
	{
		std::scoped_lock lock(g_listenerLock);
		g_listeners.push_back(a_listener);
	}

	void OnTracked(RE::TESObjectREFR* a_actor)
	{
		for (auto* listener : Listeners()) {
			listener->OnActorTracked(a_actor);
		}
	}

	void OnUntracked(RE::FormID a_actor)
	{
		{
			std::unique_lock lock(g_lock);
			for (auto& [key, resource] : g_resources) {
				resource.held.erase(a_actor);
			}
		}
		{
			std::scoped_lock lock(g_providerLock);
			for (auto& [name, provider] : g_providers) {
				provider.actors.erase(a_actor);
			}
		}
		for (auto* listener : Listeners()) {
			listener->OnActorUntracked(a_actor);
		}
	}

	Result RegisterTextureProvider(std::string a_name, DCMF_API::Resources::ITextureProvider* a_provider, std::string a_plugin)
	{
		std::scoped_lock lock(g_providerLock);
		if (a_name.empty() || !a_provider || g_providers.contains(a_name)) {
			return Result::InvalidName;
		}
		g_providers.emplace(std::move(a_name), Provider{ .provider = a_provider, .plugin = std::move(a_plugin) });
		return Result::OK;
	}

	std::vector<std::pair<std::string, std::string>> TextureProviders()
	{
		std::scoped_lock lock(g_providerLock);
		std::vector<std::pair<std::string, std::string>> out;
		for (const auto& [name, provider] : g_providers) {
			out.emplace_back(name, provider.plugin);
		}
		return out;
	}

	void NotePlugin(std::string_view a_name, REL::Version a_version, std::string_view a_interface)
	{
		std::scoped_lock lock(g_pluginLock);
		auto it = std::ranges::find(g_plugins, a_name, &PluginInfo::name);
		if (it == g_plugins.end()) {
			it = g_plugins.insert(g_plugins.end(), PluginInfo{ .name = std::string(a_name), .version = a_version });
		}
		if (!std::ranges::contains(it->interfaces, a_interface)) {
			it->interfaces.emplace_back(a_interface);
		}
	}

	std::vector<PluginInfo> Plugins()
	{
		std::scoped_lock lock(g_pluginLock);
		return g_plugins;
	}

	namespace
	{
		struct KeptSetting
		{
			Setting setting;
			DCMF_API::Resources::ISettingsListener* listener = nullptr;
		};
		std::mutex g_settingLock;
		std::vector<KeptSetting> g_settings;
		std::vector<Section> g_sections;

		// Each plugin's values in DCMF/Plugins/<name>.ini
		constexpr auto kSection = "Settings";
		std::unordered_set<std::string> g_movedPlugins;  // whose DCMF.ini section was looked for, under g_settingLock

		std::string PathOf(std::string_view a_plugin)
		{
			return std::format("Data/SKSE/Plugins/DCMF/Plugins/{}.ini", a_plugin);
		}

		bool SaveIni(CSimpleIniA& a_ini, const std::string& a_path)
		{
			std::error_code ec;
			std::filesystem::create_directories(std::filesystem::path(a_path).parent_path(), ec);
			if (a_ini.SaveFile(a_path.c_str()) < 0) {
				logger::error("settings: {} could not be written", a_path);
				return false;
			}
			return true;
		}

		// A plugin's values from before, in DCMF.ini under "Plugin: <name>", moved to its own file once
		void MoveOldSection(std::string_view a_plugin)
		{
			{
				std::scoped_lock lock(g_settingLock);
				if (!g_movedPlugins.emplace(a_plugin).second) {
					return;
				}
			}
			CSimpleIniA old;
			old.SetUnicode();
			if (old.LoadFile(Settings::iniPath.data()) < 0) {
				return;
			}
			const auto section = std::format("Plugin: {}", a_plugin);
			CSimpleIniA::TNamesDepend keys;
			if (!old.GetAllKeys(section.c_str(), keys) || keys.empty()) {
				return;
			}
			const auto path = PathOf(a_plugin);
			CSimpleIniA ini;
			ini.SetUnicode();
			ini.LoadFile(path.c_str());
			for (const auto& key : keys) {
				if (!ini.GetValue(kSection, key.pItem)) {
					ini.SetValue(kSection, key.pItem, old.GetValue(section.c_str(), key.pItem));
				}
			}
			if (!SaveIni(ini, path)) {
				return;
			}
			old.Delete(section.c_str(), nullptr);
			old.SaveFile(Settings::iniPath.data());
			logger::info("settings: {}'s {} values moved from DCMF.ini to {}", a_plugin, keys.size(), path);
		}

		void SaveSetting(const Setting& a_setting)
		{
			const auto path = PathOf(a_setting.plugin);
			CSimpleIniA ini;
			ini.SetUnicode();
			ini.LoadFile(path.c_str());
			ini.SetDoubleValue(kSection, a_setting.key.c_str(), a_setting.value);
			SaveIni(ini, path);
		}

		float Clamped(const Setting& a_setting, float a_value)
		{
			using T = DCMF_API::Resources::SettingType;
			switch (a_setting.type) {
			case T::Bool:
				return a_value != 0.f ? 1.f : 0.f;
			case T::Number:
				return std::clamp(a_setting.step > 0.f ? a_setting.min + std::round((a_value - a_setting.min) / a_setting.step) * a_setting.step : a_value, a_setting.min, a_setting.max);
			case T::Integer:
				return std::clamp(std::round(a_setting.step >= 1.f ? a_setting.min + std::round((a_value - a_setting.min) / a_setting.step) * a_setting.step : a_value), a_setting.min, a_setting.max);
			case T::Choice:
				return std::clamp(std::round(a_value), 0.f, static_cast<float>((std::max)(a_setting.choices.size(), std::size_t{ 1 }) - 1));
			default:
				return 0.f;
			}
		}
	}

	Result RegisterSetting(std::string_view a_plugin, const DCMF_API::Resources::SettingInfo& a_info, DCMF_API::Resources::ISettingsListener* a_listener)
	{
		const auto text = [](const char* a_text) { return a_text ? std::string(a_text) : std::string{}; };
		Setting setting{ .plugin = std::string(a_plugin), .key = text(a_info.key), .section = text(a_info.section), .label = text(a_info.label), .description = text(a_info.description),
			.format = a_info.format ? a_info.format : "%.2f", .type = a_info.type, .defaultValue = a_info.defaultValue, .min = a_info.min, .max = a_info.max,
			.step = (std::max)(a_info.step, 0.f), .bLogarithmic = a_info.bLogarithmic, .bSameLine = a_info.bSameLine };
		// "key=1,2;other=1": each condition its key, then its values
		const std::string_view conditions = a_info.visibleIf ? a_info.visibleIf : "";
		for (std::string_view left = conditions; !left.empty();) {
			const auto semicolon = left.find(';');
			const auto condition = left.substr(0, semicolon);
			left = semicolon == std::string_view::npos ? std::string_view{} : left.substr(semicolon + 1);
			const auto equals = condition.find('=');
			auto& [key, values] = setting.visibleIf.emplace_back(std::string(condition.substr(0, equals)), std::vector<float>{});
			for (std::string_view rest = equals == std::string_view::npos ? std::string_view{} : condition.substr(equals + 1); !rest.empty();) {
				const auto comma = rest.find(',');
				const auto value = rest.substr(0, comma);
				float number = 0.f;
				if (std::from_chars(value.data(), value.data() + value.size(), number).ec != std::errc{}) {
					values.clear();
					break;
				}
				values.push_back(number);
				rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
			}
			if (key.empty() || values.empty()) {
				logger::warn("settings: {}'s '{}' has a malformed visibleIf '{}'; it is always shown", a_plugin, setting.key, conditions);
				setting.visibleIf.clear();
				break;
			}
		}
		for (std::uint32_t i = 0; a_info.choices && i < a_info.choiceCount; ++i) {
			setting.choices.push_back(text(a_info.choices[i]));
		}
		if (setting.label.empty()) {
			setting.label = setting.key;
		}
		setting.defaultValue = Clamped(setting, setting.defaultValue);
		MoveOldSection(a_plugin);
		{
			CSimpleIniA ini;
			ini.SetUnicode();
			ini.LoadFile(PathOf(a_plugin).c_str());
			setting.value = Clamped(setting, static_cast<float>(ini.GetDoubleValue(kSection, setting.key.c_str(), setting.defaultValue)));
		}
		{
			std::scoped_lock lock(g_settingLock);
			if (!ValidKey(setting.key) || std::ranges::any_of(g_settings, [&](const KeptSetting& a_kept) { return a_kept.setting.plugin == a_plugin && a_kept.setting.key == setting.key; })) {
				return Result::InvalidKey;
			}
			g_settings.push_back({ setting, a_listener });
		}
		if (a_listener && setting.type != DCMF_API::Resources::SettingType::Action && setting.type != DCMF_API::Resources::SettingType::List) {
			a_listener->OnSettingChanged(setting.key.c_str(), setting.value);
		}
		return Result::OK;
	}

	Result SetSetting(std::string_view a_plugin, std::string_view a_key, float a_value)
	{
		Setting changed;
		DCMF_API::Resources::ISettingsListener* listener = nullptr;
		{
			std::scoped_lock lock(g_settingLock);
			const auto it = std::ranges::find_if(g_settings, [&](const KeptSetting& a_kept) { return a_kept.setting.plugin == a_plugin && a_kept.setting.key == a_key; });
			if (it == g_settings.end() || it->setting.type == DCMF_API::Resources::SettingType::Action || it->setting.type == DCMF_API::Resources::SettingType::List) {
				return Result::NotFound;
			}
			it->setting.value = Clamped(it->setting, a_value);
			changed = it->setting;
			listener = it->listener;
		}
		SaveSetting(changed);
		if (listener) {
			listener->OnSettingChanged(changed.key.c_str(), changed.value);
		}
		return Result::OK;
	}

	void PressSetting(std::string_view a_plugin, std::string_view a_key)
	{
		DCMF_API::Resources::ISettingsListener* listener = nullptr;
		std::string key;
		{
			std::scoped_lock lock(g_settingLock);
			const auto it = std::ranges::find_if(g_settings, [&](const KeptSetting& a_kept) { return a_kept.setting.plugin == a_plugin && a_kept.setting.key == a_key; });
			if (it == g_settings.end()) {
				return;
			}
			listener = it->listener;
			key = it->setting.key;
		}
		if (listener) {
			listener->OnAction(key.c_str());
		}
	}

	std::vector<DCMF_API::Resources::SettingRow> SettingRows(std::string_view a_plugin, std::string_view a_key, RE::Actor* a_actor)
	{
		constexpr std::uint32_t kMaxRows = 64;
		DCMF_API::Resources::ISettingsListener* listener = nullptr;
		std::string key;
		{
			std::scoped_lock lock(g_settingLock);
			const auto it = std::ranges::find_if(g_settings, [&](const KeptSetting& a_kept) { return a_kept.setting.plugin == a_plugin && a_kept.setting.key == a_key; });
			if (it == g_settings.end() || it->setting.type != DCMF_API::Resources::SettingType::List) {
				return {};
			}
			listener = it->listener;
			key = it->setting.key;
		}
		std::vector<DCMF_API::Resources::SettingRow> rows(kMaxRows);
		const auto count = listener && a_actor ? listener->GetRows(key.c_str(), a_actor, rows.data(), kMaxRows) : 0;
		rows.resize((std::min)(count, kMaxRows));
		for (auto& row : rows) {
			row.label[sizeof(row.label) - 1] = '\0';
		}
		return rows;
	}

	void PressRow(std::string_view a_plugin, std::string_view a_key, std::uint64_t a_id)
	{
		DCMF_API::Resources::ISettingsListener* listener = nullptr;
		std::string key;
		{
			std::scoped_lock lock(g_settingLock);
			const auto it = std::ranges::find_if(g_settings, [&](const KeptSetting& a_kept) { return a_kept.setting.plugin == a_plugin && a_kept.setting.key == a_key; });
			if (it == g_settings.end() || it->setting.type != DCMF_API::Resources::SettingType::List) {
				return;
			}
			listener = it->listener;
			key = it->setting.key;
		}
		if (listener) {
			listener->OnRowAction(key.c_str(), a_id);
		}
	}

	void ResetSettings(std::string_view a_plugin)
	{
		for (const auto& setting : PluginSettings(a_plugin)) {
			if (setting.type != DCMF_API::Resources::SettingType::Action && setting.type != DCMF_API::Resources::SettingType::List) {
				SetSetting(a_plugin, setting.key, setting.defaultValue);
			}
		}
	}

	Result RegisterSection(std::string_view a_plugin, const DCMF_API::Resources::SectionInfo& a_info)
	{
		Section section{ .plugin = std::string(a_plugin), .path = a_info.path ? a_info.path : "", .label = a_info.label ? a_info.label : "", .description = a_info.description ? a_info.description : "",
			.bClosed = a_info.bClosed };
		if (section.label.empty()) {
			section.label = section.path.substr(section.path.rfind('/') + 1);
		}
		std::scoped_lock lock(g_settingLock);
		if (section.path.empty() || std::ranges::any_of(g_sections, [&](const Section& a_kept) { return a_kept.plugin == a_plugin && a_kept.path == section.path; })) {
			return Result::InvalidKey;
		}
		g_sections.push_back(std::move(section));
		return Result::OK;
	}

	std::vector<Section> PluginSections(std::string_view a_plugin)
	{
		std::scoped_lock lock(g_settingLock);
		std::vector<Section> out;
		for (const auto& section : g_sections) {
			if (section.plugin == a_plugin) {
				out.push_back(section);
			}
		}
		return out;
	}

	std::vector<Setting> PluginSettings(std::string_view a_plugin)
	{
		std::scoped_lock lock(g_settingLock);
		std::vector<Setting> out;
		for (const auto& kept : g_settings) {
			if (kept.setting.plugin == a_plugin) {
				out.push_back(kept.setting);
			}
		}
		return out;
	}

	Result InvalidateTexture(std::string_view a_name, RE::TESObjectREFR* a_actor)
	{
		std::scoped_lock lock(g_providerLock);
		const auto it = g_providers.find(a_name);
		if (it == g_providers.end()) {
			return Result::NotFound;
		}
		++(a_actor ? it->second.actors[a_actor->GetFormID()] : it->second.everyone);
		return Result::OK;
	}

	std::string_view ProviderOf(std::string_view a_path)
	{
		constexpr auto kPrefix = "provider:"sv;
		return a_path.size() > kPrefix.size() && _strnicmp(a_path.data(), kPrefix.data(), kPrefix.size()) == 0 ? a_path.substr(kPrefix.size()) : std::string_view{};
	}

	RE::NiPointer<RE::NiSourceTexture> ProvidedTexture(std::string_view a_name, RE::Actor* a_actor, std::string_view a_part, std::string_view a_uv, RE::BSGeometry* a_geometry, RE::NiSourceTexture* a_under, std::uint64_t a_underVersion, std::string& a_error)
	{
		DCMF_API::Resources::ITextureProvider* provider = nullptr;
		{
			std::scoped_lock lock(g_providerLock);
			const auto it = g_providers.find(a_name);
			provider = it != g_providers.end() ? it->second.provider : nullptr;
		}
		if (!provider) {
			a_error = std::format("no texture provider '{}' is registered", a_name);
			return nullptr;
		}
		RE::NiPointer<RE::NiSourceTexture> texture{ provider->GetTexture(a_actor, std::string(a_part).c_str(), std::string(a_uv).c_str(), a_geometry, a_under, a_underVersion) };
		if (!texture) {
			a_error = std::format("texture provider '{}' has no texture for it yet", a_name);
		}
		return texture;
	}

	namespace
	{
		DCMF_API::Resources::ITextureProvider* ProviderNamed(std::string_view a_name)
		{
			std::scoped_lock lock(g_providerLock);
			const auto it = g_providers.find(a_name);
			return it != g_providers.end() ? it->second.provider : nullptr;
		}
	}

	void ProviderUsing(std::string_view a_name, RE::FormID a_actor, bool a_bUsing)
	{
		if (auto* provider = ProviderNamed(a_name)) {
			provider->OnActorUsing(a_actor, a_bUsing);
		}
	}

	void ProviderUpdate(std::string_view a_name, RE::Actor* a_actor, float a_seconds)
	{
		if (auto* provider = ProviderNamed(a_name)) {
			provider->Update(a_actor, a_seconds);
		}
	}

	std::uint64_t TextureGeneration(std::string_view a_name, RE::FormID a_actor)
	{
		std::scoped_lock lock(g_providerLock);
		const auto it = g_providers.find(a_name);
		if (it == g_providers.end()) {
			return 0;
		}
		const auto actor = it->second.actors.find(a_actor);
		return it->second.everyone + (actor != it->second.actors.end() ? actor->second : 0);
	}

	void SetMainThread()
	{
		g_mainThread = std::this_thread::get_id();
	}

	void BeginTick()
	{
		++g_tick;
	}
}

namespace
{
	// One per plugin, so a resource knows who registered it
	class ResourcesInterface : public DCMF_API::Resources::IResourcesInterface2
	{
	public:
		explicit ResourcesInterface(std::string a_plugin) :
			_plugin(std::move(a_plugin)) {}

		DCMF_API::Resources::APIResult RegisterResource(const DCMF_API::Resources::ResourceInfo& a_info, DCMF_API::Resources::IGatherer* a_gatherer) noexcept override
		{
			const auto text = [](const char* a_text) { return a_text ? std::string(a_text) : std::string{}; };
			Resources::Info info{ .key = text(a_info.key), .displayName = text(a_info.displayName), .description = text(a_info.description), .plugin = _plugin, .type = a_info.type, .scope = a_info.scope,
				.refresh = a_info.refresh, .intervalSeconds = (std::max)(a_info.intervalSeconds, 0.f), .bFeed = a_info.bFeed, .defaultNumber = a_info.defaultNumber, .defaultForm = a_info.defaultForm };
			const auto key = info.key;
			const auto result = Resources::Register(std::move(info), a_gatherer);
			if (result == DCMF_API::Resources::APIResult::OK) {
				logger::info("resources: {} registered '{}'", _plugin, key);
			} else {
				logger::warn("resources: {} could not register '{}' ({})", _plugin, key, static_cast<std::uint8_t>(result));
			}
			return result;
		}

		DCMF_API::Resources::APIResult SetNumber(const char* a_key, RE::TESObjectREFR* a_subject, float a_value) noexcept override
		{
			return a_key ? Resources::SetNumber(a_key, a_subject, a_value) : DCMF_API::Resources::APIResult::NotFound;
		}

		DCMF_API::Resources::APIResult SetForm(const char* a_key, RE::TESObjectREFR* a_subject, RE::TESForm* a_form) noexcept override
		{
			return a_key ? Resources::SetForm(a_key, a_subject, a_form) : DCMF_API::Resources::APIResult::NotFound;
		}

		DCMF_API::Resources::APIResult Invalidate(const char* a_key, RE::TESObjectREFR* a_subject) noexcept override
		{
			return a_key ? Resources::Invalidate(a_key, a_subject) : DCMF_API::Resources::APIResult::NotFound;
		}

		DCMF_API::Resources::APIResult RegisterCondition(const DCMF_API::Resources::ConditionInfo& a_info) noexcept override
		{
			const auto text = [](const char* a_text) { return a_text ? std::string(a_text) : std::string{}; };
			if (!Resources::Exists(text(a_info.resource))) {
				logger::warn("resources: {} declared condition '{}' on '{}', which is not registered", _plugin, text(a_info.name), text(a_info.resource));
				return DCMF_API::Resources::APIResult::NotFound;
			}
			Conditions::ResourceCondition::Definition definition{ .name = text(a_info.name), .description = text(a_info.description), .resource = text(a_info.resource),
				.operandName = text(a_info.operandName), .plugin = _plugin, .test = a_info.test, .formType = a_info.formType };
			const auto name = definition.name;
			if (!Conditions::AddResourceCondition(std::move(definition))) {
				logger::warn("resources: {} could not add condition '{}': no name, or a condition has it", _plugin, name);
				return DCMF_API::Resources::APIResult::InvalidName;
			}
			logger::info("resources: {} added condition '{}'", _plugin, name);
			return DCMF_API::Resources::APIResult::OK;
		}

		DCMF_API::Resources::APIResult AddActorListener(DCMF_API::Resources::IActorListener* a_listener) noexcept override
		{
			if (a_listener) {
				Resources::AddActorListener(a_listener);
				logger::info("resources: {} listens for tracked actors", _plugin);
			}
			return DCMF_API::Resources::APIResult::OK;
		}

		DCMF_API::Resources::APIResult RegisterTextureProvider(const char* a_name, DCMF_API::Resources::ITextureProvider* a_provider) noexcept override
		{
			const std::string name = a_name ? a_name : "";
			const auto result = Resources::RegisterTextureProvider(name, a_provider, _plugin);
			if (result == DCMF_API::Resources::APIResult::OK) {
				logger::info("resources: {} registered texture provider '{}'", _plugin, name);
			} else {
				logger::warn("resources: {} could not register texture provider '{}': no name, no provider, or the name is taken", _plugin, name);
			}
			return result;
		}

		DCMF_API::Resources::APIResult InvalidateTexture(const char* a_name, RE::TESObjectREFR* a_actor) noexcept override
		{
			return a_name ? Resources::InvalidateTexture(a_name, a_actor) : DCMF_API::Resources::APIResult::NotFound;
		}

		DCMF_API::Resources::APIResult RegisterSection(const DCMF_API::Resources::SectionInfo& a_info) noexcept override
		{
			const auto result = Resources::RegisterSection(_plugin, a_info);
			if (result != DCMF_API::Resources::APIResult::OK) {
				logger::warn("resources: {} could not register section '{}': no path, or one it has already", _plugin, a_info.path ? a_info.path : "");
			}
			return result;
		}

		DCMF_API::Resources::APIResult RegisterSetting(const DCMF_API::Resources::SettingInfo& a_info, DCMF_API::Resources::ISettingsListener* a_listener) noexcept override
		{
			const auto result = Resources::RegisterSetting(_plugin, a_info, a_listener);
			if (result != DCMF_API::Resources::APIResult::OK) {
				logger::warn("resources: {} could not register setting '{}': no key, a malformed one, or one it has already", _plugin, a_info.key ? a_info.key : "");
			}
			return result;
		}

		DCMF_API::Resources::APIResult SetSetting(const char* a_key, float a_value) noexcept override
		{
			return a_key ? Resources::SetSetting(_plugin, a_key, a_value) : DCMF_API::Resources::APIResult::NotFound;
		}

		DCMF_API::Resources::APIResult RegisterChannel(const DCMF_API::Resources::ChannelInfo& a_info, DCMF_API::Resources::IChannelListener* a_listener) noexcept override
		{
			const auto result = Apply::PluginChannel::Register(_plugin, a_info, a_listener);
			if (result != DCMF_API::Resources::APIResult::OK) {
				logger::warn("resources: {} could not register channel '{}': no key, a malformed one, or one it has already", _plugin, a_info.key ? a_info.key : "");
			}
			return result;
		}

		DCMF_API::Resources::APIResult GetChannelNumber(RE::Actor* a_actor, const char* a_key, float& a_out) noexcept override
		{
			return Apply::PluginChannel::Number(_plugin, a_actor, a_key, a_out);
		}

		DCMF_API::Resources::APIResult GetChannelColour(RE::Actor* a_actor, const char* a_key, float* a_rgb) noexcept override
		{
			return Apply::PluginChannel::Colour(_plugin, a_actor, a_key, a_rgb);
		}

		DCMF_API::Resources::APIResult GetChannelChoice(RE::Actor* a_actor, const char* a_key, char* a_out, std::uint32_t a_size) noexcept override
		{
			return Apply::PluginChannel::Choice(_plugin, a_actor, a_key, a_out, a_size);
		}

	private:
		std::string _plugin;
	};
}

namespace
{
	// A script's feeds: the last value set for each actor kept here too, and set again when DCMF tracks the actor anew,
	// since a script cannot listen for that
	struct PapyrusValue
	{
		bool bForm = false;
		float number = 0.f;
		RE::FormID form = 0;
	};
	std::mutex g_papyrusLock;
	std::map<std::string, Resources::ValueType, std::less<>> g_papyrusFeeds;
	std::map<std::pair<std::string, RE::FormID>, PapyrusValue> g_papyrusValues;

	class PapyrusListener : public DCMF_API::Resources::IActorListener
	{
	public:
		void OnActorTracked(RE::TESObjectREFR* a_actor) noexcept override
		{
			std::vector<std::pair<std::string, PapyrusValue>> values;
			{
				std::scoped_lock guard(g_papyrusLock);
				for (const auto& [key, value] : g_papyrusValues) {
					if (key.second == a_actor->GetFormID()) {
						values.emplace_back(key.first, value);
					}
				}
			}
			for (const auto& [key, value] : values) {
				(void)(value.bForm ? Resources::SetForm(key, a_actor, RE::TESForm::LookupByID(value.form)) : Resources::SetNumber(key, a_actor, value.number));
			}
		}
	};
	PapyrusListener g_papyrusListener;

	bool RegisterFeed(RE::StaticFunctionTag*, RE::BSFixedString a_key, bool a_bForm, bool a_bPerActor, RE::BSFixedString a_displayName, RE::BSFixedString a_description)
	{
		const std::string key = a_key.c_str() ? a_key.c_str() : "";
		const auto type = a_bForm ? Resources::ValueType::Form : Resources::ValueType::Number;
		std::scoped_lock guard(g_papyrusLock);
		// Again each session or each load: the same feed is already there
		if (const auto it = g_papyrusFeeds.find(key); it != g_papyrusFeeds.end()) {
			return it->second == type;
		}
		Resources::Info info{ .key = key, .displayName = a_displayName.c_str() ? a_displayName.c_str() : "", .description = a_description.c_str() ? a_description.c_str() : "", .plugin = "Papyrus",
			.type = type, .scope = a_bPerActor ? Resources::Scope::Actor : Resources::Scope::World, .refresh = Resources::Refresh::Stored, .bFeed = true };
		if (const auto result = Resources::Register(std::move(info), nullptr); result != Resources::Result::OK) {
			logger::warn("resources: a script could not register the feed '{}' ({})", key, static_cast<std::uint8_t>(result));
			return false;
		}
		static const bool bListening = [] {
			Resources::AddActorListener(&g_papyrusListener);
			return true;
		}();
		g_papyrusFeeds.emplace(key, type);
		logger::info("resources: a script registered the feed '{}'", key);
		return true;
	}

	template <class Set>
	bool SetFeed(const std::string& a_key, RE::Actor* a_actor, PapyrusValue a_value, Set a_set)
	{
		{
			std::scoped_lock guard(g_papyrusLock);
			const auto it = g_papyrusFeeds.find(a_key);
			if (it == g_papyrusFeeds.end() || (it->second == Resources::ValueType::Form) != a_value.bForm) {
				return false;
			}
			g_papyrusValues[{ a_key, a_actor ? a_actor->GetFormID() : 0 }] = a_value;
		}
		return a_set() == Resources::Result::OK;
	}

	bool SetFeedNumber(RE::StaticFunctionTag*, RE::BSFixedString a_key, RE::Actor* a_actor, float a_value)
	{
		const std::string key = a_key.c_str() ? a_key.c_str() : "";
		return SetFeed(key, a_actor, { .bForm = false, .number = a_value }, [&] { return Resources::SetNumber(key, a_actor, a_value); });
	}

	bool SetFeedForm(RE::StaticFunctionTag*, RE::BSFixedString a_key, RE::Actor* a_actor, RE::TESForm* a_form)
	{
		const std::string key = a_key.c_str() ? a_key.c_str() : "";
		return SetFeed(key, a_actor, { .bForm = true, .form = a_form ? a_form->GetFormID() : 0 }, [&] { return Resources::SetForm(key, a_actor, a_form); });
	}
}

bool Resources::RegisterPapyrus(RE::BSScript::IVirtualMachine* a_vm)
{
	a_vm->RegisterFunction("RegisterFeed", "DCMF", RegisterFeed);
	a_vm->RegisterFunction("SetFeedNumber", "DCMF", SetFeedNumber);
	a_vm->RegisterFunction("SetFeedForm", "DCMF", SetFeedForm);
	return true;
}

extern "C" __declspec(dllexport) DCMF_API::Resources::IResourcesInterface* RequestPluginAPI_Resources(const DCMF_API::Resources::InterfaceVersion a_interfaceVersion, const char* a_pluginName, REL::Version a_pluginVersion)
{
	if (!a_pluginName) {
		logger::warn("resources: RequestPluginAPI_Resources called with no plugin name");
		return nullptr;
	}
	logger::info("resources: RequestPluginAPI_Resources called by {} {}, interface version {}", a_pluginName, a_pluginVersion, static_cast<std::uint8_t>(a_interfaceVersion) + 1);
	if (a_interfaceVersion > DCMF_API::Resources::InterfaceVersion::Latest) {
		logger::warn("resources: RequestPluginAPI_Resources asked for an interface version this build does not have");
		return nullptr;
	}
	Resources::NotePlugin(a_pluginName, a_pluginVersion, "Resources");
	static std::mutex lock;
	static std::map<std::string, std::unique_ptr<ResourcesInterface>, std::less<>> interfaces;
	std::scoped_lock guard(lock);
	auto& one = interfaces[a_pluginName];
	if (!one) {
		one = std::make_unique<ResourcesInterface>(a_pluginName);
	}
	return one.get();
}
