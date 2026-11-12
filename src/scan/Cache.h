#pragma once

#include <rapidjson/document.h>

namespace Scan::Cache
{
	// A file's stamp: a loose one by its own size and time, an archived one by every archive's and the load order's
	struct Stamp
	{
		std::uintmax_t size = 0;
		std::int64_t time = 0;
		std::uint64_t archives = 0;  // the archives' fingerprint; 0 for a loose file
	};

	// Main thread, as a scan starts: the archives' fingerprint taken, this session's cache emptied
	void Begin();

	// A loose file's stamp; false when it cannot be read
	[[nodiscard]] bool StampOf(const std::filesystem::path& a_file, Stamp& a_out);

	// A Data-relative file's: loose when it is there, else archived unless told not to; false when it is neither
	[[nodiscard]] bool StampOf(std::string_view a_dataRelative, bool a_bArchives, Stamp& a_out);

	// Any thread: what was read from the file last session, kept for the next one, when its stamp has not changed; null when it must be read
	[[nodiscard]] const rapidjson::Value* Find(std::string_view a_section, const std::string& a_path, const Stamp& a_stamp);

	// Any thread: what was just read from the file, kept for the next session
	void Put(std::string_view a_section, const std::string& a_path, const Stamp& a_stamp, const rapidjson::Value& a_data);

	// The scan's worker, once every source is done: the cache written when anything in it changed
	void End();

	// Any thread, reading a payload: a member's strings, a member's text, each held as an index into the cache's strings
	[[nodiscard]] std::vector<std::string> Strings(const rapidjson::Value& a_object, const char* a_key);
	[[nodiscard]] std::string String(const rapidjson::Value& a_object, const char* a_key);

	// Any thread, building a payload in a document's allocator: each text stored once in the cache's strings, the payload holding its index
	[[nodiscard]] rapidjson::Value Strings(const std::vector<std::string>& a_texts, rapidjson::Document::AllocatorType& a_allocator);
	[[nodiscard]] rapidjson::Value String(std::string_view a_text, rapidjson::Document::AllocatorType& a_allocator);
}
