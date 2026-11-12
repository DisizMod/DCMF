#include "Cache.h"

#include "Scan.h"

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <fstream>

namespace Scan::Cache
{
	namespace
	{
		constexpr int kVersion = 3;
		constexpr auto kPath = "Data/SKSE/Plugins/DCMF/DCMF.scancache.json";

		std::mutex g_lock;
		std::uint64_t g_archives = 0;
		bool g_bLoaded = false;

		// Last session's rows by section and path, read once
		rapidjson::Document g_old;
		std::unordered_map<std::string, std::unordered_map<std::string, const rapidjson::Value*>> g_index;
		std::size_t g_oldRows = 0;

		// This session's: what was kept and what was read
		rapidjson::Document g_new;
		std::map<std::string, rapidjson::Value> g_sections;
		std::unordered_map<std::string, std::unordered_set<std::string>> g_written;
		std::size_t g_kept = 0;
		std::size_t g_read = 0;

		std::uint64_t Fnv(std::string_view a_text, std::uint64_t a_hash = 14695981039346656037ull)
		{
			for (const unsigned char c : a_text) {
				a_hash = (a_hash ^ c) * 1099511628211ull;
			}
			return a_hash;
		}

		// Under the lock: nothing when there is none yet; a cache that cannot be read is said, and every file read again
		void Load()
		{
			if (g_bLoaded) {
				return;
			}
			g_bLoaded = true;
			if (!std::filesystem::exists(kPath)) {
				return;
			}
			const auto text = Files::ReadText(kPath);
			if (g_old.Parse(text.data()).HasParseError() || !g_old.IsObject()) {
				logger::warn("scan: the cache {} is not valid JSON; every file it keeps is read again", kPath);
				return;
			}
			const auto version = g_old.FindMember("version");
			if (version == g_old.MemberEnd() || !version->value.IsInt() || version->value.GetInt() != kVersion) {
				logger::info("scan: the cache is from another version; every file it keeps is read again");
				return;
			}
			const auto sections = g_old.FindMember("sections");
			if (sections == g_old.MemberEnd() || !sections->value.IsObject()) {
				logger::warn("scan: the cache has no sections; every file it keeps is read again");
				return;
			}
			for (auto it = sections->value.MemberBegin(); it != sections->value.MemberEnd(); ++it) {
				const auto& section = *it;
				if (!section.value.IsArray()) {
					logger::warn("scan: the cache's {} section is malformed and is read again", section.name.GetString());
					continue;
				}
				auto& rows = g_index[section.name.GetString()];
				for (const auto& row : section.value.GetArray()) {
					const auto path = row.FindMember("path");
					if (!row.IsObject() || path == row.MemberEnd() || !path->value.IsString() || !row.HasMember("size") || !row["size"].IsUint64() || !row.HasMember("time") || !row["time"].IsInt64() || !row.HasMember("archives") || !row["archives"].IsUint64() || !row.HasMember("data")) {
						logger::warn("scan: a row of the cache's {} section is malformed and is read again", section.name.GetString());
						continue;
					}
					rows.emplace(path->value.GetString(), &row);
					++g_oldRows;
				}
			}
		}

		// Under the lock: a row into this session's cache, once per path
		void Write(std::string_view a_section, const std::string& a_path, const Stamp& a_stamp, const rapidjson::Value& a_data)
		{
			if (!g_written[std::string(a_section)].insert(a_path).second) {
				return;
			}
			auto& allocator = g_new.GetAllocator();
			auto [section, bNew] = g_sections.try_emplace(std::string(a_section));
			if (bNew) {
				section->second.SetArray();
			}
			rapidjson::Value row(rapidjson::kObjectType);
			row.AddMember("path", rapidjson::Value(a_path.data(), static_cast<rapidjson::SizeType>(a_path.size()), allocator), allocator);
			row.AddMember("size", rapidjson::Value(static_cast<std::uint64_t>(a_stamp.size)), allocator);
			row.AddMember("time", rapidjson::Value(a_stamp.time), allocator);
			row.AddMember("archives", rapidjson::Value(a_stamp.archives), allocator);
			row.AddMember("data", rapidjson::Value(a_data, allocator), allocator);
			section->second.PushBack(row, allocator);
		}
	}

	void Begin()
	{
		// The archives in Data, and the plugins in load order, since which archive supplies a file follows them
		std::vector<std::string> archives;
		std::error_code error;
		for (const auto& entry : std::filesystem::directory_iterator("Data", error)) {
			if (!entry.is_regular_file(error) || Files::Normalize(entry.path().extension().string()) != ".bsa") {
				continue;
			}
			Stamp stamp;
			if (StampOf(entry.path(), stamp)) {
				archives.push_back(std::format("{}|{}|{}", Files::Normalize(entry.path().filename().string()), stamp.size, stamp.time));
			}
		}
		std::ranges::sort(archives);
		std::uint64_t hash = Fnv("archives");
		for (const auto& archive : archives) {
			hash = Fnv(archive, Fnv("\n", hash));
		}
		if (auto* data = RE::TESDataHandler::GetSingleton()) {
			for (const auto* file : data->files) {
				if (file) {
					hash = Fnv(file->GetFilename(), Fnv("\n", hash));
				}
			}
		}

		std::scoped_lock lock(g_lock);
		g_archives = hash == 0 ? 1 : hash;
		g_bLoaded = false;
		g_old = rapidjson::Document();
		g_index.clear();
		g_oldRows = 0;
		g_new = rapidjson::Document();
		g_sections.clear();
		g_written.clear();
		g_kept = 0;
		g_read = 0;
		logger::info("scan: {} archive(s) in Data", archives.size());
	}

	bool StampOf(const std::filesystem::path& a_file, Stamp& a_out)
	{
		std::error_code error;
		a_out.size = std::filesystem::file_size(a_file, error);
		if (error) {
			return false;
		}
		a_out.time = static_cast<std::int64_t>(std::filesystem::last_write_time(a_file, error).time_since_epoch().count());
		a_out.archives = 0;
		return !error;
	}

	bool StampOf(std::string_view a_dataRelative, bool a_bArchives, Stamp& a_out)
	{
		if (StampOf(std::filesystem::path("Data") / Files::Normalize(a_dataRelative), a_out)) {
			return true;
		}
		if (!a_bArchives) {
			return false;
		}
		std::scoped_lock lock(g_lock);
		a_out = Stamp{ .archives = g_archives };
		return true;
	}

	const rapidjson::Value* Find(std::string_view a_section, const std::string& a_path, const Stamp& a_stamp)
	{
		std::scoped_lock lock(g_lock);
		Load();
		const auto section = g_index.find(std::string(a_section));
		if (section == g_index.end()) {
			return nullptr;
		}
		const auto row = section->second.find(a_path);
		if (row == section->second.end()) {
			return nullptr;
		}
		const auto& value = *row->second;
		if (value["size"].GetUint64() != a_stamp.size || value["time"].GetInt64() != a_stamp.time || value["archives"].GetUint64() != a_stamp.archives) {
			return nullptr;
		}
		Write(a_section, a_path, a_stamp, value["data"]);
		++g_kept;
		return &value["data"];
	}

	void Put(std::string_view a_section, const std::string& a_path, const Stamp& a_stamp, const rapidjson::Value& a_data)
	{
		std::scoped_lock lock(g_lock);
		Load();
		Write(a_section, a_path, a_stamp, a_data);
		++g_read;
	}

	void End()
	{
		std::scoped_lock lock(g_lock);
		logger::info("scan: the cache kept {} file(s), {} read from disk", g_kept, g_read);
		if (g_read == 0 && g_kept == g_oldRows) {
			return;
		}
		rapidjson::StringBuffer buffer;
		rapidjson::Writer writer(buffer);
		writer.StartObject();
		writer.Key("version");
		writer.Int(kVersion);
		writer.Key("sections");
		writer.StartObject();
		for (const auto& [name, rows] : g_sections) {
			writer.Key(name.data(), static_cast<rapidjson::SizeType>(name.size()));
			rows.Accept(writer);
		}
		writer.EndObject();
		writer.EndObject();
		std::ofstream out(kPath, std::ios::binary | std::ios::trunc);
		if (!out || !out.write(buffer.GetString(), static_cast<std::streamsize>(buffer.GetSize()))) {
			logger::warn("scan: the cache {} could not be written", kPath);
		}
	}

	std::vector<std::string> Strings(const rapidjson::Value& a_object, const char* a_key)
	{
		std::vector<std::string> out;
		if (const auto it = a_object.FindMember(a_key); it != a_object.MemberEnd() && it->value.IsArray()) {
			for (const auto& item : it->value.GetArray()) {
				if (item.IsString()) {
					out.emplace_back(item.GetString());
				}
			}
		}
		return out;
	}

	std::string String(const rapidjson::Value& a_object, const char* a_key)
	{
		const auto it = a_object.FindMember(a_key);
		return it != a_object.MemberEnd() && it->value.IsString() ? std::string(it->value.GetString()) : std::string{};
	}

	rapidjson::Value Strings(const std::vector<std::string>& a_texts, rapidjson::Document::AllocatorType& a_allocator)
	{
		rapidjson::Value out(rapidjson::kArrayType);
		out.Reserve(static_cast<rapidjson::SizeType>(a_texts.size()), a_allocator);
		for (const auto& text : a_texts) {
			out.PushBack(String(text, a_allocator), a_allocator);
		}
		return out;
	}

	rapidjson::Value String(std::string_view a_text, rapidjson::Document::AllocatorType& a_allocator)
	{
		return rapidjson::Value(a_text.data(), static_cast<rapidjson::SizeType>(a_text.size()), a_allocator);
	}
}
