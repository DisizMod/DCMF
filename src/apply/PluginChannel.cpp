#include "PluginChannel.h"

#include "ActorState.h"
#include "Entries.h"

namespace Apply
{
	namespace
	{
		using DCMF_API::Resources::APIResult;
		using DCMF_API::Resources::ChannelType;

		std::mutex g_lock;
		std::vector<PluginChannel::Info> g_channels;

		// What each actor's channels last came to, as told its plugins, by the state that holds them
		struct Told
		{
			RE::FormID actor = 0;
			std::map<std::uint32_t, std::string> values;
		};
		std::unordered_map<const ActorState::State*, Told> g_told;

		std::string EntryName(std::string_view a_plugin, std::string_view a_key)
		{
			return std::format("{}.{}", a_plugin, a_key);
		}

		bool ValidKey(std::string_view a_key)
		{
			return !a_key.empty() && std::ranges::all_of(a_key, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-'; });
		}

		const PluginChannel::Info* Find(std::string_view a_plugin, std::string_view a_key)
		{
			const auto it = std::ranges::find_if(g_channels, [&](const PluginChannel::Info& a_info) { return a_info.plugin == a_plugin && a_info.key == a_key; });
			return it != g_channels.end() ? &*it : nullptr;
		}

		const PluginChannel::Info* FindEntry(std::string_view a_entry)
		{
			const auto it = std::ranges::find_if(g_channels, [&](const PluginChannel::Info& a_info) { return _stricmp(EntryName(a_info.plugin, a_info.key).c_str(), std::string(a_entry).c_str()) == 0; });
			return it != g_channels.end() ? &*it : nullptr;
		}

		class Sink : public DCMF_API::Resources::IChoiceSink
		{
		public:
			explicit Sink(std::vector<std::pair<std::string, std::string>>& a_out) :
				_out(a_out) {}

			void AddChoice(const char* a_name, const char* a_group) noexcept override
			{
				if (a_name && *a_name) {
					_out.emplace_back(a_name, a_group ? a_group : "");
				}
			}

		private:
			std::vector<std::pair<std::string, std::string>>& _out;
		};

		// The actor's sampled values of the channel, when something drives it
		template <class T>
		APIResult Read(std::string_view a_plugin, RE::Actor* a_actor, const char* a_key, ChannelType a_type, T&& a_take)
		{
			if (!a_actor || !a_key) {
				return APIResult::NotFound;
			}
			{
				std::scoped_lock lock(g_lock);
				const auto* info = Find(a_plugin, a_key);
				if (!info) {
					return APIResult::NotFound;
				}
				if (info->type != a_type) {
					return APIResult::WrongType;
				}
			}
			const auto id = Entries::GetSingleton().Find(Kind::kPlugin, EntryName(a_plugin, a_key));
			const auto state = id.IsValid() ? ActorState::Get(a_actor->GetHandle()) : nullptr;
			const auto sampled = state ? state->sampled.With([](const auto& a_sampled) { return a_sampled; }) : nullptr;
			if (!sampled || state->bRetired.load()) {
				return APIResult::NotDriven;
			}
			return a_take(*sampled, id.GetIndex()) ? APIResult::OK : APIResult::NotDriven;
		}

		template <class T>
		const T* At(const std::vector<T>& a_samples, std::uint32_t a_index)
		{
			const auto it = std::ranges::find(a_samples, a_index, &T::index);
			return it != a_samples.end() ? &*it : nullptr;
		}
	}

	APIResult PluginChannel::Register(std::string_view a_plugin, const DCMF_API::Resources::ChannelInfo& a_info, DCMF_API::Resources::IChannelListener* a_listener)
	{
		const std::string key = a_info.key ? a_info.key : "";
		if (!ValidKey(key)) {
			return APIResult::InvalidKey;
		}
		Info info{ .plugin = std::string(a_plugin), .key = key, .label = a_info.label && *a_info.label ? a_info.label : key, .description = a_info.description ? a_info.description : "", .type = a_info.type, .listener = a_listener };
		for (std::uint32_t i = 0; a_info.choices && i < a_info.choiceCount; ++i) {
			if (a_info.choices[i] && *a_info.choices[i]) {
				info.choices.emplace_back(a_info.choices[i]);
			}
		}

		Entry entry;
		entry.name = EntryName(a_plugin, key);
		entry.display = info.label;
		entry.group = a_info.group && *a_info.group ? std::format("{}: {}", a_plugin, a_info.group) : std::string(a_plugin);
		entry.description = info.description;
		switch (a_info.type) {
		case ChannelType::Colour:
			entry.type = ValueType::kColour;
			break;
		case ChannelType::Choice:
			entry.type = ValueType::kText;
			break;
		default:
			entry.type = ValueType::kNumber;
			entry.low = (std::min)(a_info.min, a_info.max);
			entry.high = (std::max)(a_info.min, a_info.max);
			entry.neutral = entry.low - 1.f;  // no value means not driven; every real value is
			entry.start = std::clamp(a_info.defaultValue, entry.low, entry.high);
			break;
		}

		std::scoped_lock lock(g_lock);
		if (Find(a_plugin, key) || !Entries::GetSingleton().AddPluginChannel(std::move(entry)).IsValid()) {
			return APIResult::InvalidKey;
		}
		g_channels.push_back(std::move(info));
		return APIResult::OK;
	}

	std::vector<PluginChannel::Info> PluginChannel::OfPlugin(std::string_view a_plugin)
	{
		std::scoped_lock lock(g_lock);
		std::vector<Info> out;
		for (const auto& info : g_channels) {
			if (info.plugin == a_plugin) {
				out.push_back(info);
			}
		}
		return out;
	}

	std::vector<std::pair<std::string, std::string>> PluginChannel::Choices(std::string_view a_entry)
	{
		DCMF_API::Resources::IChannelListener* listener = nullptr;
		std::string key;
		std::vector<std::pair<std::string, std::string>> out;
		{
			std::scoped_lock lock(g_lock);
			const auto* info = FindEntry(a_entry);
			if (!info) {
				return out;
			}
			for (const auto& choice : info->choices) {
				out.emplace_back(choice, "");
			}
			listener = info->listener;
			key = info->key;
		}
		if (listener) {
			Sink sink(out);
			listener->ListChoices(key.c_str(), sink);
		}
		return out;
	}

	APIResult PluginChannel::Number(std::string_view a_plugin, RE::Actor* a_actor, const char* a_key, float& a_out)
	{
		return Read(a_plugin, a_actor, a_key, ChannelType::Number, [&](const ActorState::Sampled& a_sampled, std::uint32_t a_index) {
			const auto* sample = At(a_sampled.numbers[static_cast<std::size_t>(Kind::kPlugin)], a_index);
			if (sample) {
				a_out = sample->value;
			}
			return sample != nullptr;
		});
	}

	APIResult PluginChannel::Colour(std::string_view a_plugin, RE::Actor* a_actor, const char* a_key, float* a_rgb)
	{
		return Read(a_plugin, a_actor, a_key, ChannelType::Colour, [&](const ActorState::Sampled& a_sampled, std::uint32_t a_index) {
			const auto* sample = At(a_sampled.colours[static_cast<std::size_t>(Kind::kPlugin)], a_index);
			if (sample && a_rgb) {
				a_rgb[0] = sample->red;
				a_rgb[1] = sample->green;
				a_rgb[2] = sample->blue;
			}
			return sample != nullptr;
		});
	}

	APIResult PluginChannel::Choice(std::string_view a_plugin, RE::Actor* a_actor, const char* a_key, char* a_out, std::uint32_t a_size)
	{
		return Read(a_plugin, a_actor, a_key, ChannelType::Choice, [&](const ActorState::Sampled& a_sampled, std::uint32_t a_index) {
			const auto* sample = At(a_sampled.texts[static_cast<std::size_t>(Kind::kPlugin)], a_index);
			if (sample && a_out && a_size > 0) {
				const auto count = (std::min)(static_cast<std::size_t>(a_size - 1), sample->value.size());
				std::memcpy(a_out, sample->value.data(), count);
				a_out[count] = '\0';
			}
			return sample != nullptr;
		});
	}

	void PluginChannel::Apply(Pass, ActorState::State& a_state)
	{
		// What the plugin channels came to this frame, each as text to compare
		const auto sampled = a_state.sampled.With([](const auto& a_sampled) { return a_sampled; });
		const bool bRetired = a_state.bRetired.load();
		std::map<std::uint32_t, std::string> now;
		if (sampled && !bRetired) {
			constexpr auto kind = static_cast<std::size_t>(Kind::kPlugin);
			for (const auto& sample : sampled->numbers[kind]) {
				now[sample.index] = std::format("{}", sample.value);
			}
			for (const auto& sample : sampled->colours[kind]) {
				now[sample.index] = std::format("{} {} {}", sample.red, sample.green, sample.blue);
			}
			for (const auto& sample : sampled->texts[kind]) {
				now[sample.index] = sample.value;
			}
		}

		// Each channel whose value moved, came or went, told its plugin once the lock is let go
		std::vector<std::pair<DCMF_API::Resources::IChannelListener*, std::string>> tell;
		RE::FormID actor = 0;
		{
			std::scoped_lock lock(g_lock);
			const auto it = g_told.find(&a_state);
			if (it == g_told.end() && now.empty()) {
				return;
			}
			auto& told = it != g_told.end() ? it->second : g_told[&a_state];
			if (!told.actor) {
				const auto refr = a_state.handle.get();
				told.actor = refr ? refr->GetFormID() : 0;
			}
			actor = told.actor;
			std::vector<std::uint32_t> moved;
			for (const auto& [index, value] : now) {
				if (const auto was = told.values.find(index); was == told.values.end() || was->second != value) {
					moved.push_back(index);
				}
			}
			for (const auto& [index, value] : told.values) {
				if (!now.contains(index)) {
					moved.push_back(index);
				}
			}
			for (const auto index : moved) {
				const auto entry = Entries::GetSingleton().Get({ Kind::kPlugin, index });
				if (const auto* info = FindEntry(entry.name); info && info->listener) {
					tell.emplace_back(info->listener, info->key);
				}
			}
			told.values = std::move(now);
			if (bRetired || told.values.empty()) {
				g_told.erase(&a_state);
			}
		}
		if (actor) {
			for (const auto& [listener, key] : tell) {
				listener->OnChannelChanged(actor, key.c_str());
			}
		}
	}
}
