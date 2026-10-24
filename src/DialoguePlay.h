#pragma once

class Clip;

namespace DialoguePlay
{
	// Main thread: the line said by the actor response by response, in the actor's own voice where its voice type has the
	// file, else silent for as long as its text reads; one already speaking is cut short
	void Play(RE::Actor* a_actor, RE::TESTopicInfo* a_info, const RE::BGSVoiceType* a_voice = nullptr, bool a_bInHead = false);

	// Main thread: a player line of a voice pack, by its text, in the pack chosen for this save; silent with its subtitle
	// when the pack has no recording of it
	void PlayPackLine(RE::Actor* a_actor, const std::string& a_text);

	// The DBVO pack for the save loaded, as DBVO 2's co-save names it; empty when it names none installed
	[[nodiscard]] std::string ActivePack();

	// A pack line's file, relative to Data/Sound, when the active pack recorded it; empty when not
	[[nodiscard]] std::string PackLineFile(std::string_view a_text);

	// The save about to load, by the name SKSE gives: DBVO 2's choice of pack read from its co-save
	void ReadSave(std::string_view a_saveName);

	// A game loaded or begun: the character's DBReV pack asked again when next needed
	void ForgetDbrevPack();

	// Main thread, once the game's data is loaded: the dialogue menu's topic clicks read as they come, for DBVO's lines
	void WatchDialogueClicks();

	// DBReV's line start and end broadcasts heard, so the player counts as talking while DBReV voices a line itself
	void ListenToDbrev();

	// Whether DBReV is voicing a player line now, between its start and end broadcasts
	[[nodiscard]] bool DbrevSpeaking();

	// Any thread: whether a line DCMF plays has the actor talking now, its own audio or a silent read, not one heard in head
	[[nodiscard]] bool Talking(RE::FormID a_actor);

	// Main thread: the lines DCMF plays for the actor cut short; false, and nothing cut, when it is saying a line DCMF did not start
	bool Stop(RE::Actor* a_actor);

	// Main thread: the character's DBReV pack, empty when it has none in DBReV's format; none yet while DBReV is being asked
	[[nodiscard]] std::optional<std::string> DbrevPack();

	// A player topic's file in a DBReV pack, by the topic's plugin and form ID, relative to Data/Sound; empty when it has none
	[[nodiscard]] std::string DbrevTopicFile(const RE::TESTopic* a_topic, const std::string& a_pack);

	// Main thread: a player topic said from the character's DBReV pack once DBReV names it, the topic as the subtitle;
	// silent when the pack has no recording of it. OnDialogueLine's DBReV source fires as it begins, not on a_except
	void PlayDbrevTopic(RE::Actor* a_actor, const RE::TESTopic* a_topic, const Clip* a_except = nullptr);

	// A response's voice file for a voice type, as the Creation Kit names it, if it is there loose or in an archive;
	// relative to Data/Sound, empty when the voice type has none. A shared line's is the shared one's
	[[nodiscard]] std::string VoiceFileOf(const RE::TESTopicInfo* a_info, const RE::BGSVoiceType* a_voice, std::uint32_t a_response);

	// Whether the voice type recorded any line of the topic
	[[nodiscard]] bool Recorded(const RE::BGSVoiceType* a_voice, const RE::TESTopic* a_topic);

	// Main thread, once a frame: a response done, the next begun
	void Update();
}
