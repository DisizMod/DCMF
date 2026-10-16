#include "Conditions.h"

#include <spdlog/sinks/basic_file_sink.h>

namespace
{
	void InitializeLog()
	{
		auto path = logger::log_directory();
		if (!path) {
			SKSE::stl::report_and_fail("Failed to find standard logging directory"sv);
		}
		*path /= "DCMF-OAR.log"sv;
		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
		auto log = std::make_shared<spdlog::logger>("global log"s, std::move(sink));
		log->set_level(spdlog::level::info);
		log->flush_on(spdlog::level::info);
		spdlog::set_default_logger(std::move(log));
		spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v"s);
	}

	template <typename T>
	void RegisterCondition()
	{
		using enum OAR_API::Conditions::APIResult;
		switch (OAR_API::Conditions::AddCustomCondition<T>()) {
		case OK:
			logger::info("{} registered", T::CONDITION_NAME);
			break;
		case AlreadyRegistered:
			logger::warn("{} is already registered", T::CONDITION_NAME);
			break;
		case Invalid:
			logger::error("{} is invalid", T::CONDITION_NAME);
			break;
		case Failed:
			logger::error("{} could not be registered", T::CONDITION_NAME);
			break;
		}
	}

	void MessageHandler(SKSE::MessagingInterface::Message* a_msg)
	{
		switch (a_msg->type) {
		case SKSE::MessagingInterface::kPostLoad:
			// OAR takes custom conditions once every plugin is loaded
			if (OAR_API::Conditions::GetAPI()) {
				RegisterCondition<DcmfOar::IsModifierActiveCondition>();
				RegisterCondition<DcmfOar::IsClipPlayingCondition>();
			} else {
				logger::error("Open Animation Replacer's conditions interface was not found");
			}
			break;
		case SKSE::MessagingInterface::kDataLoaded:
			DcmfOar::RequestDcmf();
			break;
		}
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	InitializeLog();
	SKSE::Init(a_skse);
	if (const auto messaging = SKSE::GetMessagingInterface(); !messaging || !messaging->RegisterListener(MessageHandler)) {
		return false;
	}
	return true;
}
