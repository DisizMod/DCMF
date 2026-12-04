#pragma once

#include "API/DCMF-ResourcesAPI.h"
#include "Applier.h"

namespace Apply
{
	// The channels plugins add: modifiers drive them as any other, and this tells each plugin what its channels came to
	// for an actor; nothing is written to the engine
	class PluginChannel : public IApplier
	{
	public:
		[[nodiscard]] Kind GetKind() const override { return Kind::kPlugin; }
		void Apply(Pass a_pass, ActorState::State& a_state) override;

		struct Info
		{
			std::string plugin;
			std::string key;
			std::string label;
			std::string description;
			DCMF_API::Resources::ChannelType type = DCMF_API::Resources::ChannelType::Number;
			std::vector<std::string> choices;  // a Choice channel's fixed names
			DCMF_API::Resources::IChannelListener* listener = nullptr;
		};

		// Any thread, before mods are read: the channel's entry added and its listener kept; refused for a bad or taken key
		static DCMF_API::Resources::APIResult Register(std::string_view a_plugin, const DCMF_API::Resources::ChannelInfo& a_info, DCMF_API::Resources::IChannelListener* a_listener);

		// A plugin's channels, in the order registered
		[[nodiscard]] static std::vector<Info> OfPlugin(std::string_view a_plugin);

		// A Choice channel's names by its entry's name, the fixed ones then its listener's, each with its group
		[[nodiscard]] static std::vector<std::pair<std::string, std::string>> Choices(std::string_view a_entry);

		// Main thread: what a plugin's channel came to for an actor
		static DCMF_API::Resources::APIResult Number(std::string_view a_plugin, RE::Actor* a_actor, const char* a_key, float& a_out);
		static DCMF_API::Resources::APIResult Colour(std::string_view a_plugin, RE::Actor* a_actor, const char* a_key, float* a_rgb);
		static DCMF_API::Resources::APIResult Choice(std::string_view a_plugin, RE::Actor* a_actor, const char* a_key, char* a_out, std::uint32_t a_size);
	};
}
