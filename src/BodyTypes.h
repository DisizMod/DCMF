#pragma once

#include "scan/Scan.h"

#include <string>
#include <string_view>
#include <vector>

// Which body and which head an actor has, by name: the rows of every *.bodytypes.json in the DCMF folder, each naming the BodySlide projects
// or the head model paths that are that type, resolved against what the scan found
namespace BodyTypes
{
	constexpr auto kVanilla = "vanilla"sv;
	constexpr auto kOwnPath = "Data/SKSE/Plugins/DCMF/DCMF.bodytypes.json"sv;
	constexpr auto kPattern = "Data/SKSE/Plugins/DCMF/*.bodytypes.json"sv;

	struct Row
	{
		std::string name;
		std::string uv;                    // the UV layout its textures are painted for: cbbe, unp, ube, vanillamale; vanilla, cotr, khajiit...
		std::vector<std::string> matches;  // body: project names; head and tail: what the model's path contains
		std::vector<std::string> mouth;    // head: the editor IDs of the mouth head parts that go with it
		std::vector<std::string> files;    // the files that gave it, in the order read
	};

	struct Config
	{
		std::vector<Row> bodies;
		std::vector<Row> heads;
		std::vector<Row> tails;
	};

	// One scanned naked model and what it came to
	struct Resolution
	{
		Scan::SkinPart part = Scan::SkinPart::kBody;
		std::string path;
		std::string type;     // a row's name, or vanilla
		std::vector<std::string> types;  // body: every row naming its project, the first the type
		std::string uv;       // the row's layout; vanilla's is by sex for a body
		std::string tri;      // body: the TRI beside it
		std::string project;  // body: the project whose sliders it carries
		std::string reason;   // why it fell to vanilla, when it did
	};

	// Main thread, once the game's data is loaded: the file shipped beside the plugin, as the user may have edited it
	void Load();
	void Save();

	// Copies; setting re-resolves
	[[nodiscard]] Config GetConfig();
	void SetConfig(Config a_config);

	// The names a condition can pick, vanilla first
	[[nodiscard]] std::vector<std::string> Names(Scan::SkinPart a_part);

	// The UV layouts a condition can pick: vanilla's, then every row's, once each
	[[nodiscard]] std::vector<std::string> Layouts(Scan::SkinPart a_part);

	// Every scanned body and head, resolved against the newest catalogue and config
	[[nodiscard]] std::vector<Resolution> GetResolutions();

	// The actor's naked body, its face and its tail, from its records; empty when it has none
	[[nodiscard]] std::string BodyPathOf(RE::Actor* a_actor);
	[[nodiscard]] std::string HeadPathOf(RE::Actor* a_actor);
	[[nodiscard]] std::string TailPathOf(RE::Actor* a_actor);

	// The type of a path, vanilla when nothing names it
	[[nodiscard]] std::string TypeOf(Scan::SkinPart a_part, std::string_view a_path);

	// Every type a path is: a body whose project several rows name is each of them; else its one type
	[[nodiscard]] std::vector<std::string> TypesOf(Scan::SkinPart a_part, std::string_view a_path);

	// The mouth head parts' editor IDs for a face model: its row's, else the vanilla row's
	[[nodiscard]] std::vector<std::string> MouthsOf(std::string_view a_headPath);

	// The UV layout of a path: its row's, else vanilla's for the part and sex
	[[nodiscard]] std::string UvOf(Scan::SkinPart a_part, std::string_view a_path, bool a_bFemale);

	// A scanned naked model of the part whose layout this is: a head or body that resolved to it, or for hands and
	// feet the ones a race with such a body wears; empty, with why, when none
	[[nodiscard]] std::string ModelFor(Scan::SkinPart a_part, std::string_view a_uv, std::string* a_why = nullptr);
}
