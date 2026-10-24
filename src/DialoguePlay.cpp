#include "DialoguePlay.h"

#include "BuiltinResources.h"
#include "ClipPlayer.h"
#include "Offsets.h"
#include "Resources.h"
#include "scan/Scan.h"

#include <chrono>
#include <fstream>
#include <random>

#include <rapidjson/document.h>

namespace DialoguePlay
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		struct Response
		{
			std::string text;
			std::string voice;  // relative to Data/Sound, empty when the actor's voice type has no file
		};

		struct Playing
		{
			RE::ActorHandle actor;
			std::vector<Response> responses;
			std::size_t next = 0;
			bool bSpeaking = false;      // the current one is the actor's own audio
			bool bInHead = false;        // heard flat, as a sound of its own rather than spoken: no lip sync
			RE::BSSoundHandle sound;     // the in-head one's
			bool bHeard = false;         // its audio was seen playing
			Clock::time_point began{};
			Clock::time_point until{};   // a silent one's end
			std::string subtitle;        // the current one's text, as put on screen
			RE::BSSoundHandle voice;     // the spoken one's, as SpeakSound took it
		};

		std::vector<Playing> g_playing;

		// The actors g_playing has talking, read from any thread
		std::mutex g_talkingLock;
		std::unordered_set<RE::FormID> g_talking;

		// Lines another mod plays that the engine does not count as talking: the actor and when its audio ends
		std::unordered_map<RE::FormID, std::chrono::steady_clock::time_point> g_talkingUntil;

		// Main thread, after g_playing changed: IsTalking read again for an actor that began or stopped
		void RefreshTalking()
		{
			std::unordered_set<RE::FormID> talking;
			for (const auto& playing : g_playing) {
				if (const auto actor = playing.actor.get(); actor && !playing.bInHead) {
					talking.insert(actor->GetFormID());
				}
			}
			const auto now = std::chrono::steady_clock::now();
			std::erase_if(g_talkingUntil, [&](const auto& a_entry) { return a_entry.second <= now; });
			for (const auto& [id, until] : g_talkingUntil) {
				talking.insert(id);
			}
			std::vector<RE::FormID> changed;
			{
				std::scoped_lock lock(g_talkingLock);
				for (const auto id : talking) {
					if (!g_talking.contains(id)) {
						changed.push_back(id);
					}
				}
				for (const auto id : g_talking) {
					if (!talking.contains(id)) {
						changed.push_back(id);
					}
				}
				g_talking = std::move(talking);
			}
			for (const auto id : changed) {
				Resources::InvalidateEvent(BuiltinResources::Event::kTopic, RE::TESForm::LookupByID<RE::TESObjectREFR>(id));
			}
		}

		// A silent response stays as long as its text takes to read
		std::chrono::milliseconds ReadingTime(std::string_view a_text)
		{
			return std::chrono::milliseconds((std::max)(1500, static_cast<int>(a_text.size()) * 70));
		}

		// The voice file the engine names, if it is there: loose or in an archive, as .fuz or .xwm or .wav. Fuz Ro D'oh's
		// stock silence, which it names for a line the voice type never recorded, is no file: that line is read silently
		std::string VoiceFile(std::string_view a_voice)
		{
			std::string path(a_voice);
			std::ranges::replace(path, '/', '\\');
			if (path.size() > 5 && _strnicmp(path.c_str(), "data\\", 5) == 0) {
				path.erase(0, 5);
			}
			std::string lower = path;
			std::ranges::transform(lower, lower.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
			if (lower.find("\\fuz ro doh\\") != std::string::npos) {
				return {};
			}
			const auto dot = path.find_last_of('.');
			const auto stem = dot == std::string::npos ? path : path.substr(0, dot);
			for (const auto* extension : { ".fuz", ".xwm", ".wav" }) {
				const auto candidate = stem + extension;
				RE::BSResourceNiBinaryStream stream(candidate);
				if (stream.good()) {
					// SpeakSound names it from the Sound folder
					return candidate.size() > 6 && _strnicmp(candidate.c_str(), "sound\\", 6) == 0 ? candidate.substr(6) : candidate;
				}
			}
			return {};
		}

		// The HUD's own subtitle line, shown and taken down as the response begins and ends
		void HudSubtitle(std::optional<std::string> a_text)
		{
			SKSE::GetTaskInterface()->AddUITask([text = std::move(a_text)] {
				auto* ui = RE::UI::GetSingleton();
				const auto hud = ui ? ui->GetMenu<RE::HUDMenu>() : nullptr;
				if (!hud || !hud->uiMovie) {
					return;
				}
				if (text) {
					RE::GFxValue argument(text->c_str());
					hud->uiMovie->Invoke("_root.HUDMovieBaseInstance.ShowSubtitle", nullptr, &argument, 1);
				} else {
					hud->uiMovie->Invoke("_root.HUDMovieBaseInstance.HideSubtitle", nullptr, nullptr, 0);
				}
			});
		}

		void ShowSubtitle(RE::Actor*, const std::string& a_text)
		{
			if (!a_text.empty()) {
				HudSubtitle(a_text);
			}
		}

		void HideSubtitle(RE::ActorHandle, const std::string& a_text)
		{
			if (!a_text.empty()) {
				HudSubtitle(std::nullopt);
			}
		}

		void Speak(RE::Actor* a_actor, const std::string& a_file)
		{
			auto* factory = RE::IFormFactory::GetConcreteFormFactoryByType<RE::Script>();
			auto* script = factory ? factory->Create() : nullptr;
			if (!script) {
				logger::error("dialogue: no console script to speak '{}' with", a_file);
				return;
			}
			script->SetCommand(std::format("SpeakSound \"{}\"", a_file));
			script->CompileAndRun(a_actor);
			delete script;
		}

		// The response at next begun: heard if it has a file, read silently if not
		void Begin(Playing& a_playing, RE::Actor* a_actor)
		{
			const auto& response = a_playing.responses[a_playing.next++];
			a_playing.began = Clock::now();
			a_playing.bHeard = false;
			a_playing.bSpeaking = !response.voice.empty();
			if (a_playing.bSpeaking && a_playing.bInHead) {
				// Heard flat wherever the player is, the actor's lips still
				RE::BSResource::ID file;
				file.GenerateFromPath(("Sound\\" + response.voice).c_str());
				a_playing.sound = {};
				if (auto* audio = RE::BSAudioManager::GetSingleton()) {
					audio->GetSoundHandleByFile(a_playing.sound, file, 0x1A, 128);
				}
				if (!a_playing.sound.IsValid() || !a_playing.sound.Play()) {
					logger::warn("dialogue: '{}' would not play in head; read silently", response.voice);
					a_playing.bSpeaking = false;
				}
			} else if (a_playing.bSpeaking) {
				// The voice handle SpeakSound takes, kept so the line can be cut short
				auto* process = a_actor->GetActorRuntimeData().currentProcess;
				auto* high = process ? process->high : nullptr;
				std::array<std::uint32_t, 2> before{};
				for (std::size_t i = 0; high && i < before.size(); ++i) {
					before[i] = high->soundHandles[i].soundID;
				}
				Speak(a_actor, response.voice);
				a_playing.voice = {};
				for (std::size_t i = 0; high && i < before.size(); ++i) {
					if (high->soundHandles[i].soundID != before[i] && high->soundHandles[i].IsValid()) {
						a_playing.voice = high->soundHandles[i];
					}
				}
				if (!a_playing.voice.IsValid()) {
					logger::warn("dialogue: {:08X} '{}': no voice handle seen; Replace cannot cut it short", a_actor->GetFormID(), response.voice);
				}
			}
			a_playing.until = a_playing.began + ReadingTime(response.text);
			a_playing.subtitle = response.text;
			ShowSubtitle(a_actor, response.text);
		}

		// The current response over: its audio started and stopped, or its reading time gone
		bool Done(Playing& a_playing, RE::Actor* a_actor)
		{
			const auto now = Clock::now();
			if (!a_playing.bSpeaking) {
				return now >= a_playing.until;
			}
			if (a_playing.bInHead) {
				return now >= a_playing.until && !a_playing.sound.IsPlaying();
			}
			// Heard: until the actor stops talking, never under its reading time; never heard, its reading time alone
			const bool bTalking = Actor_IsTalking(a_actor);
			a_playing.bHeard |= bTalking;
			return now >= a_playing.until && !bTalking;
		}
	}

	std::string VoiceFileOf(const RE::TESTopicInfo* a_info, const RE::BGSVoiceType* a_voice, std::uint32_t a_response)
	{
		const auto* source = a_info && a_info->dataInfo ? a_info->dataInfo : a_info;
		const auto* file = source ? source->GetFile(0) : nullptr;
		const std::string voice = a_voice ? a_voice->GetFormEditorID() : "";
		if (!file || voice.empty()) {
			return {};
		}
		// The quest's and topic's editor IDs, cut to 10 and 15 when the topic has one, the quest's whole when not
		const auto* topic = source->parentTopic;
		const auto* quest = topic ? topic->ownerQuest : nullptr;
		const std::string questID = quest ? quest->GetFormEditorID() : "";
		const std::string topicID = topic ? topic->GetFormEditorID() : "";
		const auto stem = topicID.empty() ? std::format("{}__{:08X}", questID, source->GetLocalFormID()) : std::format("{}_{}_{:08X}", questID.substr(0, 10), topicID.substr(0, 15), source->GetLocalFormID());
		for (const auto* extension : { ".fuz", ".xwm" }) {
			const auto path = std::format("Voice\\{}\\{}\\{}_{}{}", file->GetFilename(), voice, stem, a_response, extension);
			RE::BSResourceNiBinaryStream stream("Sound\\" + path);
			if (stream.good()) {
				return path;
			}
		}
		return {};
	}

	bool Recorded(const RE::BGSVoiceType* a_voice, const RE::TESTopic* a_topic)
	{
		if (!a_voice || !a_topic || !a_topic->topicInfos) {
			return false;
		}
		for (std::uint32_t i = 0; i < a_topic->numTopicInfos; ++i) {
			if (!VoiceFileOf(a_topic->topicInfos[i], a_voice, 1).empty()) {
				return true;
			}
		}
		return false;
	}

	namespace
	{
		std::mutex g_packLock;
		std::string g_savePack;  // DBVO 2's choice in the save loaded

		// Every installed pack's id, DBVO 2's and DBVO 1's as DBReV reads them
		std::vector<std::string> InstalledPacks()
		{
			std::vector<std::string> out;
			for (const auto* folder : { "SKSE/Plugins/DBVO2/voice_packs", "DragonbornVoiceOver/voice_packs" }) {
				for (const auto& path : Scan::Files::List(folder, ".json", false)) {
					rapidjson::Document json;
					json.Parse(Scan::Files::ReadText(path).c_str());
					if (json.IsObject() && json.HasMember("voice_pack_id") && json["voice_pack_id"].IsString()) {
						out.emplace_back(json["voice_pack_id"].GetString());
					}
				}
			}
			return out;
		}

		// A line as DBVO names its file: spaces, question marks and what a file name cannot hold as underscores
		std::string PackFileName(std::string_view a_text)
		{
			std::string out(a_text);
			for (auto& c : out) {
				if (c == ' ' || c == '?' || c == ':' || c == '*' || c == '"' || c == '<' || c == '>' || c == '|' || c == '/' || c == '\\') {
					c = '_';
				}
			}
			return out;
		}

		// XXH64 with seed 0, as DBVO 2 names a line's file by the hash of its text
		std::uint64_t Xxh64(std::string_view a_text)
		{
			constexpr std::uint64_t P1 = 11400714785074694791ull, P2 = 14029467366897019727ull, P3 = 1609587929392839161ull, P4 = 9650029242287828579ull, P5 = 2870177450012600261ull;
			const auto rotl = [](std::uint64_t a_x, int a_r) { return (a_x << a_r) | (a_x >> (64 - a_r)); };
			const auto round = [&](std::uint64_t a_acc, std::uint64_t a_input) { return rotl(a_acc + a_input * P2, 31) * P1; };
			const auto read64 = [&](std::size_t a_at) { std::uint64_t v; std::memcpy(&v, a_text.data() + a_at, 8); return v; };
			const auto read32 = [&](std::size_t a_at) { std::uint32_t v; std::memcpy(&v, a_text.data() + a_at, 4); return v; };
			const std::size_t length = a_text.size();
			std::size_t at = 0;
			std::uint64_t hash;
			if (length >= 32) {
				std::uint64_t v1 = P1 + P2, v2 = P2, v3 = 0, v4 = 0 - P1;
				for (; at + 32 <= length; at += 32) {
					v1 = round(v1, read64(at));
					v2 = round(v2, read64(at + 8));
					v3 = round(v3, read64(at + 16));
					v4 = round(v4, read64(at + 24));
				}
				hash = rotl(v1, 1) + rotl(v2, 7) + rotl(v3, 12) + rotl(v4, 18);
				for (const auto v : { v1, v2, v3, v4 }) {
					hash = (hash ^ round(0, v)) * P1 + P4;
				}
			} else {
				hash = P5;
			}
			hash += length;
			for (; at + 8 <= length; at += 8) {
				hash = rotl(hash ^ round(0, read64(at)), 27) * P1 + P4;
			}
			if (at + 4 <= length) {
				hash = rotl(hash ^ (static_cast<std::uint64_t>(read32(at)) * P1), 23) * P2 + P3;
				at += 4;
			}
			for (; at < length; ++at) {
				hash = rotl(hash ^ (static_cast<std::uint8_t>(a_text[at]) * P5), 11) * P1;
			}
			hash ^= hash >> 33;
			hash *= P2;
			hash ^= hash >> 29;
			hash *= P3;
			hash ^= hash >> 32;
			return hash;
		}

		// A FUZ's audio in seconds, from its xWMA header: the last decoded-size entry over the bytes a second; none when unread
		std::optional<float> FuzSeconds(const std::string& a_path)
		{
			// Read as the scanner reads a file, loose or from an archive
			const auto raw = Scan::Files::Read("Sound/" + a_path);
			const std::vector<char> bytes(reinterpret_cast<const char*>(raw.data()), reinterpret_cast<const char*>(raw.data()) + raw.size());
			const auto u32 = [&](std::size_t a_at) { std::uint32_t v = 0; if (a_at + 4 <= bytes.size()) std::memcpy(&v, bytes.data() + a_at, 4); return v; };
			if (bytes.size() < 12 || std::memcmp(bytes.data(), "FUZE", 4) != 0) {
				return std::nullopt;
			}
			// FUZE, version, LIP size, the LIP, then the RIFF xWMA
			std::size_t at = 12 + u32(8);
			if (at + 12 > bytes.size() || std::memcmp(bytes.data() + at, "RIFF", 4) != 0) {
				return std::nullopt;
			}
			std::uint32_t perSecond = 0, decoded = 0;
			for (at += 12; at + 8 <= bytes.size();) {
				const auto size = u32(at + 4);
				if (std::memcmp(bytes.data() + at, "fmt ", 4) == 0 && size >= 16) {
					const auto rate = u32(at + 12);
					std::uint16_t channels = 0, bits = 0;
					std::memcpy(&channels, bytes.data() + at + 10, 2);
					std::memcpy(&bits, bytes.data() + at + 22, 2);
					perSecond = rate * channels * (bits ? bits : 16) / 8;
				} else if (std::memcmp(bytes.data() + at, "dpds", 4) == 0 && size >= 4) {
					decoded = u32(at + 8 + size - 4);
				}
				at += 8 + size + (size & 1);
			}
			if (!perSecond || !decoded) {
				return std::nullopt;
			}
			return static_cast<float>(decoded) / static_cast<float>(perSecond);
		}

		bool SoundFileThere(const std::string& a_path)
		{
			RE::BSResourceNiBinaryStream stream("Sound\\" + a_path);
			return stream.good();
		}

		// A co-save's records for one plugin, the data of the first of a type
		std::optional<std::vector<char>> CoSaveRecord(const std::filesystem::path& a_path, std::string_view a_plugin, std::string_view a_type)
		{
			std::ifstream file(a_path, std::ios::binary);
			std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
			const auto u32 = [&](std::size_t a_at) {
				std::uint32_t value = 0;
				std::memcpy(&value, bytes.data() + a_at, 4);
				return value;
			};
			const auto tag = [](std::string_view a_text) {
				std::uint32_t value = 0;
				for (const char c : a_text) {
					value = (value << 8) | static_cast<std::uint8_t>(c);
				}
				return value;
			};
			// Header: signature, format, SKSE and runtime versions, plugin count; then each plugin's chunks
			if (bytes.size() < 20) {
				return std::nullopt;
			}
			std::size_t at = 20;
			for (std::uint32_t p = 0, plugins = u32(16); p < plugins && at + 12 <= bytes.size(); ++p) {
				const auto uid = u32(at);
				const auto chunks = u32(at + 4);
				const auto length = u32(at + 8);
				std::size_t chunk = at + 12;
				at = chunk + length;
				if (uid != tag(a_plugin)) {
					continue;
				}
				for (std::uint32_t c = 0; c < chunks && chunk + 12 <= bytes.size(); ++c) {
					const auto type = u32(chunk);
					const auto size = u32(chunk + 8);
					if (type == tag(a_type) && chunk + 12 + size <= bytes.size()) {
						return std::vector<char>(bytes.begin() + chunk + 12, bytes.begin() + chunk + 12 + size);
					}
					chunk += 12 + size;
				}
			}
			return std::nullopt;
		}
	}

	void ReadSave(std::string_view a_saveName)
	{
		std::string pack;
		auto directory = SKSE::log::log_directory();
		auto* setting = RE::INISettingCollection::GetSingleton() ? RE::INISettingCollection::GetSingleton()->GetSetting("sLocalSavePath:General") : nullptr;
		if (directory && setting && setting->GetString()) {
			std::string name(a_saveName);
			if (name.size() > 4 && _stricmp(name.c_str() + name.size() - 4, ".ess") == 0) {
				name.resize(name.size() - 4);
			}
			const auto path = directory->parent_path() / setting->GetString() / (name + ".skse");
			// DBVO 2's settings record holds its pack's id among its other values: the installed id it names
			if (const auto record = CoSaveRecord(path, "DBVO", "STNG")) {
				const std::string_view data(record->data(), record->size());
				for (const auto& id : InstalledPacks()) {
					if (data.find(id) != std::string_view::npos) {
						pack = id;
						break;
					}
				}
				logger::info("dialogue: the save's DBVO 2 pack is '{}'", pack.empty() ? "(none installed matches)" : pack);
			}
		}
		std::scoped_lock lock(g_packLock);
		g_savePack = std::move(pack);
	}

	std::string ActivePack()
	{
		std::scoped_lock lock(g_packLock);
		return g_savePack;
	}

	std::string PackLineFile(std::string_view a_text)
	{
		const auto pack = ActivePack();
		if (pack.empty() || a_text.empty()) {
			return {};
		}
		// DBVO 1's: the text as the file's name
		if (auto path = std::format("DBVO\\{}\\{}.fuz", pack, PackFileName(a_text)); SoundFileThere(path)) {
			return path;
		}
		// DBVO 2's: the hash of the text, one take or a folder of takes, one of them at random
		const auto hash = std::format("{:016x}", Xxh64(a_text));
		if (auto path = std::format("DBVO\\{}\\{}.fuz", pack, hash); SoundFileThere(path)) {
			return path;
		}
		std::vector<std::string> takes;
		for (std::uint32_t n = 0; n < 32; ++n) {
			auto path = std::format("DBVO\\{}\\{}\\{}.fuz", pack, hash, n);
			if (!SoundFileThere(path)) {
				break;
			}
			takes.push_back(std::move(path));
		}
		if (takes.empty()) {
			return {};
		}
		static std::mt19937 random{ std::random_device{}() };
		return takes[std::uniform_int_distribution<std::size_t>(0, takes.size() - 1)(random)];
	}

	namespace
	{
		// DBReV's pack for the character loaded: asked of its quest's script once needed, forgotten when a game loads
		struct DbrevState
		{
			bool bKnown = false;
			bool bAsking = false;
			std::string pack;    // the pack's folder; empty when the character has none in DBReV's own format
			std::string answer;  // what DBReV said, for the messages
			std::vector<std::function<void()>> waiting;
		};
		DbrevState g_dbrev;

		class DbrevPackCallback : public RE::BSScript::IStackCallbackFunctor
		{
		public:
			void operator()(RE::BSScript::Variable a_result) override
			{
				std::string answer = a_result.IsString() ? std::string(a_result.GetString()) : std::string{};
				// A pack id comes with its format before a colon: NG is DBReV's own, DBVO a DBVO pack it reads
				std::string pack = answer;
				if (const auto colon = pack.find(':'); colon != std::string::npos) {
					pack = _strnicmp(pack.c_str(), "NG:", 3) == 0 ? pack.substr(colon + 1) : std::string{};
				}
				if (_stricmp(pack.c_str(), "off") == 0) {
					pack.clear();
				}
				logger::info("dialogue: DBReV says the character's pack is '{}'{}", answer, pack.empty() ? ", none in DBReV's own format" : "");
				std::vector<std::function<void()>> waiting;
				{
					std::scoped_lock lock(g_packLock);
					g_dbrev.bKnown = true;
					g_dbrev.bAsking = false;
					g_dbrev.pack = std::move(pack);
					g_dbrev.answer = std::move(answer);
					waiting.swap(g_dbrev.waiting);
				}
				for (auto& then : waiting) {
					SKSE::GetTaskInterface()->AddTask(std::move(then));
				}
			}
			void SetObject(const RE::BSTSmartPointer<RE::BSScript::Object>&) override {}
		};

		// Main thread, the game running: FetchCurrentVoicePackID is a member of the DBREV_Core script on DBReV's quest
		void AskDbrev()
		{
			{
				std::scoped_lock lock(g_packLock);
				if (g_dbrev.bKnown || g_dbrev.bAsking) {
					return;
				}
				g_dbrev.bAsking = true;
			}
			const auto fail = [](std::string_view a_why) {
				logger::warn("dialogue: DBReV's pack could not be asked: {}", a_why);
				std::scoped_lock lock(g_packLock);
				g_dbrev.bAsking = false;
				g_dbrev.waiting.clear();
			};
			auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
			auto* policy = vm ? vm->GetObjectHandlePolicy() : nullptr;
			auto* data = RE::TESDataHandler::GetSingleton();
			if (!policy || !data || !GetModuleHandleW(L"DBReV.dll")) {
				return fail("DBReV is not loaded");
			}
			for (auto* quest : data->GetFormArray<RE::TESQuest>()) {
				const auto* file = quest ? quest->GetFile(0) : nullptr;
				if (!file || _stricmp(file->GetFilename().data(), "DBReV.esp") != 0) {
					continue;
				}
				const auto handle = policy->GetHandleForObject(RE::TESQuest::FORMTYPE, quest);
				RE::BSTSmartPointer<RE::BSScript::Object> object;
				if (!vm->FindBoundObject(handle, "DBREV_Core", object) || !object) {
					continue;
				}
				RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> callback(new DbrevPackCallback());
				if (!vm->DispatchMethodCall(object, "FetchCurrentVoicePackID", RE::MakeFunctionArguments(), callback)) {
					return fail("the call was refused");
				}
				return;
			}
			fail("no quest in DBReV.esp carries the DBREV_Core script");
		}

		void PlayFile(RE::Actor* a_actor, const std::string& a_text, const std::string& a_file);
	}

	namespace
	{
		// DBReV's broadcasts: 1 a player line starts, 2 it ends
		constexpr std::uint32_t kDbrevLineStart = 1;
		constexpr std::uint32_t kDbrevLineEnd = 2;
		std::atomic<bool> g_bDbrevSpeaking = false;
		// A topic DCMF had DBReV say, its firing waiting for DBReV's start message; main thread
		struct DbrevAsked
		{
			RE::FormID topic = 0;
			const Clip* except = nullptr;  // the clip that said it, not fired by it
			std::chrono::steady_clock::time_point at{};
		};
		std::optional<DbrevAsked> g_dbrevAsked;

		void FireDbrev(RE::FormID a_topic, const Clip* a_except)
		{
			ClipPlayer::QueueAnimation(RE::PlayerCharacter::GetSingleton(), ClipPlayer::Event::kVoiceOver, std::format("{:08X}", a_topic), "dbrev", a_except);
		}
		std::atomic<std::int64_t> g_dbrevStarted = 0;  // steady clock ticks the line started at

		// DBReV's PlayerLineStart as its API kit lays it out; read only to its voice path
		struct DbrevLineStart
		{
			std::uint32_t version;
			std::uint32_t structSize;
			float audioSeconds;
			float totalSeconds;
			std::uint32_t topicIndex;
			std::uint32_t lipSize;
			const char* voicePath;
		};

		// The topic a DBReV file voices: DBReV/<pack>/<plugin>/dbrev_line_<local form ID>.fuz
		RE::FormID DbrevTopicOf(std::string_view a_path)
		{
			std::vector<std::string_view> parts;
			for (std::size_t at = 0; at <= a_path.size();) {
				const auto next = a_path.find_first_of("/\\", at);
				parts.push_back(a_path.substr(at, next == std::string_view::npos ? std::string_view::npos : next - at));
				if (next == std::string_view::npos) {
					break;
				}
				at = next + 1;
			}
			if (parts.size() < 2) {
				return 0;
			}
			constexpr std::string_view kPrefix = "dbrev_line_";
			const auto file = parts.back();
			if (file.size() < kPrefix.size() + 8 || _strnicmp(file.data(), kPrefix.data(), kPrefix.size()) != 0) {
				return 0;
			}
			RE::FormID local = 0;
			std::from_chars(file.data() + kPrefix.size(), file.data() + kPrefix.size() + 8, local, 16);
			auto* data = RE::TESDataHandler::GetSingleton();
			return data && local ? data->LookupFormID(local, parts[parts.size() - 2]) : 0;
		}

		void OnDbrevMessage(SKSE::MessagingInterface::Message* a_message)
		{
			if (!a_message || (a_message->type != kDbrevLineStart && a_message->type != kDbrevLineEnd)) {
				return;
			}
			const bool bSpeaking = a_message->type == kDbrevLineStart;
			g_bDbrevSpeaking = bSpeaking;
			g_dbrevStarted = std::chrono::steady_clock::now().time_since_epoch().count();
			// The path copied here: DBReV's data is gone once this returns
			std::string path;
			if (const auto* start = bSpeaking ? static_cast<const DbrevLineStart*>(a_message->data) : nullptr; start && start->version >= 1 && start->voicePath) {
				path = start->voicePath;
			}
			// IsTalking read again for the player now, not at its next safety tick; the line fires OnDialogueLine's DBReV source
			SKSE::GetTaskInterface()->AddTask([path = std::move(path)] {
				auto* player = RE::PlayerCharacter::GetSingleton();
				Resources::InvalidateEvent(BuiltinResources::Event::kTopic, player);
				// The line's start fires OnDialogueLine's DBReV source; one DCMF asked for leaves out the clip that said it
				if (const auto topic = path.empty() ? 0 : DbrevTopicOf(path)) {
					const Clip* except = nullptr;
					if (g_dbrevAsked && g_dbrevAsked->topic == topic) {
						except = g_dbrevAsked->except;
						g_dbrevAsked.reset();
					}
					FireDbrev(topic, except);
				}
			});
		}
	}

	void ListenToDbrev()
	{
		if (!GetModuleHandleW(L"DBReV.dll")) {
			return;
		}
		if (SKSE::GetMessagingInterface()->RegisterListener("DBReV", OnDbrevMessage)) {
			logger::info("dialogue: listening for DBReV's player lines");
		}
	}

	bool DbrevSpeaking()
	{
		// A line whose end never came is let go of after two minutes
		constexpr auto kLongest = std::chrono::minutes(2);
		const auto started = std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(g_dbrevStarted.load()));
		return g_bDbrevSpeaking.load() && std::chrono::steady_clock::now() - started < kLongest;
	}

	void ForgetDbrevPack()
	{
		std::scoped_lock lock(g_packLock);
		g_dbrev.bKnown = false;
		g_dbrev.pack.clear();
		g_dbrev.answer.clear();
	}

	std::optional<std::string> DbrevPack()
	{
		{
			std::scoped_lock lock(g_packLock);
			if (g_dbrev.bKnown) {
				return g_dbrev.pack;
			}
		}
		AskDbrev();
		return std::nullopt;
	}

	std::string DbrevTopicFile(const RE::TESTopic* a_topic, const std::string& a_pack)
	{
		const auto* file = a_topic ? a_topic->GetFile(0) : nullptr;
		if (a_pack.empty() || !file) {
			return {};
		}
		auto path = std::format("DBReV\\{}\\{}\\dbrev_line_{:08x}.fuz", a_pack, file->GetFilename(), a_topic->GetLocalFormID());
		return SoundFileThere(path) ? path : std::string{};
	}

	void PlayDbrevTopic(RE::Actor* a_actor, const RE::TESTopic* a_topic, const Clip* a_except)
	{
		if (!a_actor || !a_topic) {
			logger::warn("dialogue: {}", !a_actor ? "no actor to say the DBReV line" : "the DBReV topic is not in the load order");
			return;
		}
		if (!a_actor->IsPlayerRef()) {
			logger::warn("dialogue: {:08X} is not the player; a voice pack's line is the player's alone", a_actor->GetFormID());
			return;
		}
		// Said once DBReV has named the pack
		const auto say = [actor = a_actor->GetHandle(), topic = a_topic, a_except] {
			const auto refr = actor.get();
			if (!refr) {
				return;
			}
			std::string pack;
			{
				std::scoped_lock lock(g_packLock);
				pack = g_dbrev.pack;
			}
			auto file = DbrevTopicFile(topic, pack);
			logger::info("dialogue: {:08X} DBReV topic {:08X} in pack '{}' {}", refr->GetFormID(), topic->GetFormID(), pack, file.empty() ? "has no file, silent" : std::format("plays as '{}' through DBReV", file));
			const char* text = topic->GetFullName();
			// DBReV plays its own line, audio and lips, apart from the face a head part change rebuilds; the subtitle is ours
			if (!file.empty()) {
				std::ranges::replace(file, '\\', '/');
				g_dbrevAsked = DbrevAsked{ topic->GetFormID(), a_except, std::chrono::steady_clock::now() };
				auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
				RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> callback;
				if (!vm || !vm->DispatchStaticCall("DBREV_Core", "SpeakPlayerLine", RE::MakeFunctionArguments(std::move(file)), callback)) {
					logger::warn("dialogue: DBReV_Core.SpeakPlayerLine could not be called; the line is read silently");
				}
			}
			PlayFile(refr.get(), text ? text : "", {});
			// No recording: DBReV says nothing, so the silent read's start fires it
			if (file.empty()) {
				FireDbrev(topic->GetFormID(), a_except);
			}
		};
		bool bKnown;
		{
			std::scoped_lock lock(g_packLock);
			bKnown = g_dbrev.bKnown;
			if (!bKnown) {
				g_dbrev.waiting.emplace_back(say);
			}
		}
		if (bKnown) {
			say();
		} else {
			AskDbrev();
		}
	}

	void PlayPackLine(RE::Actor* a_actor, const std::string& a_text)
	{
		if (!a_actor || a_text.empty()) {
			logger::warn("dialogue: {}", !a_actor ? "no actor to say the pack line" : "the pack line is empty");
			return;
		}
		if (!a_actor->IsPlayerRef()) {
			logger::warn("dialogue: {:08X} is not the player; a voice pack's line is the player's alone", a_actor->GetFormID());
			return;
		}
		const auto file = PackLineFile(a_text);
		logger::info("dialogue: {:08X} pack line '{}' in pack '{}' {}", a_actor->GetFormID(), a_text, ActivePack(), file.empty() ? "has no file, silent" : std::format("plays as '{}'", file));
		PlayFile(a_actor, a_text, file);
	}

	namespace
	{
		// One response, heard from the file or read silently, cutting short what the actor was saying
		void PlayFile(RE::Actor* a_actor, const std::string& a_text, const std::string& a_file)
		{
			Playing playing{ .actor = a_actor->GetHandle() };
			playing.responses.push_back({ a_text, a_file });
			std::erase_if(g_playing, [&](const Playing& a_other) {
				if (a_other.actor != playing.actor) {
					return false;
				}
				HideSubtitle(a_other.actor, a_other.subtitle);
				return true;
			});
			Begin(playing, a_actor);
			g_playing.push_back(std::move(playing));
			RefreshTalking();
		}
	}

	bool Stop(RE::Actor* a_actor)
	{
		const auto handle = a_actor->GetHandle();
		// A line another mod voices, or the engine's own, is not DCMF's to cut
		if (a_actor->IsPlayerRef() && DbrevSpeaking()) {
			return false;
		}
		if (const auto it = g_talkingUntil.find(a_actor->GetFormID()); it != g_talkingUntil.end() && it->second > std::chrono::steady_clock::now()) {
			return false;
		}
		const bool bOurs = std::ranges::any_of(g_playing, [&](const Playing& a_playing) { return a_playing.actor == handle && a_playing.bSpeaking && !a_playing.bInHead; });
		if (Actor_IsTalking(a_actor) && !bOurs) {
			return false;
		}
		std::erase_if(g_playing, [&](Playing& a_playing) {
			if (a_playing.actor != handle) {
				return false;
			}
			if (a_playing.bSpeaking) {
				(a_playing.bInHead ? a_playing.sound : a_playing.voice).Stop();
			}
			HideSubtitle(a_playing.actor, a_playing.subtitle);
			return true;
		});
		RefreshTalking();
		return true;
	}

	void Play(RE::Actor* a_actor, RE::TESTopicInfo* a_info, const RE::BGSVoiceType* a_voice, bool a_bInHead)
	{
		auto* topic = a_info ? a_info->parentTopic : nullptr;
		if (!a_actor || !topic) {
			logger::warn("dialogue: {}", !a_actor ? "no actor to say the line" : "the line has no topic");
			return;
		}
		// The engine's own reading of the line for this speaker: shared lines followed, its voice file named
		RE::BSTSmartPointer<RE::DialogueItem> item(new RE::DialogueItem(topic->ownerQuest, topic, a_info, a_actor));
		Playing playing{ .actor = a_actor->GetHandle() };
		playing.bInHead = a_bInHead;
		std::uint32_t number = 0;
		for (auto* response : item->responses) {
			if (!response) {
				continue;
			}
			// In another voice: its own file by the Creation Kit's name, the engine naming only the speaker's own
			++number;
			const auto file = a_voice ? VoiceFileOf(a_info, a_voice, number) : VoiceFile(response->voice.c_str());
			logger::info("dialogue: {:08X} line {:08X} response '{}': voice '{}' {}", a_actor->GetFormID(), a_info->GetFormID(), response->text.c_str(), response->voice.c_str(), file.empty() ? "has no file, silent" : std::format("plays as '{}'", file));
			playing.responses.push_back({ response->text.c_str(), file });
		}
		if (playing.responses.empty()) {
			logger::warn("dialogue: line {:08X} has no response for {:08X}", a_info->GetFormID(), a_actor->GetFormID());
			return;
		}
		// One line at a time per actor
		std::erase_if(g_playing, [&](const Playing& a_other) {
			if (a_other.actor != playing.actor) {
				return false;
			}
			HideSubtitle(a_other.actor, a_other.subtitle);
			return true;
		});
		Begin(playing, a_actor);
		g_playing.push_back(std::move(playing));
		RefreshTalking();
	}

	namespace
	{
		// Topics the player clicked, read as the menu sends the click, before DBVO holds it back for its line
		std::mutex g_clickLock;
		std::vector<std::string> g_clicked;
		RE::FxDelegateHandler::CallbackFn* g_topicClicked = nullptr;  // the callback the menu had

		void TopicClickedHook(const RE::FxDelegateArgs& a_params)
		{
			// The clicked topic's place in the menu's list, as DBReV's API documents it
			if (a_params.GetArgCount() > 0 && a_params[0].IsNumber()) {
				const auto index = static_cast<std::int32_t>(a_params[0].GetNumber());
				if (auto* topics = RE::MenuTopicManager::GetSingleton(); topics && topics->dialogueList && index >= 0) {
					REX::W32::EnterCriticalSection(&topics->criticalSection);
					std::int32_t at = 0;
					for (auto* dialogue : *topics->dialogueList) {
						if (at++ == index) {
							if (dialogue) {
								std::scoped_lock lock(g_clickLock);
								g_clicked.emplace_back(dialogue->topicText.c_str());
							}
							break;
						}
					}
					REX::W32::LeaveCriticalSection(&topics->criticalSection);
				}
			}
			if (g_topicClicked) {
				g_topicClicked(a_params);
			}
		}

		// The dialogue menu's TopicClicked wrapped each time it opens, once its other wrappers are in
		class DialogueMenuSink : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				if (a_event && a_event->opening && a_event->menuName == RE::DialogueMenu::MENU_NAME) {
					SKSE::GetTaskInterface()->AddTask([] {
						auto* ui = RE::UI::GetSingleton();
						const auto menu = ui ? ui->GetMenu(RE::DialogueMenu::MENU_NAME) : nullptr;
						auto* delegate = menu ? menu->fxDelegate.get() : nullptr;
						auto* defn = delegate ? delegate->callbacks.GetAlt("TopicClicked") : nullptr;
						if (!defn || !defn->callback) {
							logger::warn("dialogue: the dialogue menu has no TopicClicked; OnDialogueLine's DBVO source cannot fire");
							return;
						}
						if (defn->callback != &TopicClickedHook) {
							g_topicClicked = defn->callback;
							defn->callback = &TopicClickedHook;
						}
					});
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		// A clicked topic DBVO recorded fires OnDialogueLine's DBVO source, the player talking for its audio's length
		void FireDbvoClicks()
		{
			std::vector<std::string> clicked;
			{
				std::scoped_lock lock(g_clickLock);
				clicked.swap(g_clicked);
			}
			auto* player = RE::PlayerCharacter::GetSingleton();
			for (auto& text : clicked) {
				const auto file = PackLineFile(text);
				if (file.empty()) {
					continue;
				}
				// The engine does not count DBVO's line as talking
				if (const auto seconds = FuzSeconds(file)) {
					g_talkingUntil[player->GetFormID()] = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<std::int64_t>(*seconds * 1000.f));
					RefreshTalking();
				} else {
					logger::warn("dialogue: '{}' has no audio length DCMF can read; IsTalking does not hold for it", file);
				}
				ClipPlayer::QueueAnimation(player, ClipPlayer::Event::kVoiceOver, std::move(text), "dbvo");
			}
		}
	}

	void WatchDialogueClicks()
	{
		if (!GetModuleHandleW(L"DBVO.dll")) {
			return;
		}
		static DialogueMenuSink sink;
		if (auto* ui = RE::UI::GetSingleton()) {
			ui->AddEventSink<RE::MenuOpenCloseEvent>(&sink);
		}
	}

	void Update()
	{
		FireDbvoClicks();
		// A line DBReV was asked for whose start message never came: nothing fired, said in the log
		if (g_dbrevAsked && std::chrono::steady_clock::now() - g_dbrevAsked->at > std::chrono::seconds(2)) {
			logger::warn("dialogue: DBReV sent no start message for topic {:08X}; OnDialogueLine did not fire", g_dbrevAsked->topic);
			g_dbrevAsked.reset();
		}
		std::erase_if(g_playing, [](Playing& a_playing) {
			const auto actor = a_playing.actor.get();
			if (!actor) {
				return true;
			}
			if (!Done(a_playing, actor.get())) {
				return false;
			}
			HideSubtitle(a_playing.actor, a_playing.subtitle);
			if (a_playing.next >= a_playing.responses.size()) {
				return true;
			}
			Begin(a_playing, actor.get());
			return false;
		});
		RefreshTalking();
	}

	bool Talking(RE::FormID a_actor)
	{
		std::scoped_lock lock(g_talkingLock);
		return g_talking.contains(a_actor);
	}
}
