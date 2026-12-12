#include "Preview.h"

#include <Windows.h>
#include <CommCtrl.h>
#include <Uxtheme.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windowsx.h>

#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/stringbuffer.h>

#include <lz4frame.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <functional>
#include <thread>
#include <vector>

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace fs = std::filesystem;

namespace
{
	// In DCMF's order: Scan::SkinPartName and Skins::MapName
	constexpr std::array kParts{ "Head", "Body", "Hands", "Feet", "Penis", "Mouth", "Tail" };
	constexpr std::array kMaps{ "diffuse", "normal", "specular", "subsurface" };
	constexpr int kHead = 0;
	constexpr int kBody = 1;
	constexpr int kHands = 2;
	constexpr int kFeet = 3;
	constexpr int kPenis = 4;
	constexpr int kMouth = 5;
	constexpr int kTail = 6;
	constexpr int kDiffuse = 0;
	constexpr int kNormal = 1;
	constexpr int kSpecular = 2;
	constexpr int kSubsurface = 3;

	constexpr auto kDcmfMod = L"DCMF - Skin Packs";
	constexpr auto kOldDcmfMod = L"Skin Pack";  // its folder before 1.7.0

	std::string Utf8(const fs::path& a_path)
	{
		const auto text = a_path.u8string();
		return { reinterpret_cast<const char*>(text.data()), text.size() };
	}

	fs::path FromUtf8(const std::string& a_text)
	{
		return fs::path(std::u8string(reinterpret_cast<const char8_t*>(a_text.data()), a_text.size()));
	}

	std::string Lower(std::string a_text)
	{
		std::ranges::transform(a_text, a_text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return a_text;
	}

	std::string NoSpaces(std::string a_text)
	{
		std::erase(a_text, ' ');
		return a_text;
	}

	// A path as the game looks it up: lowercase, backslashes, without a leading "data\" or a_root ("textures\", "meshes\")
	std::string Normalize(std::string a_path, std::string_view a_root)
	{
		a_path = Lower(std::move(a_path));
		std::ranges::replace(a_path, '/', '\\');
		while (a_path.starts_with('\\')) {
			a_path.erase(0, 1);
		}
		if (a_path.starts_with("data\\")) {
			a_path.erase(0, 5);
		}
		if (a_path.starts_with(a_root)) {
			a_path.erase(0, a_root.size());
		}
		return a_path;
	}

	std::uint16_t U16(const char* a_at)
	{
		std::uint16_t out;
		std::memcpy(&out, a_at, 2);
		return out;
	}

	std::uint32_t U32(const char* a_at)
	{
		std::uint32_t out;
		std::memcpy(&out, a_at, 4);
		return out;
	}

	std::optional<std::vector<char>> ReadFile(const fs::path& a_path)
	{
		std::ifstream file(a_path, std::ios::binary | std::ios::ate);
		if (!file) {
			return std::nullopt;
		}
		std::vector<char> out(static_cast<std::size_t>(file.tellg()));
		file.seekg(0);
		if (!file.read(out.data(), static_cast<std::streamsize>(out.size()))) {
			return std::nullopt;
		}
		return out;
	}

	// A Skyrim SE archive (version 105): its directory read on open, a file read and decompressed on demand
	class Bsa
	{
	public:
		static std::unique_ptr<Bsa> Open(const fs::path& a_path)
		{
			std::ifstream file(a_path, std::ios::binary);
			char header[36];
			if (!file.read(header, 36) || std::memcmp(header, "BSA\0", 4) != 0 || U32(header + 4) != 105 || U32(header + 8) != 36) {
				return nullptr;
			}
			auto out = std::unique_ptr<Bsa>(new Bsa);
			out->_path = a_path;
			out->_flags = U32(header + 12);
			const std::size_t folders = U32(header + 16);
			const std::size_t files = U32(header + 20);
			const std::size_t folderNames = U32(header + 24);
			const std::size_t fileNames = U32(header + 28);
			if ((out->_flags & 3) != 3) {
				return nullptr;
			}
			// Folder records, then per folder its name and file records, then every file name
			std::vector<char> dir(folders * 25 + folderNames + files * 16 + fileNames);
			if (!file.read(dir.data(), static_cast<std::streamsize>(dir.size()))) {
				return nullptr;
			}
			struct Listed
			{
				std::string folder;
				std::uint32_t size;
				std::uint32_t offset;
			};
			std::vector<Listed> listed;
			listed.reserve(files);
			std::size_t at = folders * 24;
			for (std::size_t i = 0; i < folders; ++i) {
				const auto count = U32(dir.data() + i * 24 + 8);
				const std::size_t length = static_cast<unsigned char>(dir[at]);  // with its \0
				if (length == 0 || at + 1 + length + std::size_t(count) * 16 > dir.size()) {
					return nullptr;
				}
				std::string folder(dir.data() + at + 1, length - 1);
				at += 1 + length;
				for (std::uint32_t f = 0; f < count; ++f, at += 16) {
					listed.push_back({ folder, U32(dir.data() + at + 8), U32(dir.data() + at + 12) });
				}
			}
			const bool bCompressed = out->_flags & 4;
			const char* name = dir.data() + at;
			const char* end = dir.data() + dir.size();
			for (const auto& one : listed) {
				const auto length = strnlen(name, static_cast<std::size_t>(end - name));
				if (name + length >= end) {
					return nullptr;
				}
				// A file's size has a bit that flips the archive's compression for it
				out->_entries[Lower(one.folder + "\\" + std::string(name, length))] = { one.offset, one.size & 0x3FFFFFFF, bCompressed != ((one.size & 0x40000000) != 0) };
				name += length + 1;
			}
			return out;
		}

		const fs::path& GetPath() const { return _path; }
		bool Contains(const std::string& a_key) const { return _entries.contains(a_key); }

		// A file's size once read: its block's, less an embedded name, or the size a compressed block gives
		std::optional<std::uint64_t> Size(const std::string& a_key) const
		{
			const auto it = _entries.find(a_key);
			if (it == _entries.end()) {
				return std::nullopt;
			}
			std::ifstream file(_path, std::ios::binary);
			char head[260];
			const auto want = std::min<std::size_t>(it->second.size, sizeof(head));
			file.seekg(it->second.offset);
			if (!file.read(head, static_cast<std::streamsize>(want))) {
				return std::nullopt;
			}
			const std::size_t start = (_flags & 0x100) && want > 0 ? 1 + static_cast<unsigned char>(head[0]) : 0;
			if (!it->second.bCompressed) {
				return it->second.size - std::min<std::size_t>(start, it->second.size);
			}
			return start + 4 <= want ? std::optional<std::uint64_t>(U32(head + start)) : std::nullopt;
		}

		// Every file, "folder\file" lowercase
		std::vector<std::string> Keys() const
		{
			std::vector<std::string> out;
			out.reserve(_entries.size());
			for (const auto& [key, entry] : _entries) {
				out.push_back(key);
			}
			return out;
		}

		std::optional<std::vector<char>> Read(const std::string& a_key) const
		{
			const auto it = _entries.find(a_key);
			if (it == _entries.end()) {
				return std::nullopt;
			}
			std::ifstream file(_path, std::ios::binary);
			std::vector<char> raw(it->second.size);
			file.seekg(it->second.offset);
			if (!file.read(raw.data(), static_cast<std::streamsize>(raw.size()))) {
				return std::nullopt;
			}
			// An embedded name is skipped, not compared: archives point several paths at one block that carries only the first
			const std::size_t start = (_flags & 0x100) && !raw.empty() ? 1 + static_cast<unsigned char>(raw[0]) : 0;
			if (!it->second.bCompressed) {
				return std::vector<char>(raw.begin() + static_cast<std::ptrdiff_t>(std::min(start, raw.size())), raw.end());
			}
			if (start + 4 > raw.size()) {
				return std::nullopt;
			}
			std::vector<char> out(U32(raw.data() + start));
			LZ4F_dctx* context = nullptr;
			if (LZ4F_isError(LZ4F_createDecompressionContext(&context, LZ4F_VERSION))) {
				return std::nullopt;
			}
			std::size_t written = 0;
			std::size_t read = start + 4;
			std::size_t result = 1;
			while (result != 0 && read < raw.size() && written < out.size()) {
				std::size_t outSize = out.size() - written;
				std::size_t inSize = raw.size() - read;
				result = LZ4F_decompress(context, out.data() + written, &outSize, raw.data() + read, &inSize, nullptr);
				if (LZ4F_isError(result)) {
					break;
				}
				written += outSize;
				read += inSize;
			}
			LZ4F_freeDecompressionContext(context);
			if (LZ4F_isError(result) || written != out.size()) {
				return std::nullopt;
			}
			return out;
		}

	private:
		struct Entry
		{
			std::uint32_t offset;
			std::uint32_t size;
			bool bCompressed;
		};

		fs::path _path;
		std::uint32_t _flags = 0;
		std::unordered_map<std::string, Entry> _entries;
	};

	// The mod manager's view of the game: where its mods are, the enabled ones, the game's Data folder and where its load order is
	struct Instance
	{
		fs::path mods;
		fs::path profile;  // the folder plugins.txt is in
		fs::path game;
		std::vector<std::string> enabled;  // MO2: highest priority first, as modlist.txt lists them
		bool bDeployed = false;  // Vortex: the enabled mods' files are already in Data, conflicts settled
	};

	std::string IniValue(const fs::path& a_ini, std::string_view a_key)
	{
		std::ifstream ini(a_ini);
		for (std::string line; std::getline(ini, line);) {
			if (!line.empty() && line.back() == '\r') {
				line.pop_back();
			}
			if (line.starts_with(a_key) && line.size() > a_key.size() && line[a_key.size()] == '=') {
				auto value = line.substr(a_key.size() + 1);
				if (value.starts_with("@ByteArray(") && value.ends_with(")")) {
					value = value.substr(11, value.size() - 12);
				}
				for (auto at = value.find("\\\\"); at != std::string::npos; at = value.find("\\\\", at + 1)) {
					value.erase(at, 1);
				}
				return value;
			}
		}
		return {};
	}

	std::optional<fs::path> LocalAppData()
	{
		PWSTR local = nullptr;
		if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
			return std::nullopt;
		}
		fs::path out(local);
		CoTaskMemFree(local);
		return out;
	}

	// The game's folder as its launcher registered it
	std::optional<fs::path> RegisteredGame()
	{
		wchar_t path[MAX_PATH]{};
		DWORD size = sizeof(path);
		if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Bethesda Softworks\\Skyrim Special Edition", L"Installed Path", RRF_RT_REG_SZ, nullptr, path, &size) != ERROR_SUCCESS) {
			return std::nullopt;
		}
		return fs::path(path);
	}

	// Vortex's record of its last deployment into Data: its staging folder, and every mod it deployed a file of
	struct Deployment
	{
		fs::path staging;
		std::vector<std::string> mods;
	};

	std::optional<Deployment> ReadDeployment(const fs::path& a_game)
	{
		const auto bytes = ReadFile(a_game / "Data" / "vortex.deployment.json");
		if (!bytes) {
			return std::nullopt;
		}
		rapidjson::Document doc;
		doc.Parse(bytes->data(), bytes->size());
		if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("stagingPath") || !doc["stagingPath"].IsString()) {
			return std::nullopt;
		}
		Deployment out{ FromUtf8(doc["stagingPath"].GetString()) };
		std::set<std::string> seen;
		if (const auto files = doc.FindMember("files"); files != doc.MemberEnd() && files->value.IsArray()) {
			for (const auto& file : files->value.GetArray()) {
				if (file.IsObject() && file.HasMember("source") && file["source"].IsString() && seen.insert(file["source"].GetString()).second) {
					out.mods.emplace_back(file["source"].GetString());
				}
			}
		}
		return out;
	}

	// Launched from MO2's executables list: its virtual file system is loaded into this process
	bool IsUnderMo2()
	{
		return GetModuleHandleW(L"usvfs_x64.dll") != nullptr;
	}

	// The instance beside a mods folder, MO2's or Vortex's, or why there is none
	std::variant<Instance, std::string> ReadInstance(const fs::path& a_mods)
	{
		const auto ini = a_mods.parent_path() / "ModOrganizer.ini";
		std::error_code ec;
		if (!fs::exists(ini, ec)) {
			// Vortex: the folder it deployed from, the game where the launcher put it, the load order the game's own
			const auto game = RegisteredGame();
			const auto deployment = game ? ReadDeployment(*game) : std::nullopt;
			const auto local = LocalAppData();
			if (!deployment || !local || !fs::equivalent(deployment->staging, a_mods, ec)) {
				return std::format("{} is neither MO2's mods folder (no ModOrganizer.ini beside it) nor the staging folder Vortex last deployed the game from.", Utf8(a_mods));
			}
			return Instance{ .mods = a_mods, .profile = *local / "Skyrim Special Edition", .game = *game, .enabled = deployment->mods, .bDeployed = true };
		}
		Instance out{ .mods = a_mods };
		const auto game = IniValue(ini, "gamePath");
		const auto profile = IniValue(ini, "selected_profile");
		if (game.empty() || profile.empty()) {
			return std::format("Could not read the game folder and profile from {}.", Utf8(ini));
		}
		out.game = FromUtf8(game);
		out.profile = a_mods.parent_path() / "profiles" / FromUtf8(profile);
		std::ifstream list(out.profile / "modlist.txt");
		if (!list) {
			return std::format("Could not read {}.", Utf8(out.profile / "modlist.txt"));
		}
		for (std::string line; std::getline(list, line);) {
			if (!line.empty() && line.back() == '\r') {
				line.pop_back();
			}
			if (line.starts_with("+")) {
				out.enabled.push_back(line.substr(1));
			}
		}
		return out;
	}

	// The files the game sees: an enabled mod's loose file by priority, then Data's, then the archives
	class Vfs
	{
	public:
		Vfs(const Instance& a_instance, const std::vector<fs::path>& a_disabled)
		{
			for (const auto& mod : a_instance.bDeployed ? std::vector<std::string>() : a_instance.enabled) {
				_roots.push_back(a_instance.mods / FromUtf8(mod));
			}
			_roots.push_back(a_instance.game / "Data");
			_roots.insert(_roots.end(), a_disabled.begin(), a_disabled.end());
		}

		// The winning loose file of a path relative to Data, lowercase with backslashes
		std::optional<fs::path> Loose(const std::string& a_path)
		{
			const auto slash = a_path.rfind('\\');
			const auto dir = slash == std::string::npos ? std::string() : a_path.substr(0, slash);
			const auto name = slash == std::string::npos ? a_path : a_path.substr(slash + 1);
			for (std::size_t i = 0; i < _roots.size(); ++i) {
				const auto& listing = Listing(i, dir);
				if (const auto it = listing.find(name); it != listing.end()) {
					return it->second;
				}
			}
			return std::nullopt;
		}

		// A folder's loose files by lowercase name, each the winning copy
		std::map<std::string, fs::path> Folder(const std::string& a_dir)
		{
			std::map<std::string, fs::path> out;
			for (std::size_t i = 0; i < _roots.size(); ++i) {
				for (const auto& [name, path] : Listing(i, a_dir)) {
					out.try_emplace(name, path);
				}
			}
			return out;
		}

		// The archives in the order the game reads them, last winning: each plugin's own after the ones before it
		void OpenArchives(const std::vector<std::string>& a_loadOrder)
		{
			std::map<std::string, fs::path> found;  // lowercase file name: the winning copy
			for (std::size_t i = _roots.size(); i-- > 0;) {
				for (const auto& [name, path] : Listing(i, "")) {
					if (name.ends_with(".bsa")) {
						found[name] = path;
					}
				}
			}
			std::vector<std::string> order;
			// shortcut: the game's own archives from its ini are taken as every "skyrim - *.bsa"; a custom sResourceArchiveList is not read
			for (const auto& [name, path] : found) {
				if (name.starts_with("skyrim - ")) {
					order.push_back(name);
				}
			}
			for (const auto& plugin : a_loadOrder) {
				const auto stem = plugin.substr(0, plugin.rfind('.'));
				for (const auto& [name, path] : found) {
					if ((name == stem + ".bsa" || name.starts_with(stem + " - ")) && std::ranges::find(order, name) == order.end()) {
						order.push_back(name);
					}
				}
			}
			for (const auto& name : order) {
				if (auto archive = Bsa::Open(found[name])) {
					_archives.push_back(std::move(archive));
				}
			}
		}

		// The archive the game reads a path from when no loose file has it
		std::optional<fs::path> ArchiveOf(const std::string& a_path) const
		{
			for (auto it = _archives.rbegin(); it != _archives.rend(); ++it) {
				if ((*it)->Contains(a_path)) {
					return (*it)->GetPath();
				}
			}
			return std::nullopt;
		}

		std::optional<std::vector<char>> Read(const std::string& a_path)
		{
			if (const auto loose = Loose(a_path)) {
				return ReadFile(*loose);
			}
			for (auto it = _archives.rbegin(); it != _archives.rend(); ++it) {
				if ((*it)->Contains(a_path)) {
					return (*it)->Read(a_path);
				}
			}
			return std::nullopt;
		}

	private:
		// A folder of a root, its files by lowercase name; read once
		const std::map<std::string, fs::path>& Listing(std::size_t a_root, const std::string& a_dir)
		{
			auto [it, bNew] = _listings.try_emplace({ a_root, a_dir });
			if (bNew) {
				std::error_code ec;
				for (const auto& entry : fs::directory_iterator(_roots[a_root] / FromUtf8(a_dir), ec)) {
					if (entry.is_regular_file(ec)) {
						it->second.emplace(Lower(Utf8(entry.path().filename())), entry.path());
					}
				}
			}
			return it->second;
		}

		std::vector<fs::path> _roots;
		std::map<std::pair<std::size_t, std::string>, std::map<std::string, fs::path>> _listings;
		std::vector<std::unique_ptr<Bsa>> _archives;
	};

	// A record anywhere in the load order: its plugin's place in Records::plugins, then its id in that plugin
	using FormKey = std::uint64_t;

	// What skins are made of, from every active plugin, the last override of a record winning
	struct Records
	{
		struct Addon
		{
			std::uint32_t slots = 0;
			std::array<std::string, 2> models;  // male, female
			std::array<FormKey, 2> skins{};     // their texture sets
			std::array<FormKey, 2> swaps{};     // form lists of texture sets SPID swaps in: RSV's variants
			FormKey race = 0;
			std::vector<FormKey> races;  // the others it is made for
		};
		struct Race
		{
			FormKey skin = 0;
			std::vector<FormKey> faces;
			std::array<std::string, 2> skeletons;  // male, female
			std::array<FormKey, 2> defaultFaces{};  // male, female
			std::array<std::vector<FormKey>, 2> headParts;  // male, female
			std::string name;  // its FULL, else its editor ID
		};
		struct HeadPart
		{
			std::uint32_t type = 0;
			FormKey textures = 0;
			std::string model;
			FormKey races = 0;  // a form list
			bool bFemale = false;
		};

		std::vector<std::string> plugins{ "" };  // lowercase; 0 is none, so a FormKey of 0 is none
		std::map<FormKey, std::string> editorIds;
		std::map<FormKey, std::array<std::string, 8>> textureSets;
		std::map<FormKey, std::vector<FormKey>> armors;
		std::map<FormKey, std::string> armorNames;  // its FULL, else its editor ID
		std::set<FormKey> namedArmors;  // with a name the player sees: items, not skins
		std::map<FormKey, Addon> addons;
		std::map<FormKey, std::vector<FormKey>> formLists;
		std::map<FormKey, Race> races;
		struct Npc
		{
			std::string name;  // its FULL, else its editor ID
			FormKey race = 0;
			FormKey skin = 0;
			FormKey face = 0;  // its face texture set
			bool bFemale = false;
			std::vector<FormKey> parts;  // its head parts
		};
		std::map<FormKey, Npc> npcs;
		std::map<FormKey, HeadPart> headParts;
		std::set<std::string> mouths;  // the head parts DCMF's body types name as a mouth: lowercase editor IDs

		std::uint64_t PluginIndex(const std::string& a_name)
		{
			const auto lower = Lower(a_name);
			if (const auto it = std::ranges::find(plugins, lower); it != plugins.end()) {
				return static_cast<std::uint64_t>(it - plugins.begin());
			}
			plugins.push_back(lower);
			return plugins.size() - 1;
		}
	};

	template <class F>
	void ForFields(std::string_view a_data, F&& a_func)
	{
		std::size_t at = 0;
		std::size_t big = 0;
		while (at + 6 <= a_data.size()) {
			const auto type = a_data.substr(at, 4);
			std::size_t size = U16(a_data.data() + at + 4);
			at += 6;
			// XXXX holds the size of the field after it, too long for the field's own 16 bits
			if (big) {
				size = big;
				big = 0;
			}
			if (at + size > a_data.size()) {
				return;
			}
			if (type == "XXXX" && size >= 4) {
				big = U32(a_data.data() + at);
			} else {
				a_func(type, a_data.substr(at, size));
			}
			at += size;
		}
	}

	std::string ZString(std::string_view a_data)
	{
		return std::string(a_data.substr(0, a_data.find('\0')));
	}

	// One plugin's records of the types skins use; false when it cannot be read
	bool ReadPlugin(const std::vector<char>& a_file, const std::string& a_name, Records& a_out)
	{
		static const std::set<std::string_view> kTypes{ "TXST", "ARMO", "ARMA", "RACE", "NPC_", "HDPT", "FLST" };
		if (a_file.size() < 24 || std::memcmp(a_file.data(), "TES4", 4) != 0) {
			return false;
		}
		const std::size_t headerSize = U32(a_file.data() + 4);
		if (24 + headerSize > a_file.size()) {
			return false;
		}
		std::vector<std::uint64_t> masters;
		ForFields(std::string_view(a_file.data() + 24, headerSize), [&](std::string_view a_type, std::string_view a_data) {
			if (a_type == "MAST") {
				masters.push_back(a_out.PluginIndex(ZString(a_data)));
			}
		});
		const auto self = a_out.PluginIndex(a_name);
		const bool bLocalized = U32(a_file.data() + 8) & 0x80;  // its FULLs are string table ids
		// The top byte indexes the plugin's masters; past them, the plugin itself
		const auto key = [&](std::string_view a_data) -> FormKey {
			if (a_data.size() < 4) {
				return 0;
			}
			const auto id = U32(a_data.data());
			if (id == 0) {
				return 0;
			}
			const auto index = id >> 24;
			return ((index < masters.size() ? masters[index] : self) << 32) | (id & 0xFFFFFF);
		};

		const auto record = [&](std::string_view a_type, std::uint32_t a_id, std::string_view a_data) {
			const auto form = key(std::string_view(reinterpret_cast<const char*>(&a_id), 4));
			std::string editorId;
			if (a_type == "TXST") {
				auto& maps = a_out.textureSets[form] = {};
				ForFields(a_data, [&](std::string_view a_field, std::string_view a_value) {
					if (a_field.starts_with("TX0") && a_field[3] >= '0' && a_field[3] <= '7') {
						maps[static_cast<std::size_t>(a_field[3] - '0')] = ZString(a_value);
					} else if (a_field == "EDID") {
						editorId = ZString(a_value);
					}
				});
			} else if (a_type == "ARMO") {
				auto& addons = a_out.armors[form] = {};
				std::string name;
				bool bNamed = false;
				ForFields(a_data, [&](std::string_view a_field, std::string_view a_value) {
					if (a_field == "MODL") {
						addons.push_back(key(a_value));
					} else if (a_field == "FULL") {
						bNamed = true;
						name = bLocalized ? std::string() : ZString(a_value);
					} else if (a_field == "EDID") {
						editorId = ZString(a_value);
					}
				});
				a_out.armorNames[form] = name.empty() ? editorId : name;
				if (bNamed) {
					a_out.namedArmors.insert(form);
				} else {
					a_out.namedArmors.erase(form);
				}
			} else if (a_type == "ARMA") {
				auto& addon = a_out.addons[form] = {};
				ForFields(a_data, [&](std::string_view a_field, std::string_view a_value) {
					if ((a_field == "BOD2" || a_field == "BODT") && a_value.size() >= 4) {
						addon.slots = U32(a_value.data());
					} else if (a_field == "MOD2" || a_field == "MOD3") {
						addon.models[a_field == "MOD3"] = ZString(a_value);
					} else if (a_field == "NAM0" || a_field == "NAM1") {
						addon.skins[a_field == "NAM1"] = key(a_value);
					} else if (a_field == "NAM2" || a_field == "NAM3") {
						addon.swaps[a_field == "NAM3"] = key(a_value);
					} else if (a_field == "RNAM") {
						addon.race = key(a_value);
					} else if (a_field == "MODL") {
						addon.races.push_back(key(a_value));
					} else if (a_field == "EDID") {
						editorId = ZString(a_value);
					}
				});
			} else if (a_type == "RACE") {
				auto& race = a_out.races[form] = {};
				std::size_t sex = 0;  // MNAM and FNAM mark whose ANAM follows
				ForFields(a_data, [&](std::string_view a_field, std::string_view a_value) {
					if (a_field == "WNAM") {
						race.skin = key(a_value);
					} else if (a_field == "MNAM" || a_field == "FNAM") {
						sex = a_field == "FNAM";
					} else if (a_field == "ANAM") {
						race.skeletons[sex] = ZString(a_value);
					} else if (a_field == "HEAD" && a_value.size() >= 4) {
						race.headParts[sex].push_back(key(a_value));
					} else if (a_field == "DFTM" || a_field == "DFTF" || a_field == "FTSM" || a_field == "FTSF") {
						for (std::size_t at = 0; at + 4 <= a_value.size(); at += 4) {
							race.faces.push_back(key(a_value.substr(at, 4)));
						}
						if ((a_field == "DFTM" || a_field == "DFTF") && a_value.size() >= 4) {
							race.defaultFaces[a_field == "DFTF"] = key(a_value.substr(0, 4));
						}
					} else if (a_field == "FULL" && !bLocalized) {
						race.name = ZString(a_value);
					} else if (a_field == "EDID") {
						editorId = ZString(a_value);
					}
				});
				if (race.name.empty()) {
					race.name = editorId;
				}
			} else if (a_type == "FLST") {
				auto& list = a_out.formLists[form] = {};
				ForFields(a_data, [&](std::string_view a_field, std::string_view a_value) {
					if (a_field == "LNAM") {
						list.push_back(key(a_value));
					} else if (a_field == "EDID") {
						editorId = ZString(a_value);
					}
				});
			} else if (a_type == "NPC_") {
				auto& npc = a_out.npcs[form] = {};
				ForFields(a_data, [&](std::string_view a_field, std::string_view a_value) {
					if (a_field == "WNAM") {
						npc.skin = key(a_value);
					} else if (a_field == "FTST") {
						npc.face = key(a_value);
					} else if (a_field == "RNAM") {
						npc.race = key(a_value);
					} else if (a_field == "PNAM") {
						npc.parts.push_back(key(a_value));
					} else if (a_field == "ACBS" && a_value.size() >= 4) {
						npc.bFemale = U32(a_value.data()) & 1;
					} else if (a_field == "FULL" && !bLocalized) {
						npc.name = ZString(a_value);
					} else if (a_field == "EDID") {
						editorId = ZString(a_value);
					}
				});
				if (npc.name.empty()) {
					npc.name = editorId;
				}
			} else if (a_type == "HDPT") {
				auto& part = a_out.headParts[form] = {};
				ForFields(a_data, [&](std::string_view a_field, std::string_view a_value) {
					if (a_field == "PNAM" && a_value.size() >= 4) {
						part.type = U32(a_value.data());
					} else if (a_field == "TNAM") {
						part.textures = key(a_value);
					} else if (a_field == "MODL") {
						part.model = ZString(a_value);
					} else if (a_field == "RNAM") {
						part.races = key(a_value);
					} else if (a_field == "DATA" && !a_value.empty()) {
						part.bFemale = (a_value[0] & 0x6) == 0x4;  // 2 male, 4 female
					} else if (a_field == "EDID") {
						editorId = ZString(a_value);
					}
				});
			}
			if (!editorId.empty()) {
				a_out.editorIds[form] = editorId;
			}
		};

		// Groups hold records and groups; a record's data may be zlib-compressed behind its decompressed size
		std::vector<std::pair<std::size_t, std::size_t>> pending{ { 24 + headerSize, a_file.size() } };
		std::vector<char> inflated;
		while (!pending.empty()) {
			auto [at, end] = pending.back();
			pending.pop_back();
			while (at + 24 <= end) {
				const char* header = a_file.data() + at;
				const std::size_t size = U32(header + 4);
				if (std::memcmp(header, "GRUP", 4) == 0) {
					if (size < 24 || at + size > end) {
						return false;
					}
					// A top group is labelled with its record type: the others are skipped whole
					const bool bTop = U32(header + 12) == 0;
					if (!bTop || kTypes.contains(std::string_view(header + 8, 4))) {
						pending.emplace_back(at + 24, at + size);
					}
					at += size;
					continue;
				}
				if (at + 24 + size > end) {
					return false;
				}
				const std::string_view type(header, 4);
				if (kTypes.contains(type)) {
					std::string_view data(header + 24, size);
					if ((U32(header + 8) & 0x40000) && size >= 4) {
						uLongf length = U32(header + 24);
						inflated.resize(length);
						if (uncompress(reinterpret_cast<Bytef*>(inflated.data()), &length, reinterpret_cast<const Bytef*>(header + 28), static_cast<uLong>(size - 4)) != Z_OK) {
							return false;
						}
						data = std::string_view(inflated.data(), length);
					}
					record(type, U32(header + 12), data);
				}
				at += 24 + size;
			}
		}
		return true;
	}

	// The plugins the game loads, in order: the base game and DLC, Skyrim.ccc's, then plugins.txt's active ones
	std::vector<std::string> LoadOrder(const Instance& a_instance, Vfs& a_vfs)
	{
		std::vector<std::string> out;
		const auto add = [&](const std::string& a_name) {
			if (!a_name.empty() && a_vfs.Loose(Lower(a_name)) && std::ranges::find(out, Lower(a_name)) == out.end()) {
				out.push_back(Lower(a_name));
			}
		};
		for (const auto* name : { "Skyrim.esm", "Update.esm", "Dawnguard.esm", "HearthFires.esm", "Dragonborn.esm" }) {
			add(name);
		}
		std::ifstream ccc(a_instance.game / "Skyrim.ccc");
		for (std::string line; std::getline(ccc, line);) {
			std::erase(line, '\r');
			add(line);
		}
		std::ifstream plugins(a_instance.profile / "plugins.txt");
		for (std::string line; std::getline(plugins, line);) {
			std::erase(line, '\r');
			if (line.starts_with("*")) {
				add(line.substr(1));
			}
		}
		return out;
	}

	// The shaders a part's skin shapes are drawn with, as DCMF finds them: the face FaceGen (4), the mouth default (0) or environment map (1), the rest the skin tint (5)
	std::vector<std::uint32_t> ShadersOf(int a_part)
	{
		return a_part == kHead ? std::vector<std::uint32_t>{ 4 } : a_part == kMouth ? std::vector<std::uint32_t>{ 0, 1 } : std::vector<std::uint32_t>{ 5 };
	}

	// The texture sets of a mesh's shapes drawn with one of a_shaders (4 FaceGen, 5 skin tint), slot by slot
	std::vector<std::vector<std::string>> NifTextures(const std::vector<char>& a_nif, const std::vector<std::uint32_t>& a_shaders)
	{
		std::size_t at = 0;
		bool bOk = true;
		const auto need = [&](std::size_t a_count) {
			bOk = bOk && at + a_count <= a_nif.size();
			return bOk;
		};
		const auto u8 = [&]() -> std::uint32_t { return need(1) ? static_cast<unsigned char>(a_nif[at++]) : 0; };
		const auto u16 = [&]() -> std::uint32_t { return need(2) ? (at += 2, U16(a_nif.data() + at - 2)) : 0; };
		const auto u32 = [&]() -> std::uint32_t { return need(4) ? (at += 4, U32(a_nif.data() + at - 4)) : 0; };
		const auto sized = [&]() -> std::string {
			const auto length = u32();
			return need(length) ? (at += length, std::string(a_nif.data() + at - length, length)) : std::string();
		};
		const auto line = std::string_view(a_nif.data(), std::min<std::size_t>(a_nif.size(), 64));
		if (!line.starts_with("Gamebryo File Format, Version 20.2.0.7\n")) {
			return {};
		}
		at = 39;
		if (u32() != 0x14020007 || u8() != 1) {
			return {};
		}
		u32();  // user version
		const auto blocks = u32();
		u32();  // Bethesda stream version
		for (int i = 0; i < 3; ++i) {
			const auto length = u8();
			need(length);
			at += length;
		}
		std::vector<std::string> types(u16());
		for (auto& type : types) {
			type = sized();
		}
		std::vector<std::uint32_t> typeOf(blocks);
		for (auto& type : typeOf) {
			type = u16();
		}
		std::vector<std::uint32_t> sizes(blocks);
		for (auto& size : sizes) {
			size = u32();
		}
		const auto strings = u32();
		u32();  // longest string
		for (std::uint32_t i = 0; i < strings && bOk; ++i) {
			sized();
		}
		const auto groups = u32();
		need(std::size_t(groups) * 4);
		at += std::size_t(groups) * 4;
		if (!bOk) {
			return {};
		}

		std::vector<std::size_t> starts(blocks);
		for (std::uint32_t i = 0; i < blocks; ++i) {
			starts[i] = at;
			at += sizes[i];
		}
		if (at > a_nif.size()) {
			return {};
		}
		std::vector<std::vector<std::string>> out;
		for (std::uint32_t i = 0; i < blocks; ++i) {
			if (typeOf[i] >= types.size() || types[typeOf[i]] != "BSLightingShaderProperty") {
				continue;
			}
			// Shader type, name, extra data refs, controller, flags, UV offset and scale, then the texture set
			at = starts[i];
			const auto shader = u32();
			u32();
			const auto extra = u32();
			need(std::size_t(extra) * 4);
			at += std::size_t(extra) * 4 + 4;
			const auto flags = u32();
			at += 4 + 16;
			const auto set = u32();
			// A skin tint shape without the FaceGen RGB tint flag takes no skin tone, so DCMF's skin never reaches it: 3BA's genitals
			const bool bTinted = shader != 5 || (flags & (1u << 21));
			if (!bOk || !bTinted || std::ranges::find(a_shaders, shader) == a_shaders.end() || set >= blocks || types[typeOf[set]] != "BSShaderTextureSet") {
				bOk = true;
				continue;
			}
			at = starts[set];
			std::vector<std::string> textures(u32());
			for (auto& texture : textures) {
				texture = sized();
			}
			if (bOk) {
				out.push_back(std::move(textures));
			}
			bOk = true;
		}
		return out;
	}

	// Every skin texture the records name: its part and map, and what names it
	struct Known
	{
		std::vector<std::pair<int, int>> slots;
		std::set<std::uint64_t> plugins;  // the plugins whose texture sets name it
		std::map<int, std::string> meshes;  // a mesh for each part it is, under Data: what the preview draws it on
	};
	using KnownTextures = std::unordered_map<std::string, Known>;

	// A head part that is a mouth: the game gives it no type of its own, so its editor ID says
	bool IsMouth(const Records& a_records, FormKey a_part)
	{
		const auto id = a_records.editorIds.find(a_part);
		return a_records.headParts.contains(a_part) && id != a_records.editorIds.end() && a_records.mouths.contains(Lower(id->second));
	}

	// An NPC with a skin armor of its own, not its race's
	bool HasOwnSkin(const Records& a_records, const Records::Npc& a_npc)
	{
		const auto race = a_records.races.find(a_npc.race);
		return a_npc.skin && (race == a_records.races.end() || race->second.skin != a_npc.skin);
	}

	// The face the game draws for an NPC, relative to Meshes: FaceGen's, named by the plugin that made the NPC and its id there
	std::string FaceGenPath(const Records& a_records, FormKey a_npc)
	{
		return std::format("actors\\character\\facegendata\\facegeom\\{}\\{:08x}.nif", a_records.plugins[a_npc >> 32], a_npc & 0xFFFFFF);
	}

	struct Gatherer
	{
		const Records& records;
		Vfs& vfs;
		KnownTextures out;
		std::map<std::string, std::vector<std::vector<std::string>>> nifs;
		int unreadable = 0;

		void Texture(const std::string& a_path, int a_part, int a_map)
		{
			if (a_path.empty()) {
				return;
			}
			auto& known = out[Normalize(a_path, "textures\\")];
			if (std::ranges::find(known.slots, std::pair{ a_part, a_map }) == known.slots.end()) {
				known.slots.emplace_back(a_part, a_map);
			}
		}

		// A texture set's maps: TX00 diffuse, TX01 normal, TX03 subsurface, TX07 specular
		void TextureSet(FormKey a_set, int a_part, const std::string& a_model = {})
		{
			const auto it = records.textureSets.find(a_set);
			if (it == records.textureSets.end()) {
				return;
			}
			for (const auto slot : { 0, 1, 3, 7 }) {
				if (!a_model.empty() && !it->second[slot].empty()) {
					out[Normalize(it->second[slot], "textures\\")].meshes.try_emplace(a_part, "meshes\\" + Normalize(a_model, "meshes\\"));
				}
			}
			for (const auto slot : { 0, 1, 3, 7 }) {
				if (!it->second[slot].empty()) {
					out[Normalize(it->second[slot], "textures\\")].plugins.insert(a_set >> 32);
				}
			}
			Texture(it->second[0], a_part, kDiffuse);
			Texture(it->second[1], a_part, kNormal);
			Texture(it->second[3], a_part, kSubsurface);
			Texture(it->second[7], a_part, kSpecular);
		}

		// A mesh's skin shapes' texture sets, each texture counted once a mesh: 0 diffuse, 1 normal, 2 subsurface, 7 specular
		void Mesh(const std::string& a_model, const std::vector<int>& a_parts, const std::vector<std::uint32_t>& a_shaders, bool a_bNamed = true)
		{
			if (a_model.empty()) {
				return;
			}
			const auto path = "meshes\\" + Normalize(a_model, "meshes\\");
			auto [it, bNew] = nifs.try_emplace(path);
			if (bNew) {
				if (const auto bytes = vfs.Read(path)) {
					it->second = NifTextures(*bytes, a_shaders);
				} else if (a_bNamed) {
					++unreadable;
				}
			}
			std::set<std::tuple<std::string, int, int>> named;
			for (const auto& textures : it->second) {
				const auto at = [&](std::size_t a_slot) { return a_slot < textures.size() ? textures[a_slot] : std::string(); };
				for (const int part : a_parts) {
					for (const auto slot : { 0, 1, 2, 7 }) {
						if (!at(slot).empty()) {
							out[Normalize(at(slot), "textures\\")].meshes.try_emplace(part, path);
						}
					}
					for (const auto [slot, map] : { std::pair{ 0, kDiffuse }, std::pair{ 1, kNormal }, std::pair{ 2, kSubsurface }, std::pair{ 7, kSpecular } }) {
						if (static_cast<std::size_t>(slot) < textures.size() && named.emplace(Lower(textures[static_cast<std::size_t>(slot)]), part, map).second) {
							Texture(textures[static_cast<std::size_t>(slot)], part, map);
						}
					}
				}
			}
		}

		// The skin parts an addon's biped slots cover: 32 body, 33 hands, 37 feet, 40 tail, 52 where SOS and TNG put the penis
		static std::vector<int> PartsOf(std::uint32_t a_slots)
		{
			std::vector<int> out;
			for (const auto [bit, part] : { std::pair{ 2, kBody }, std::pair{ 3, kHands }, std::pair{ 7, kFeet }, std::pair{ 10, kTail }, std::pair{ 22, kPenis } }) {
				if (a_slots & (1u << bit)) {
					out.push_back(part);
				}
			}
			return out;
		}

		void Skin(FormKey a_armor)
		{
			const auto armor = records.armors.find(a_armor);
			if (armor == records.armors.end()) {
				return;
			}
			for (const auto addonKey : armor->second) {
				const auto addon = records.addons.find(addonKey);
				if (addon == records.addons.end()) {
					continue;
				}
				const auto parts = PartsOf(addon->second.slots);
				for (const auto& model : addon->second.models) {
					Mesh(model, parts, { 5 });
				}
			}
		}

		void Run()
		{
			for (const auto& [form, race] : records.races) {
				Skin(race.skin);
				for (const auto face : race.faces) {
					TextureSet(face, kHead);
				}
			}
			for (const auto& [form, npc] : records.npcs) {
				Skin(npc.skin);
				TextureSet(npc.face, kHead);
				for (const auto part : npc.parts) {
					if (IsMouth(records, part)) {
						TextureSet(records.headParts.at(part).textures, kMouth);
					}
				}
				// No record names an NPC's FaceGen mesh, so a missing one is no fault
				if (HasOwnSkin(records, npc)) {
					Mesh(FaceGenPath(records, form), { kHead }, { 4 }, false);
				}
			}
			// Any addon's own skin texture sets, and the meshes of what SOS and TNG put in slot 52
			for (const auto& [form, addon] : records.addons) {
				const auto parts = PartsOf(addon.slots);
				for (std::size_t sex = 0; sex < 2; ++sex) {
					for (const int part : parts) {
						TextureSet(addon.skins[sex], part, addon.models[sex]);
					}
					if (const auto list = records.formLists.find(addon.swaps[sex]); list != records.formLists.end()) {
						for (const auto set : list->second) {
							for (const int part : parts) {
								TextureSet(set, part, addon.models[sex]);
							}
						}
					}
				}
				if (addon.slots & (1u << 22)) {
					for (const auto& model : addon.models) {
						Mesh(model, { kPenis }, { 5 });
					}
				}
			}
			// Face and mouth head parts: their texture set and their mesh's shapes
			for (const auto& [form, part] : records.headParts) {
				if (part.type == 1) {
					TextureSet(part.textures, kHead, part.model);
					Mesh(part.model, { kHead }, ShadersOf(kHead));
				} else if (IsMouth(records, form)) {
					// Races list their mouths, NPCs do not: every mouth head part, its textures in its mesh
					TextureSet(part.textures, kMouth, part.model);
					Mesh(part.model, { kMouth }, ShadersOf(kMouth));
				}
			}
			// A penis mesh's patch of body wears the body's texture: a texture that is the body's is not the penis's
			for (auto& [path, known] : out) {
				if (std::ranges::any_of(known.slots, [](const auto& a_slot) { return a_slot.first == kBody; })) {
					std::erase_if(known.slots, [](const auto& a_slot) { return a_slot.first == kPenis; });
				}
			}
		}
	};

	// Where a pack's texture comes from: a loose file, or an archive's entry
	struct Source
	{
		fs::path loose;
		const Bsa* archive = nullptr;
		std::string entry;  // its path in the game's Data folder, loose or archived

		bool bInPlace = false;  // the file the game shows at its path, so the pack names that path rather than a copy

		bool Empty() const { return loose.empty() && !archive; }
		std::string FileName() const { return loose.empty() ? entry.substr(entry.rfind('\\') + 1) : Utf8(loose.filename()); }
	};

	// One mod's skin of one kind: each part's maps as the files found, empty where none
	struct Replacer
	{
		std::string mod;     // the MO2 folder, as shown
		std::string id;      // the same on every setup: see IdOf
		std::string kind;
		std::string folder;  // under textures\DCMF\Skins
		std::string title;   // the mod's Nexus title, else its folder
		bool bDefault = false;  // the mod whose plugin names its textures, not a replacer of them
		std::array<std::array<Source, kMaps.size()>, kParts.size()> files;
		bool bChecked = true;
		std::string entry;  // the TNG entry, the armor whose genitals wear it; empty for others
		bool bNpc = false;  // one NPC's skin, its files from several folders: packed under their own paths
		std::array<std::string, kParts.size()> meshes;  // the mesh each part shows on, under Data, for the preview
		std::string type;      // what made its skin: Race, NPC, Armor, Variant, Head or Mouth
		bool bVariant = false;  // a swap list's texture set: its files stay at their paths
	};

	// A skin's maps by path under Textures, per part
	using Maps = std::array<std::string, kMaps.size()>;
	using Paths = std::array<Maps, kParts.size()>;

	// A skin as records make it: each part's maps, and the mesh each part shows on
	struct Skin
	{
		std::string kind;  // its name, from its records
		std::string type;  // what made it: Race, NPC, Armor, Variant, Head or Mouth
		std::string prefix;  // before its name, as the armor before its race
		std::string suffix;  // after the names, as the sex
		Paths paths;
		std::array<std::string, kParts.size()> meshes;
		std::string entry;  // the TNG entry: the armor whose genitals wear it
		bool bNpc = false;
		bool bVariant = false;
		std::set<std::string> own;  // an NPC's paths no race names
	};

	// A name as a folder: no spaces, nothing Windows refuses in a path
	std::string FolderName(std::string a_name)
	{
		std::ranges::replace_if(a_name, [](char a_c) { return std::string_view("<>:\"/\\|?*").find(a_c) != std::string_view::npos; }, '_');
		return NoSpaces(std::move(a_name));
	}

	// One name per Nexus file: its mod ID and the file's title from the archive MO2 installed, "<title>-<modid>-<version>-<time>.7z"
	// or "<title> <modid> <n> <time> <code>.zip"; a mod without that metadata is its folder name
	std::string IdOf(const fs::path& a_modFolder, std::string* a_title = nullptr)
	{
		if (a_title) {
			*a_title = Utf8(a_modFolder.filename());
		}
		std::ifstream meta(a_modFolder / "meta.ini");
		std::string modId;
		std::string archive;
		for (std::string line; std::getline(meta, line);) {
			if (!line.empty() && line.back() == '\r') {
				line.pop_back();
			}
			if (line.starts_with("modid=")) {
				modId = line.substr(6);
			} else if (line.starts_with("installationFile=")) {
				archive = Utf8(FromUtf8(line.substr(17)).stem());
			}
		}
		// Vortex keeps no meta.ini: its folder is named after the archive, the mod ID the first all-digit part after the title
		if (modId.empty() && archive.empty()) {
			archive = Utf8(a_modFolder.filename());
			std::vector<std::string> parts;
			for (std::size_t at = 0, dash = 0; dash != std::string::npos; at = dash + 1) {
				dash = archive.find('-', at);
				parts.push_back(archive.substr(at, dash == std::string::npos ? std::string::npos : dash - at));
			}
			for (std::size_t i = 1; i + 2 < parts.size() && modId.empty(); ++i) {
				if (!parts[i].empty() && parts[i].find_first_not_of("0123456789") == std::string::npos) {
					modId = parts[i];
				}
			}
		}
		if (modId.empty() || modId.find_first_not_of("0123456789") != std::string::npos || std::stoll(modId) <= 0 || archive.empty()) {
			return NoSpaces(Utf8(a_modFolder.filename()));
		}
		auto title = archive;
		if (const auto at = archive.find("-" + modId + "-"); at != std::string::npos) {
			title = archive.substr(0, at);
		} else if (const auto spaced = archive.find(" " + modId + " "); spaced != std::string::npos) {
			title = archive.substr(0, spaced);
		}
		if (a_title) {
			*a_title = title;
		}
		return modId + "_" + NoSpaces(title);
	}

	// A set's name in DCMF: "<kind> - Default" for the original, "<kind> - <mod>" for a replacer of it; an NPC's and a TNG entry's own name
	std::string SetName(const Replacer& a_replacer)
	{
		const auto by = a_replacer.bDefault ? std::string() : " - " + a_replacer.title;
		if (a_replacer.bNpc) {
			return "NPC - " + a_replacer.kind + " Skin" + by;
		}
		if (!a_replacer.entry.empty()) {
			return "TNG - " + a_replacer.entry + by;
		}
		return a_replacer.kind + " - " + (a_replacer.bDefault ? "Default" : a_replacer.title);
	}

	// What a scan found, and the archives its rows read from
	struct ScanResult
	{
		std::vector<Replacer> rows;
		std::vector<std::unique_ptr<Bsa>> archives;
		std::unique_ptr<Vfs> vfs;  // the game's files as the scan saw them, for the preview
		KnownTextures textures;
		std::map<std::string, std::string> skeletons;  // each mesh's race's skeleton, both under Data
		std::map<std::string, std::string> fallbacks;  // an addon's mesh to its race's own of the part and sex, for when it is not installed
		std::string error;
		int known = 0;
		int unreadable = 0;
	};

	// Every mod's files the records name as skin textures, loose or in its archives; the game folder's own archives when a_bVanilla
	// How far a scan has got, from 0 to 1, and what it is doing
	using Progress = std::function<void(float, const char*)>;

	ScanResult Scan(const fs::path& a_mods, bool a_bDisabled, bool a_bVanilla, bool a_bRsv, const Progress& a_progress)
	{
		ScanResult result;
		auto instance = ReadInstance(a_mods);
		if (const auto* error = std::get_if<std::string>(&instance)) {
			result.error = *error;
			return result;
		}
		const auto& mo2 = std::get<Instance>(instance);
		std::set<std::string> enabled(mo2.enabled.begin(), mo2.enabled.end());
		std::vector<fs::path> disabled;
		std::error_code ec;
		for (const auto& entry : fs::directory_iterator(a_mods, ec)) {
			if (!entry.is_directory(ec) || enabled.contains(Utf8(entry.path().filename()))) {
				continue;
			}
			// RSV gives its skins through SPID by swap lists, so a mod whose plugin has them is read enabled or not
			const auto bRsv = a_bRsv && std::ranges::any_of(fs::directory_iterator(entry.path(), ec), [](const auto& a_file) {
				const auto extension = Lower(Utf8(a_file.path().extension()));
				if (extension != ".esp" && extension != ".esm" && extension != ".esl") {
					return false;
				}
				Records own;
				const auto bytes = ReadFile(a_file.path());
				return bytes && ReadPlugin(*bytes, Lower(Utf8(a_file.path().filename())), own) &&
				       std::ranges::any_of(own.addons, [](const auto& a_addon) { return a_addon.second.swaps[0] || a_addon.second.swaps[1]; });
			});
			if (a_bDisabled || bRsv) {
				disabled.push_back(entry.path());
			}
		}
		result.vfs = std::make_unique<Vfs>(mo2, disabled);
		auto& vfs = *result.vfs;
		auto order = LoadOrder(mo2, vfs);
		// A disabled mod's plugins after the load order: an RSV patch's textures mean nothing without RSV's records
		for (const auto& mod : disabled) {
			for (const auto& file : fs::directory_iterator(mod, ec)) {
				const auto name = Lower(Utf8(file.path().filename()));
				if ((name.ends_with(".esp") || name.ends_with(".esm") || name.ends_with(".esl")) && std::ranges::find(order, name) == order.end()) {
					order.push_back(name);
				}
			}
		}
		Records records;
		for (const auto& plugin : order) {
			a_progress(0.3f * static_cast<float>(&plugin - order.data()) / static_cast<float>(order.size()), "Reading plugins");
			const auto path = vfs.Loose(plugin);
			const auto bytes = path ? ReadFile(*path) : std::nullopt;
			if (!bytes || !ReadPlugin(*bytes, plugin, records)) {
				++result.unreadable;
			}
		}
		for (const auto& [name, path] : vfs.Folder("skse\\plugins\\dcmf")) {
			const auto bytes = name.ends_with(".bodytypes.json") ? ReadFile(path) : std::nullopt;
			rapidjson::Document doc;
			if (!bytes || doc.Parse(bytes->data(), bytes->size()).HasParseError() || !doc.IsObject() || !doc.HasMember("heads") || !doc["heads"].IsArray()) {
				continue;
			}
			for (const auto& head : doc["heads"].GetArray()) {
				if (!head.IsObject()) {
					continue;
				}
				if (const auto mouth = head.FindMember("mouth"); mouth != head.MemberEnd() && mouth->value.IsArray()) {
					for (const auto& id : mouth->value.GetArray()) {
						if (id.IsString()) {
							records.mouths.insert(Lower(id.GetString()));
						}
					}
				}
			}
		}
		vfs.OpenArchives(order);
		Gatherer gatherer{ records, vfs };
		a_progress(0.3f, "Reading meshes");
		gatherer.Run();
		result.known = static_cast<int>(gatherer.out.size());
		result.unreadable += gatherer.unreadable;
		const auto& known = gatherer.out;

		// The folders that hold a known texture, and every folder above them: a mod's other folders are not walked
		std::set<std::string> folders{ "" };
		for (const auto& [path, entry] : known) {
			for (auto slash = path.find('\\'); slash != std::string::npos; slash = path.find('\\', slash + 1)) {
				folders.insert(path.substr(0, slash));
			}
		}

		// The skins the records make, each a row wherever a mod has a file of it; in this order, an earlier one keeps a file set a later one shares
		const auto meshPath = [](const std::string& a_model) { return a_model.empty() ? std::string() : "meshes\\" + Normalize(a_model, "meshes\\"); };
		const auto mapsOf = [&](FormKey a_set) {
			Maps out;
			if (const auto it = records.textureSets.find(a_set); it != records.textureSets.end()) {
				for (const auto [map, slot] : { std::pair{ kDiffuse, 0 }, std::pair{ kNormal, 1 }, std::pair{ kSpecular, 7 }, std::pair{ kSubsurface, 3 } }) {
					out[map] = Normalize(it->second[slot], "textures\\");
				}
			}
			return out;
		};
		// A mesh's first skin shape's maps, as the gatherer read them
		const auto meshMapsOf = [&](const std::string& a_model) {
			Maps out;
			if (const auto nif = a_model.empty() ? gatherer.nifs.end() : gatherer.nifs.find(meshPath(a_model)); nif != gatherer.nifs.end() && !nif->second.empty()) {
				const auto& slots = nif->second.front();
				for (const auto [map, slot] : { std::pair{ kDiffuse, 0 }, std::pair{ kNormal, 1 }, std::pair{ kSpecular, 7 }, std::pair{ kSubsurface, 2 } }) {
					if (static_cast<std::size_t>(slot) < slots.size()) {
						out[map] = Normalize(slots[slot], "textures\\");
					}
				}
			}
			return out;
		};
		const auto sexWord = [](std::size_t a_sex) { return std::string(a_sex ? "Female" : "Male"); };
		const auto editorId = [&](FormKey a_form) {
			const auto it = records.editorIds.find(a_form);
			return it != records.editorIds.end() ? it->second : std::format("{:08X}", a_form & 0xFFFFFF);
		};
		const auto bForRace = [](const Records::Addon& a_addon, FormKey a_race) { return a_addon.race == a_race || std::ranges::find(a_addon.races, a_race) != a_addon.races.end(); };
		std::vector<Skin> skins;
		std::vector<std::vector<std::pair<std::string, std::string>>> names;  // each skin's records' names, after their prefix
		std::map<std::pair<std::string, Paths>, std::size_t> made;  // by type and paths: a skin several records make is one, named for them all
		const auto add = [&](Skin a_skin) {
			if (std::ranges::none_of(a_skin.paths, [](const Maps& a_maps) { return std::ranges::any_of(a_maps, [](const std::string& a_path) { return !a_path.empty(); }); })) {
				return;
			}
			const auto [it, bNew] = made.try_emplace({ a_skin.type, a_skin.paths }, skins.size());
			if (!bNew) {
				if (auto& known = names[it->second]; std::ranges::find(known, std::pair{ a_skin.prefix, a_skin.kind }) == known.end()) {
					known.emplace_back(a_skin.prefix, a_skin.kind);
				}
				return;
			}
			names.push_back({ { a_skin.prefix, a_skin.kind } });
			skins.push_back(std::move(a_skin));
		};
		const auto head = [&](const std::vector<FormKey>& a_parts) {
			const auto face = std::ranges::find_if(a_parts, [&](FormKey a_part) { return records.headParts.contains(a_part) && records.headParts.at(a_part).type == 1; });
			return face != a_parts.end() ? meshPath(records.headParts.at(*face).model) : std::string();
		};

		// NPCs with a skin of their own, not their race's: each part's maps as their records name them; a row only where the mod has a path no race names
		std::set<std::string> raceTextures;
		const auto raceSet = [&](FormKey a_set) {
			if (const auto it = records.textureSets.find(a_set); it != records.textureSets.end()) {
				for (const auto& path : it->second) {
					raceTextures.insert(Normalize(path, "textures\\"));
				}
			}
		};
		for (const auto& [form, race] : records.races) {
			for (const auto face : race.faces) {
				raceSet(face);
			}
			if (const auto armor = records.armors.find(race.skin); armor != records.armors.end()) {
				for (const auto addon : armor->second) {
					if (const auto it = records.addons.find(addon); it != records.addons.end()) {
						raceSet(it->second.skins[0]);
						raceSet(it->second.skins[1]);
					}
				}
			}
		}
		for (const auto& [form, npc] : records.npcs) {
			if (!HasOwnSkin(records, npc)) {
				continue;
			}
			Skin skin{ .kind = npc.name, .type = "NPC", .bNpc = true };
			const auto set = [&](FormKey a_set, int a_part) {
				const auto maps = mapsOf(a_set);
				for (std::size_t map = 0; map < maps.size(); ++map) {
					if (!maps[map].empty()) {
						skin.paths[a_part][map] = maps[map];
					}
				}
			};
			if (const auto armor = records.armors.find(npc.skin); armor != records.armors.end()) {
				for (const auto addon : armor->second) {
					if (const auto it = records.addons.find(addon); it != records.addons.end() && bForRace(it->second, npc.race)) {
						for (const int part : Gatherer::PartsOf(it->second.slots)) {
							set(it->second.skins[npc.bFemale], part);
							skin.meshes[part] = meshPath(it->second.models[npc.bFemale]);
						}
					}
				}
			}
			// The face texture set over the face head part's, as the game draws it
			for (const auto part : npc.parts) {
				if (const auto it = records.headParts.find(part); it != records.headParts.end() && it->second.type == 1 && !npc.face) {
					set(it->second.textures, kHead);
				} else if (IsMouth(records, part)) {
					set(records.headParts.at(part).textures, kMouth);
					skin.meshes[kMouth] = meshPath(records.headParts.at(part).model);
				}
			}
			set(npc.face, kHead);
			// What the game draws for its face: its FaceGen mesh's face shape, over its records
			if (const auto nif = gatherer.nifs.find("meshes\\" + FaceGenPath(records, form)); nif != gatherer.nifs.end()) {
				if (const auto face = std::ranges::find_if(nif->second, [](const auto& a_slots) { return !a_slots.empty() && !a_slots[0].empty(); }); face != nif->second.end()) {
					skin.meshes[kHead] = nif->first;
					skin.paths[kHead] = {};
					for (const auto [map, slot] : { std::pair{ kDiffuse, 0 }, std::pair{ kNormal, 1 }, std::pair{ kSpecular, 7 }, std::pair{ kSubsurface, 2 } }) {
						if (static_cast<std::size_t>(slot) < face->size() && !(*face)[slot].empty()) {
							skin.paths[kHead][map] = Normalize((*face)[slot], "textures\\");
						}
					}
				}
			}
			for (const auto& part : skin.paths) {
				for (const auto& path : part) {
					if (!path.empty() && !raceTextures.contains(path)) {
						skin.own.insert(path);
					}
				}
			}
			add(std::move(skin));
		}

		// Each race's skin by sex: the first of its skin armor's addons made for the race, per part, as the game picks, and its default face
		std::set<FormKey> raceArmors;
		std::map<std::string, int> raceNames;  // how many races go by each name: one shared is told apart by editor ID
		for (const auto& [form, race] : records.races) {
			++raceNames[race.name];
		}
		for (const auto& [form, race] : records.races) {
			raceArmors.insert(race.skin);
			const auto armor = records.armors.find(race.skin);
			for (std::size_t sex = 0; sex < 2; ++sex) {
				Skin skin{ .kind = raceNames[race.name] > 1 ? editorId(form) : race.name, .type = "Race", .suffix = sexWord(sex) };
				std::set<int> done;
				for (const auto addonKey : armor != records.armors.end() ? armor->second : std::vector<FormKey>{}) {
					const auto addon = records.addons.find(addonKey);
					if (addon == records.addons.end() || !bForRace(addon->second, form)) {
						continue;
					}
					for (const int part : Gatherer::PartsOf(addon->second.slots)) {
						if (done.insert(part).second) {
							skin.paths[part] = addon->second.skins[sex] ? mapsOf(addon->second.skins[sex]) : meshMapsOf(addon->second.models[sex]);
							skin.meshes[part] = meshPath(addon->second.models[sex]);
						}
					}
				}
				skin.paths[kHead] = mapsOf(race.defaultFaces[sex]);
				skin.meshes[kHead] = head(race.headParts[sex]);
				add(std::move(skin));
			}
		}

		// Any other armor whose addons name a skin texture set, or put a mesh in slot 52, and that is no item: unnamed, or genitals alone. One skin per
		// armor and sex, the first addon per part for a race as the game picks; the race named only where the armor's races differ
		for (const auto& [form, addonKeys] : records.armors) {
			if (raceArmors.contains(form)) {
				continue;
			}
			std::map<FormKey, std::vector<const Records::Addon*>> byRace;
			bool bSkin = false;
			bool bGenitals = true;
			for (const auto addonKey : addonKeys) {
				if (const auto addon = records.addons.find(addonKey); addon != records.addons.end() && !Gatherer::PartsOf(addon->second.slots).empty()) {
					byRace[addon->second.race].push_back(&addon->second);
					bSkin |= addon->second.skins[0] || addon->second.skins[1] || (addon->second.slots & (1u << 22));
					bGenitals &= addon->second.slots == (1u << 22);
				}
			}
			if (!bSkin || (records.namedArmors.contains(form) && !bGenitals)) {
				continue;
			}
			const auto name = records.armorNames[form];
			for (std::size_t sex = 0; sex < 2; ++sex) {
				std::vector<std::pair<FormKey, Skin>> perRace;
				for (const auto& [race, addons] : byRace) {
					Skin skin{ .kind = name, .type = "Armor", .suffix = sexWord(sex) };
					std::set<int> done;
					for (const auto* addon : addons) {
						for (const int part : Gatherer::PartsOf(addon->slots)) {
							if (done.insert(part).second) {
								skin.paths[part] = addon->skins[sex] ? mapsOf(addon->skins[sex]) : part == kPenis ? meshMapsOf(addon->models[sex]) : Maps{};
								skin.meshes[part] = meshPath(addon->models[sex]);
							}
						}
					}
					if (std::ranges::any_of(skin.paths[kPenis], [](const std::string& a_path) { return !a_path.empty(); })) {
						skin.entry = name;
					}
					perRace.emplace_back(race, std::move(skin));
				}
				const bool bSame = std::ranges::all_of(perRace, [&](const auto& a_skin) { return a_skin.second.paths == perRace.front().second.paths; });
				for (auto& [race, skin] : perRace) {
					if (!bSame) {
						skin.prefix = name;
						skin.kind = editorId(race);
					}
					add(std::move(skin));
				}
			}
		}

		// Addons no armor holds, TNG's genitals that its DLL puts on: one skin per addon and sex, named by its editor ID
		std::set<FormKey> held;
		for (const auto& [form, addonKeys] : records.armors) {
			held.insert(addonKeys.begin(), addonKeys.end());
		}
		for (const auto& [form, addon] : records.addons) {
			if (held.contains(form) || Gatherer::PartsOf(addon.slots).empty()) {
				continue;
			}
			for (std::size_t sex = 0; sex < 2; ++sex) {
				Skin skin{ .kind = editorId(form), .type = "Armor", .suffix = sexWord(sex) };
				for (const int part : Gatherer::PartsOf(addon.slots)) {
					skin.paths[part] = addon.skins[sex] ? mapsOf(addon.skins[sex]) : part == kPenis ? meshMapsOf(addon.models[sex]) : Maps{};
					skin.meshes[part] = meshPath(addon.models[sex]);
				}
				if (addon.slots & (1u << 22)) {
					skin.entry = editorId(form);
				}
				add(std::move(skin));
			}
		}

		// Face head parts, their texture set else their mesh's, and every race's face presets
		for (const auto& [form, part] : records.headParts) {
			if (part.type == 1 || IsMouth(records, form)) {
				const int at = part.type == 1 ? kHead : kMouth;
				Skin skin{ .kind = editorId(form), .type = at == kHead ? "Head" : "Mouth" };
				skin.paths[at] = part.textures ? mapsOf(part.textures) : meshMapsOf(part.model);
				skin.meshes[at] = meshPath(part.model);
				add(std::move(skin));
			}
		}
		for (const auto& [form, race] : records.races) {
			for (const auto face : race.faces) {
				Skin skin{ .kind = editorId(face), .type = "Head" };
				skin.paths[kHead] = mapsOf(face);
				skin.meshes[kHead] = head(race.headParts[0]).empty() ? head(race.headParts[1]) : head(race.headParts[0]);
				add(std::move(skin));
			}
		}


		// Swap lists, RSV's variants through SPID: each texture set in one is a skin of its own, named by its list and place, on every part an
		// addon swaps from that list, as RSV's torso and feet share theirs
		std::map<FormKey, std::array<std::string, kParts.size()>> swapped;  // each list's parts, by the mesh each shows on
		for (const auto& [form, addon] : records.addons) {
			for (std::size_t sex = 0; sex < 2; ++sex) {
				if (records.formLists.contains(addon.swaps[sex])) {
					auto& meshes = swapped[addon.swaps[sex]];
					for (const int part : Gatherer::PartsOf(addon.slots)) {
						if (meshes[part].empty()) {
							meshes[part] = meshPath(addon.models[sex]);
						}
					}
				}
			}
		}
		for (const auto& [listKey, meshes] : swapped) {
			const auto& list = records.formLists.at(listKey);
			for (std::size_t i = 0; i < list.size(); ++i) {
				Skin skin{ .kind = std::to_string(i + 1), .type = "Variant", .prefix = editorId(listKey), .bVariant = true };
				for (std::size_t part = 0; part < kParts.size(); ++part) {
					if (!meshes[part].empty()) {
						skin.paths[part] = mapsOf(list[i]);
						skin.meshes[part] = meshes[part];
					}
				}
				add(std::move(skin));
			}
		}

		// A name for records' names, those of one prefix together after it: three, then how many more
		const auto nameOf = [](const std::vector<std::pair<std::string, std::string>>& a_names, const std::string& a_suffix) {
			std::vector<std::pair<std::string, std::vector<std::string>>> groups;
			for (const auto& [prefix, name] : a_names) {
				auto group = std::ranges::find(groups, prefix, &std::pair<std::string, std::vector<std::string>>::first);
				if (group == groups.end()) {
					group = groups.insert(groups.end(), { prefix, {} });
				}
				group->second.push_back(name);
			}
			std::string kind;
			for (std::size_t g = 0; g < groups.size() && g < 3; ++g) {
				const auto& [prefix, list] = groups[g];
				kind += (kind.empty() ? "" : "; ") + (prefix.empty() ? "" : prefix + " - ");
				for (std::size_t n = 0; n < list.size() && n < 3; ++n) {
					kind += (n ? ", " : "") + list[n];
				}
				if (list.size() > 3) {
					kind += std::format(" and {} more", list.size() - 3);
				}
			}
			if (groups.size() > 3) {
				kind += std::format("; and {} more", groups.size() - 3);
			}
			return kind + (a_suffix.empty() ? "" : " " + a_suffix);
		};
		for (std::size_t i = 0; i < skins.size(); ++i) {
			skins[i].kind = nameOf(names[i], skins[i].suffix);
		}

		// A mod's files into rows, one per skin it has the diffuse or normal of: rows of the same files are one, named for all their skins; a row whose
		// files another has some of goes
		std::vector<Replacer> found;
		const auto addRows = [&](const std::string& a_mod, const std::string& a_id, const std::string& a_title, const std::unordered_map<std::string, const Source*>& a_files,
								 const std::set<std::string>& a_named) {
			struct Kept
			{
				std::set<std::string> cover;
				Replacer row;
				std::vector<std::size_t> skins;
			};
			std::vector<Kept> kept;
			for (std::size_t index = 0; index < skins.size(); ++index) {
				const auto& skin = skins[index];
				Replacer row{ .mod = a_mod, .id = a_id, .kind = skin.kind, .title = a_title, .entry = skin.entry, .bNpc = skin.bNpc, .meshes = skin.meshes, .type = skin.type, .bVariant = skin.bVariant };
				row.folder = a_id + "\\" + FolderName(skin.kind);
				std::set<std::string> cover;
				bool bOwn = !skin.bNpc;
				for (std::size_t part = 0; part < kParts.size(); ++part) {
					for (std::size_t map = 0; map < kMaps.size(); ++map) {
						const auto& path = skin.paths[part][map];
						if (const auto file = path.empty() ? a_files.end() : a_files.find(path); file != a_files.end()) {
							row.files[part][map] = *file->second;
							cover.insert(path);
							bOwn |= skin.own.contains(path);
						}
					}
				}
				const bool bMain = std::ranges::any_of(skin.paths, [&](const Maps& a_maps) { return a_files.contains(a_maps[kDiffuse]) || a_files.contains(a_maps[kNormal]); });
				if (!bMain || !bOwn) {
					continue;
				}
				if (const auto same = std::ranges::find(kept, cover, &Kept::cover); same != kept.end()) {
					same->skins.push_back(index);
					continue;
				}
				if (std::ranges::any_of(kept, [&](const Kept& a_kept) { return std::ranges::includes(a_kept.cover, cover); })) {
					continue;
				}
				std::erase_if(kept, [&](const Kept& a_kept) { return std::ranges::includes(cover, a_kept.cover); });
				// A variant's maps the mod has not are the game's at its paths: the subsurface every variant shares
				for (std::size_t part = 0; skin.bVariant && part < kParts.size(); ++part) {
					for (std::size_t map = 0; map < kMaps.size(); ++map) {
						const auto& path = skin.paths[part][map];
						// shortcut: only a loose file is borrowed, which RSV patches ship; an archived one would need the archive found too
						if (const auto loose = row.files[part][map].Empty() && !path.empty() ? vfs.Loose("textures\\" + path) : std::nullopt) {
							row.files[part][map] = Source{ .loose = *loose, .entry = "textures\\" + path };
						}
					}
				}
				row.bDefault = std::ranges::any_of(cover, [&](const std::string& a_path) { return a_named.contains(a_path); });
				kept.push_back({ std::move(cover), std::move(row), { index } });
			}
			for (auto& [cover, row, from] : kept) {
				if (from.size() > 1) {
					// Named for the skins of the first's type: a race's row is not named for every armor that wears its files too
					std::vector<std::pair<std::string, std::string>> all;
					for (const auto index : from) {
						for (const auto& name : skins[index].type == skins[from.front()].type ? names[index] : std::vector<std::pair<std::string, std::string>>{}) {
							if (std::ranges::find(all, name) == all.end()) {
								all.push_back(name);
							}
						}
					}
					row.kind = nameOf(all, skins[from.front()].suffix);
					row.folder = a_id + "\\" + FolderName(row.kind);
				}
				found.push_back(std::move(row));
			}
		};

		const auto archiveFiles = [&](const Bsa& a_archive, std::vector<Source>& a_out) {
			for (const auto& key : a_archive.Keys()) {
				if (key.starts_with("textures\\") && known.contains(key.substr(9))) {
					a_out.push_back(Source{ .archive = &a_archive, .entry = key });
				}
			}
		};
		const auto byPath = [](const std::vector<Source>& a_files) {
			std::unordered_map<std::string, const Source*> out;
			for (const auto& file : a_files) {
				out.emplace(Normalize(file.entry, "textures\\"), &file);
			}
			return out;
		};

		const std::vector<fs::directory_entry> modFolders(fs::directory_iterator(a_mods, ec), fs::directory_iterator());
		for (const auto& entry : modFolders) {
			a_progress(0.4f + 0.4f * static_cast<float>(&entry - modFolders.data()) / static_cast<float>(modFolders.size()), "Reading mods");
			const auto mod = Utf8(entry.path().filename());
			if (!entry.is_directory(ec) || (!enabled.contains(mod) && std::ranges::find(disabled, entry.path()) == disabled.end())) {
				continue;
			}
			std::vector<Source> files;
			const auto textures = entry.path() / "textures";
			for (auto it = fs::recursive_directory_iterator(textures, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
				const auto relative = Utf8(it->path().lexically_relative(textures));
				auto lower = Normalize(relative, "");
				if (it->is_directory(ec)) {
					if (!folders.contains(lower)) {
						it.disable_recursion_pending();
					}
					continue;
				}
				if (known.contains(lower)) {
					auto inData = "textures\\" + relative;
					std::ranges::replace(inData, '/', '\\');
					files.push_back(Source{ .loose = it->path(), .entry = std::move(inData) });
				}
			}
			ec.clear();
			for (const auto& file : fs::directory_iterator(entry.path(), ec)) {
				if (Lower(Utf8(file.path().extension())) == ".bsa") {
					if (auto archive = Bsa::Open(file.path())) {
						archiveFiles(*archive, files);
						result.archives.push_back(std::move(archive));
					}
				}
			}
			ec.clear();
			std::string title;
			const auto id = IdOf(entry.path(), &title);
			// The mod's own plugins: a row whose textures one of them names is the original, not a replacer
			std::set<std::uint64_t> plugins;
			for (const auto& file : fs::directory_iterator(entry.path(), ec)) {
				const auto name = Lower(Utf8(file.path().filename()));
				if (const auto at = std::ranges::find(records.plugins, name); at != records.plugins.end() && (name.ends_with(".esp") || name.ends_with(".esm") || name.ends_with(".esl"))) {
					plugins.insert(static_cast<std::uint64_t>(at - records.plugins.begin()));
				}
			}
			ec.clear();
			std::set<std::string> named;
			for (const auto& file : files) {
				const auto path = Normalize(file.entry, "textures\\");
				if (std::ranges::any_of(known.at(path).plugins, [&](std::uint64_t a_plugin) { return plugins.contains(a_plugin); })) {
					named.insert(path);
				}
			}
			addRows(mod, id, title, byPath(files), named);
		}
		if (a_bVanilla) {
			std::vector<Source> files;
			for (const auto& file : fs::directory_iterator(mo2.game / "Data", ec)) {
				if (Lower(Utf8(file.path().extension())) == ".bsa") {
					if (auto archive = Bsa::Open(file.path())) {
						archiveFiles(*archive, files);
						result.archives.push_back(std::move(archive));
					}
				}
			}
			const auto start = found.size();
			addRows("Vanilla (game archives)", "Vanilla", "Vanilla", byPath(files), {});
			for (auto it = found.begin() + static_cast<std::ptrdiff_t>(start); it != found.end(); ++it) {
				it->bDefault = true;
			}
		}
		// A file the game already shows at its path is named there, not copied: an enabled mod's winning loose file, or the archive it reads the path from
		const auto inPlace = [&](const Replacer& a_row, const Source& a_file) {
			if (a_row.mod != "Vanilla (game archives)" && !enabled.contains(a_row.mod)) {
				return false;
			}
			const auto path = Normalize(a_file.entry, "");
			const auto loose = vfs.Loose(path);
			if (!a_file.loose.empty()) {
				return loose && fs::equivalent(*loose, a_file.loose, ec);
			}
			const auto archive = loose ? std::nullopt : vfs.ArchiveOf(path);
			return archive && fs::equivalent(*archive, a_file.archive->GetPath(), ec);
		};
		for (auto& row : found) {
			for (auto& part : row.files) {
				for (auto& file : part) {
					file.bInPlace = !file.Empty() && inPlace(row, file);
				}
			}
		}
		// An entry a mod has rows of for several skins names each by its skin
		std::map<std::pair<std::string, std::string>, int> perEntry;
		for (const auto& row : found) {
			if (!row.entry.empty()) {
				++perEntry[{ row.mod, row.entry }];
			}
		}
		for (auto& row : found) {
			if (!row.entry.empty() && perEntry[{ row.mod, row.entry }] > 1) {
				row.entry = row.kind;
			}
		}
		std::ranges::stable_sort(found, [](const Replacer& a_lhs, const Replacer& a_rhs) { return std::tie(a_lhs.mod, a_lhs.kind) < std::tie(a_rhs.mod, a_rhs.kind); });
		result.rows = std::move(found);
		result.textures = std::move(gatherer.out);
		const auto skeleton = [&](const std::string& a_mesh, FormKey a_race, std::size_t a_sex) {
			if (const auto race = records.races.find(a_race); !a_mesh.empty() && race != records.races.end() && !race->second.skeletons[a_sex].empty()) {
				result.skeletons.try_emplace("meshes\\" + Normalize(a_mesh, "meshes\\"), "meshes\\" + Normalize(race->second.skeletons[a_sex], "meshes\\"));
			}
		};
		for (const auto& [form, addon] : records.addons) {
			for (std::size_t sex = 0; sex < 2; ++sex) {
				skeleton(addon.models[sex], addon.race, sex);
			}
		}
		std::map<std::tuple<FormKey, std::size_t, int>, std::string> raceMeshes;  // by race, sex and part: the race's skin armor's
		for (const auto& [form, race] : records.races) {
			for (const auto addonKey : records.armors.contains(race.skin) ? records.armors.at(race.skin) : std::vector<FormKey>{}) {
				if (const auto addon = records.addons.find(addonKey); addon != records.addons.end() && addon->second.race == form) {
					for (std::size_t sex = 0; sex < 2; ++sex) {
						for (const int part : Gatherer::PartsOf(addon->second.slots)) {
							if (!addon->second.models[sex].empty()) {
								raceMeshes.try_emplace({ form, sex, part }, meshPath(addon->second.models[sex]));
							}
						}
					}
				}
			}
		}
		for (const auto& [form, addon] : records.addons) {
			for (std::size_t sex = 0; sex < 2; ++sex) {
				for (const int part : Gatherer::PartsOf(addon.slots)) {
					if (const auto it = raceMeshes.find({ addon.race, sex, part }); it != raceMeshes.end() && !addon.models[sex].empty() && meshPath(addon.models[sex]) != it->second) {
						result.fallbacks.try_emplace(meshPath(addon.models[sex]), it->second);
					}
				}
			}
		}
		for (const auto& [form, part] : records.headParts) {
			if (const auto races = records.formLists.find(part.races); races != records.formLists.end() && !races->second.empty()) {
				skeleton(part.model, races->second.front(), part.bFemale);
			}
		}
		for (const auto& [form, npc] : records.npcs) {
			skeleton(FaceGenPath(records, form), npc.race, npc.bFemale);
		}
		return result;
	}

	// A file's path under its pack's folder
	std::string PackedName(const Replacer& a_replacer, const Source& a_file)
	{
		return a_replacer.bNpc ? Normalize(a_file.entry, "textures\\") : a_file.FileName();
	}

	std::string ConfigPath(const Replacer& a_replacer, const Source& a_file)
	{
		if (a_replacer.bVariant || a_file.bInPlace) {
			return a_file.entry;
		}
		return "textures\\DCMF\\Skins\\" + a_replacer.folder + "\\" + PackedName(a_replacer, a_file);
	}

	// One skin set: every part with every map found
	rapidjson::Value MakeSet(const Replacer& a_replacer, const std::string& a_name, rapidjson::Document::AllocatorType& a_alloc)
	{
		rapidjson::Value set(rapidjson::kObjectType);
		set.AddMember("name", rapidjson::Value(a_name.c_str(), a_alloc), a_alloc);
		set.AddMember("description", rapidjson::Value(std::format("Generated by DCMF Skin Pack from {}", a_replacer.mod).c_str(), a_alloc), a_alloc);
		set.AddMember("disabled", false, a_alloc);
		rapidjson::Value textures(rapidjson::kObjectType);
		for (std::size_t p = 0; p < kParts.size(); ++p) {
			rapidjson::Value maps(rapidjson::kObjectType);
			for (std::size_t m = 0; m < kMaps.size(); ++m) {
				if (const auto& file = a_replacer.files[p][m]; !file.Empty()) {
					maps.AddMember(rapidjson::StringRef(kMaps[m]), rapidjson::Value(ConfigPath(a_replacer, file).c_str(), a_alloc), a_alloc);
				}
			}
			if (!maps.ObjectEmpty()) {
				textures.AddMember(rapidjson::StringRef(kParts[p]), maps, a_alloc);
			}
		}
		set.AddMember("textures", textures, a_alloc);
		return set;
	}

	// Writes the pack into the game's Data folder, which MO2 run from its executables list sends to Overwrite and Vortex leaves as written; the status line it returns says what happened
	std::string Generate(const fs::path& a_mods, const std::vector<Replacer>& a_replacers, bool& a_bPacked)
	{
		const auto instance = ReadInstance(a_mods);
		if (const auto* error = std::get_if<std::string>(&instance)) {
			return *error;
		}
		const auto out = std::get<Instance>(instance).game / "Data";
		std::error_code ec;
		// Only what this tool writes is cleared: a user.json DCMF saved beside the config stays
		fs::remove_all(out / "textures" / "DCMF" / "Skins", ec);
		if (ec) {
			return std::format("Could not clear the old textures: {}", ec.message());
		}

		rapidjson::Document doc(rapidjson::kObjectType);
		auto& alloc = doc.GetAllocator();
		doc.AddMember("dcmfVersion", DCMF_VERSION, alloc);
		doc.AddMember("name", "DCMF - Skin Packs", alloc);
		doc.AddMember("author", "", alloc);
		doc.AddMember("description", "Skin sets generated by DCMF Skin Pack from the skin replacers in the mod manager", alloc);
		doc.AddMember("requiredMods", rapidjson::Value(rapidjson::kArrayType), alloc);
		rapidjson::Value sets(rapidjson::kArrayType);

		int packed = 0;
		int copied = 0;
		for (const auto& replacer : a_replacers) {
			if (!replacer.bChecked) {
				continue;
			}
			if (replacer.bVariant) {
				sets.PushBack(MakeSet(replacer, SetName(replacer), alloc), alloc);
				++packed;
				continue;
			}
			const auto folder = out / "textures" / "DCMF" / "Skins" / FromUtf8(replacer.folder);
			fs::create_directories(folder, ec);
			std::set<std::string> done;
			for (const auto& part : replacer.files) {
				for (const auto& file : part) {
					if (file.Empty() || file.bInPlace || !done.insert(PackedName(replacer, file)).second) {
						continue;
					}
					const auto target = folder / FromUtf8(PackedName(replacer, file));
					fs::create_directories(target.parent_path(), ec);
					if (!file.loose.empty()) {
						if (!fs::copy_file(file.loose, target, fs::copy_options::overwrite_existing, ec)) {
							return std::format("Could not copy {}: {}", Utf8(file.loose), ec.message());
						}
					} else {
						const auto bytes = file.archive->Read(file.entry);
						std::ofstream written(target, std::ios::binary);
						if (!bytes || !written.write(bytes->data(), static_cast<std::streamsize>(bytes->size()))) {
							return std::format("Could not extract {} from {}", file.entry, Utf8(file.archive->GetPath()));
						}
					}
					++copied;
				}
			}
			sets.PushBack(MakeSet(replacer, SetName(replacer), alloc), alloc);
			++packed;
		}
		doc.AddMember("skinSets", sets, alloc);
		doc.AddMember("modifiers", rapidjson::Value(rapidjson::kArrayType), alloc);
		doc.AddMember("clips", rapidjson::Value(rapidjson::kArrayType), alloc);

		const auto configFolder = out / "SKSE" / "Plugins" / "DCMF" / kDcmfMod;
		// The pack's old folder becomes the new one, keeping the user.json DCMF saved in it
		if (const auto old = out / "SKSE" / "Plugins" / "DCMF" / kOldDcmfMod; fs::exists(old, ec) && !fs::exists(configFolder, ec)) {
			fs::rename(old, configFolder, ec);
		}
		fs::create_directories(configFolder, ec);
		rapidjson::StringBuffer buffer;
		rapidjson::PrettyWriter<rapidjson::StringBuffer> writer(buffer);
		writer.SetIndent('\t', 1);
		doc.Accept(writer);
		std::ofstream file(configFolder / "config.json", std::ios::binary);
		if (!(file << buffer.GetString())) {
			return std::format("Could not write {}", Utf8(configFolder / "config.json"));
		}
		a_bPacked = true;
		return std::format("Packed {} replacers ({} textures) into {}.", packed, copied, Utf8(out));
	}

	// Vortex's staging folder when it deployed the game and MO2 did not launch this
	std::optional<fs::path> VortexStaging()
	{
		if (IsUnderMo2()) {
			return std::nullopt;
		}
		const auto game = RegisteredGame();
		const auto deployment = game ? ReadDeployment(*game) : std::nullopt;
		return deployment ? std::optional(deployment->staging) : std::nullopt;
	}

	// MO2's mods folder where one is plain to see: beside this exe for a portable instance, else the default instance
	std::string GuessModsFolder()
	{
		wchar_t exe[MAX_PATH]{};
		GetModuleFileNameW(nullptr, exe, MAX_PATH);
		std::error_code ec;
		if (const auto beside = fs::path(exe).parent_path() / "mods"; fs::is_directory(beside, ec)) {
			return Utf8(beside);
		}
		PWSTR local = nullptr;
		if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
			const auto mods = fs::path(local) / "ModOrganizer" / "Skyrim Special Edition" / "mods";
			CoTaskMemFree(local);
			if (fs::is_directory(mods, ec)) {
				return Utf8(mods);
			}
		}
		return {};
	}

	std::optional<std::string> PickFolder(HWND a_owner)
	{
		IFileOpenDialog* dialog = nullptr;
		if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
			return std::nullopt;
		}
		std::optional<std::string> out;
		DWORD options = 0;
		dialog->GetOptions(&options);
		dialog->SetOptions(options | FOS_PICKFOLDERS);
		dialog->SetTitle(L"Pick MO2's mods folder or Vortex's staging folder");
		IShellItem* item = nullptr;
		if (SUCCEEDED(dialog->Show(a_owner)) && SUCCEEDED(dialog->GetResult(&item))) {
			PWSTR path = nullptr;
			if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
				out = Utf8(fs::path(path));
				CoTaskMemFree(path);
			}
			item->Release();
		}
		dialog->Release();
		return out;
	}

	// What made a row's skin
	std::string TypeOf(const Replacer& a_replacer)
	{
		return a_replacer.type;
	}

	// A file where it is: a loose path, or an archive and its entry
	using FileKey = std::pair<const void*, std::string>;
	// A file's bytes: its size, and where another file has that size a hash of them
	using Content = std::pair<std::uint64_t, std::uint64_t>;

	FileKey FileKeyOf(const Source& a_file)
	{
		return a_file.loose.empty() ? FileKey{ a_file.archive, a_file.entry } : FileKey{ nullptr, Utf8(a_file.loose) };
	}

	std::uint64_t Fnv(const std::vector<char>& a_bytes)
	{
		std::uint64_t hash = 14695981039346656037ull;
		for (const char byte : a_bytes) {
			hash = (hash ^ static_cast<unsigned char>(byte)) * 1099511628211ull;
		}
		return hash;
	}

	// Every row's files by content: sizes first, only files of a size another has read and hashed; one not read is told apart by its path
	std::map<FileKey, Content> Contents(const std::vector<Replacer>& a_rows, const Progress& a_progress)
	{
		std::map<FileKey, const Source*> files;
		for (const auto& row : a_rows) {
			for (const auto& part : row.files) {
				for (const auto& file : part) {
					if (!file.Empty()) {
						files.emplace(FileKeyOf(file), &file);
					}
				}
			}
		}
		std::map<FileKey, Content> out;
		std::map<std::uint64_t, std::vector<FileKey>> bySize;
		for (const auto& [key, file] : files) {
			std::error_code ec;
			const auto size = file->loose.empty() ? file->archive->Size(file->entry) : std::optional<std::uint64_t>(fs::file_size(file->loose, ec));
			if (!size || ec) {
				out[key] = { 0, std::hash<std::string>{}(key.second) };
				continue;
			}
			bySize[*size].push_back(key);
		}
		std::size_t done = 0;
		for (const auto& [size, keys] : bySize) {
			for (const auto& key : keys) {
				a_progress(0.8f + 0.2f * static_cast<float>(done++) / static_cast<float>(files.size()), "Comparing textures");
				std::optional<std::vector<char>> bytes;
				if (keys.size() > 1) {
					const auto* file = files.at(key);
					bytes = file->loose.empty() ? file->archive->Read(file->entry) : ReadFile(file->loose);
				}
				out[key] = { size, keys.size() == 1 ? 0 : bytes ? Fnv(*bytes) : std::hash<std::string>{}(key.second) };
			}
		}
		return out;
	}

	// A part's maps found, abbreviated: "D N S SK"
	std::string MapsText(const Replacer& a_replacer, std::size_t a_part)
	{
		constexpr std::array kShort{ "D", "N", "S", "SK" };
		std::string out;
		for (std::size_t m = 0; m < kMaps.size(); ++m) {
			if (!a_replacer.files[a_part][m].Empty()) {
				out += (out.empty() ? "" : " ") + std::string(kShort[m]);
			}
		}
		return out;
	}

	void SelfCheck()
	{
		assert(Normalize("Data/Textures/Actors/Character/Female/FemaleBody_1.dds", "textures\\") == "actors\\character\\female\\femalebody_1.dds");
		assert(Normalize("actors\\character\\female\\femalehead.dds", "textures\\") == "actors\\character\\female\\femalehead.dds");
		std::vector<std::string> fields;
		const char data[] = "EDID\x03\x00" "ab\0XXXX\x04\x00\x02\x00\x00\x00TX00\x00\x00ok";
		ForFields(std::string_view(data, sizeof(data) - 1), [&](std::string_view a_type, std::string_view a_value) { fields.push_back(std::string(a_type) + "=" + ZString(a_value)); });
		assert((fields == std::vector<std::string>{ "EDID=ab", "TX00=ok" }));
		assert(Gatherer::PartsOf(0x4) == std::vector<int>{ kBody });
		assert(FolderName("A: b/c") == "A_b_c");
		assert((Gatherer::PartsOf((1u << 22) | 0x8) == std::vector<int>{ kHands, kPenis }));
	}

	enum : int
	{
		kIdFolder = 100,
		kIdBrowse,
		kIdScan,
		kIdDisabled,
		kIdVanilla,
		kIdRsv,
		kIdMerge,
		kIdDiffuse,
		kIdList,
		kIdGenerate
	};

	struct Ui
	{
		HWND window = nullptr;
		HWND label = nullptr;
		HWND folder = nullptr;
		HWND browse = nullptr;
		HWND scan = nullptr;
		HWND disabled = nullptr;
		HWND vanilla = nullptr;
		HWND rsv = nullptr;
		HWND merge = nullptr;
		HWND diffuse = nullptr;
		HWND list = nullptr;
		HWND generate = nullptr;
		HWND progress = nullptr;
		HWND status = nullptr;
		HWND tip = nullptr;  // the shared files of the row under the mouse
		HICON warning = nullptr;
		std::map<FileKey, Content> contents;  // the rows' files by their bytes, from the last scan
		std::vector<std::wstring> shared;  // each row's files other rows use too, as the tip says them; empty when none
		int tipRow = -1;
		HFONT font = nullptr;
		std::vector<Replacer> replacers;
		std::vector<std::size_t> shown;  // the replacer each list row is
		std::vector<std::unique_ptr<Bsa>> archives;  // what the rows' archived files are read from
		std::unique_ptr<Vfs> vfs;
		KnownTextures textures;
		std::map<std::string, std::string> skeletons;
		std::map<std::string, std::string> fallbacks;
		HWND preview = nullptr;  // the selected row's skin on its meshes
	};
	Ui g_ui;

	std::wstring Wide(const std::string& a_text)
	{
		return FromUtf8(a_text).wstring();
	}

	int Scale(int a_value)
	{
		return MulDiv(a_value, static_cast<int>(GetDpiForWindow(g_ui.window)), 96);
	}

	void SetStatus(const std::string& a_text)
	{
		SendMessageW(g_ui.status, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(Wide(a_text).c_str()));
	}

	fs::path FolderPath()
	{
		std::wstring text(static_cast<std::size_t>(GetWindowTextLengthW(g_ui.folder)) + 1, L'\0');
		text.resize(static_cast<std::size_t>(GetWindowTextW(g_ui.folder, text.data(), static_cast<int>(text.size()))));
		return text;
	}

	// The system's dialog font at the window's DPI, on every control
	void ApplyFont()
	{
		NONCLIENTMETRICSW metrics{ sizeof(metrics) };
		SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, GetDpiForWindow(g_ui.window));
		if (g_ui.font) {
			DeleteObject(g_ui.font);
		}
		g_ui.font = CreateFontIndirectW(&metrics.lfMessageFont);
		EnumChildWindows(g_ui.window, [](HWND a_child, LPARAM a_font) { SendMessageW(a_child, WM_SETFONT, static_cast<WPARAM>(a_font), TRUE); return TRUE; }, reinterpret_cast<LPARAM>(g_ui.font));
	}

	void Layout()
	{
		RECT client;
		GetClientRect(g_ui.window, &client);
		SendMessageW(g_ui.status, WM_SIZE, 0, 0);
		RECT statusRect;
		GetWindowRect(g_ui.status, &statusRect);

		const int margin = Scale(10);
		const int gap = Scale(6);
		const int height = Scale(23);
		const int button = Scale(88);
		const int labelWidth = Scale(110);
		const int width = client.right;
		int y = margin;
		MoveWindow(g_ui.label, margin, y + Scale(4), labelWidth, height - Scale(4), TRUE);
		const int editX = margin + labelWidth;
		MoveWindow(g_ui.folder, editX, y, width - editX - margin - 2 * button - 2 * gap, height, TRUE);
		MoveWindow(g_ui.browse, width - margin - 2 * button - gap, y, button, height, TRUE);
		MoveWindow(g_ui.scan, width - margin - button, y, button, height, TRUE);
		y += height + gap;
		MoveWindow(g_ui.disabled, editX, y, Scale(200), height, TRUE);
		MoveWindow(g_ui.vanilla, editX + Scale(210), y, Scale(200), height, TRUE);
		MoveWindow(g_ui.rsv, editX + Scale(420), y, Scale(160), height, TRUE);
		MoveWindow(g_ui.merge, editX + Scale(590), y, Scale(200), height, TRUE);
		MoveWindow(g_ui.diffuse, editX + Scale(800), y, Scale(200), height, TRUE);
		y += height + gap;
		const int bottom = client.bottom - (statusRect.bottom - statusRect.top) - margin - height - gap;
		const int preview = width / 3;
		MoveWindow(g_ui.list, margin, y, std::max(0, width - 2 * margin - preview - gap), std::max(0, bottom - y), TRUE);
		MoveWindow(g_ui.preview, width - margin - preview, y, preview, std::max(0, bottom - y), TRUE);
		MoveWindow(g_ui.generate, width - margin - button, bottom + gap, button, height, TRUE);
		MoveWindow(g_ui.progress, margin, bottom + gap + Scale(4), std::max(0, width - 2 * margin - button - gap), height - Scale(8), TRUE);
	}

	// The rows ticked at the last Generate, one "<id>\t<kind>" a line
	fs::path TickedPath()
	{
		PWSTR local = nullptr;
		if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
			return {};
		}
		fs::path out = fs::path(local) / "DCMF" / "SkinPackTicked.txt";
		CoTaskMemFree(local);
		return out;
	}

	std::string KeyOf(const Replacer& a_replacer)
	{
		return a_replacer.id + "\t" + a_replacer.kind;
	}

	// None before the first Generate: then every row starts ticked
	std::optional<std::set<std::string>> LoadTicked()
	{
		std::ifstream file(TickedPath(), std::ios::binary);
		if (!file) {
			return std::nullopt;
		}
		std::set<std::string> out;
		for (std::string line; std::getline(file, line);) {
			out.insert(line);
		}
		return out;
	}

	void SaveTicked()
	{
		const auto path = TickedPath();
		std::error_code ec;
		fs::create_directories(path.parent_path(), ec);
		std::ofstream file(path, std::ios::binary);
		for (const auto& replacer : g_ui.replacers) {
			if (replacer.bChecked) {
				file << KeyOf(replacer) << '\n';
			}
		}
	}

	// The Mod column header's checkbox: ticked when every row is
	void SetHeaderCheck(bool a_bChecked)
	{
		const auto header = ListView_GetHeader(g_ui.list);
		HDITEMW item{};
		item.mask = HDI_FORMAT;
		Header_GetItem(header, 0, &item);
		item.fmt = a_bChecked ? item.fmt | HDF_CHECKED : item.fmt & ~HDF_CHECKED;
		Header_SetItem(header, 0, &item);
	}

	void SyncHeaderCheck()
	{
		const int count = ListView_GetItemCount(g_ui.list);
		bool bAll = count > 0;
		for (int i = 0; bAll && i < count; ++i) {
			bAll = ListView_GetCheckState(g_ui.list, i);
		}
		SetHeaderCheck(bAll);
	}

	// The list's ticks back onto the rows it shows
	void KeepChecks()
	{
		for (int i = 0; i < static_cast<int>(g_ui.shown.size()); ++i) {
			g_ui.replacers[g_ui.shown[static_cast<std::size_t>(i)]].bChecked = ListView_GetCheckState(g_ui.list, i);
		}
	}

	// The row's skin on the meshes its parts show on, map by map: a shape wearing one of the row's files wears it; on a mesh that names
	// the row's files, or wearing another part's texture, the game's own; any other the row's map of its mesh's part, as a texture set
	// swaps it in, else the game's own where the row has no such map
	void ShowPreview(std::size_t a_row)
	{
		if (a_row >= g_ui.replacers.size() || !g_ui.vfs) {
			Preview::Show({}, {});
			return;
		}
		const auto& row = g_ui.replacers[a_row];
		const auto read = [](const Source& a_file) { return a_file.loose.empty() ? a_file.archive->Read(a_file.entry) : ReadFile(a_file.loose); };
		std::vector<Preview::Mesh> meshes;
		std::vector<int> parts;
		std::vector<bool> worn;  // whether the mesh names one of its part's files itself: then its other shapes are the game's
		std::set<std::string> seen;
		for (int part = 0; part < static_cast<int>(kParts.size()); ++part) {
			const auto& files = row.files[static_cast<std::size_t>(part)];
			const auto& mesh = row.meshes[static_cast<std::size_t>(part)];
			if (mesh.empty() || std::ranges::all_of(files, [](const Source& a_file) { return a_file.Empty(); }) || !seen.insert(mesh).second) {
				continue;
			}
			auto shown = mesh;
			auto bytes = g_ui.vfs->Read(shown);
			if (const auto fallback = g_ui.fallbacks.find(mesh); !bytes && fallback != g_ui.fallbacks.end()) {
				shown = fallback->second;
				bytes = g_ui.vfs->Read(shown);
			}
			if (bytes) {
				std::set<std::string> own;
				for (const auto& file : files) {
					if (!file.Empty()) {
						own.insert(Normalize(file.entry, "textures\\"));
					}
				}
				worn.push_back(std::ranges::any_of(NifTextures(*bytes, ShadersOf(part)), [&](const auto& a_set) {
					return std::ranges::any_of(a_set, [&](const std::string& a_path) { return own.contains(Normalize(a_path, "textures\\")); });
				}));
				const auto skeleton = g_ui.skeletons.find(shown);
				meshes.push_back({ std::move(*bytes), skeleton != g_ui.skeletons.end() ? g_ui.vfs->Read(skeleton->second).value_or(std::vector<char>{}) : std::vector<char>{}, ShadersOf(part) });
				parts.push_back(part);
			}
		}
		Preview::Show(meshes, [&](std::size_t a_mesh, int a_map, const std::string& a_path) -> std::optional<std::vector<char>> {
			const auto path = Normalize(a_path, "textures\\");
			const auto game = [&]() { return path.empty() ? std::nullopt : g_ui.vfs->Read("textures\\" + path); };
			if (!path.empty()) {
				for (const auto& files : row.files) {
					if (const auto& file = files[static_cast<std::size_t>(a_map)]; !file.Empty() && Normalize(file.entry, "textures\\") == path) {
						return read(file);
					}
				}
			}
			const int part = parts[a_mesh];
			if (worn[a_mesh]) {
				return game();
			}
			// No skin texture of this part, as 3BA's genitals: DCMF leaves it alone
			if (const auto it = g_ui.textures.find(path); !path.empty() && (it == g_ui.textures.end() || std::ranges::none_of(it->second.slots, [&](const auto& a_slot) { return a_slot.first == part; }))) {
				return game();
			}
			const auto& own = row.files[static_cast<std::size_t>(part)][static_cast<std::size_t>(a_map)];
			return own.Empty() ? game() : read(own);
		});
	}

	void FillList()
	{
		ListView_DeleteAllItems(g_ui.list);
		Preview::Show({}, {});
		// Which rows use each content, the same bytes wherever they are
		std::map<Content, std::pair<std::string, std::set<std::size_t>>> users;
		for (std::size_t r = 0; r < g_ui.replacers.size(); ++r) {
			for (const auto& part : g_ui.replacers[r].files) {
				for (const auto& file : part) {
					if (const auto it = file.Empty() ? g_ui.contents.end() : g_ui.contents.find(FileKeyOf(file)); it != g_ui.contents.end()) {
						auto& [name, rows] = users[it->second];
						name = file.FileName();
						rows.insert(r);
					}
				}
			}
		}
		// Each row's shared files, a line each with the other rows that use it
		g_ui.shared.assign(g_ui.replacers.size(), {});
		for (const auto& [content, user] : users) {
			const auto& [name, rows] = user;
			if (rows.size() < 2) {
				continue;
			}
			for (const auto r : rows) {
				std::string line = name + ": also ";
				std::size_t listed = 0;
				for (const auto other : rows) {
					if (other != r && listed++ < 4) {
						line += (listed > 1 ? ", " : "") + g_ui.replacers[other].mod + " (" + g_ui.replacers[other].kind + ")";
					}
				}
				if (listed > 4) {
					line += std::format(" and {} more", listed - 4);
				}
				g_ui.shared[r] += (g_ui.shared[r].empty() ? L"" : L"\r\n") + Wide(line);
			}
		}
		const bool bDiffuseOnly = Button_GetCheck(g_ui.diffuse) == BST_CHECKED;
		g_ui.shown.clear();
		for (std::size_t r = 0; r < g_ui.replacers.size(); ++r) {
			if (!bDiffuseOnly || std::ranges::any_of(g_ui.replacers[r].files, [](const auto& a_part) { return !a_part[0].Empty(); })) {
				g_ui.shown.push_back(r);
			}
		}
		for (int i = 0; i < static_cast<int>(g_ui.shown.size()); ++i) {
			const auto& replacer = g_ui.replacers[g_ui.shown[static_cast<std::size_t>(i)]];
			auto mod = Wide(replacer.mod);
			auto kind = Wide(replacer.kind);
			LVITEMW item{};
			item.mask = LVIF_TEXT;
			item.iItem = i;
			item.pszText = mod.data();
			ListView_InsertItem(g_ui.list, &item);
			ListView_SetItemText(g_ui.list, i, 1, kind.data());
			auto type = Wide(TypeOf(replacer));
			ListView_SetItemText(g_ui.list, i, 2, type.data());
			for (std::size_t p = 0; p < kParts.size(); ++p) {
				auto maps = Wide(MapsText(replacer, p));
				ListView_SetItemText(g_ui.list, i, static_cast<int>(p) + 4, maps.data());
			}
			ListView_SetCheckState(g_ui.list, i, replacer.bChecked);
		}
		SyncHeaderCheck();
		EnableWindow(g_ui.generate, !g_ui.replacers.empty());
	}

	// Rows of the same bytes in the same places become one, its mods and kinds joined
	void MergeIdentical(std::vector<Replacer>& a_rows, const std::map<FileKey, Content>& a_contents)
	{
		using Key = std::vector<Content>;
		const auto keyOf = [&](const Replacer& a_row) {
			Key key;
			for (const auto& part : a_row.files) {
				for (const auto& file : part) {
					const auto it = file.Empty() ? a_contents.end() : a_contents.find(FileKeyOf(file));
					key.push_back(it != a_contents.end() ? it->second : Content{});
				}
			}
			return key;
		};
		std::map<Key, std::size_t> first;
		std::vector<Replacer> out;
		std::vector<int> joined;  // how many kinds each kept row names: past three, only counted
		for (auto& row : a_rows) {
			auto [it, bNew] = first.try_emplace(keyOf(row), out.size());
			if (bNew) {
				out.push_back(std::move(row));
				joined.push_back(1);
				continue;
			}
			auto& kept = out[it->second];
			if (kept.mod.find(row.mod) == std::string::npos) {
				kept.mod += ", " + row.mod;
			}
			if (kept.kind.find(row.kind) == std::string::npos && joined[it->second]++ < 3) {
				kept.kind += ", " + row.kind;
			}
		}
		for (std::size_t i = 0; i < out.size(); ++i) {
			if (joined[i] > 3) {
				out[i].kind += std::format(" and {} more", joined[i] - 3);
			}
		}
		a_rows = std::move(out);
	}

	constexpr UINT kScanProgress = WM_APP + 1;  // wParam: how far in thousandths; lParam: what it is doing, a string literal
	constexpr UINT kScanDone = WM_APP + 2;      // lParam: the Scanned, the window's to delete

	struct Scanned
	{
		ScanResult result;
		std::map<FileKey, Content> contents;
	};

	// Off the window's thread, so the window keeps drawing and the bar moves
	void OnScan()
	{
		EnableWindow(g_ui.scan, FALSE);
		EnableWindow(g_ui.generate, FALSE);
		SendMessageW(g_ui.progress, PBM_SETPOS, 0, 0);
		std::thread([window = g_ui.window, mods = FolderPath(), bDisabled = Button_GetCheck(g_ui.disabled) == BST_CHECKED, bVanilla = Button_GetCheck(g_ui.vanilla) != BST_CHECKED,
						bRsv = Button_GetCheck(g_ui.rsv) == BST_CHECKED, bMerge = Button_GetCheck(g_ui.merge) == BST_CHECKED] {
			int last = -1;
			const Progress progress = [&](float a_done, const char* a_what) {
				if (const int at = static_cast<int>(a_done * 1000.f); at != last) {
					last = at;
					PostMessageW(window, kScanProgress, static_cast<WPARAM>(at), reinterpret_cast<LPARAM>(a_what));
				}
			};
			auto scanned = std::make_unique<Scanned>();
			scanned->result = Scan(mods, bDisabled, bVanilla, bRsv, progress);
			scanned->contents = Contents(scanned->result.rows, progress);
			if (bMerge) {
				MergeIdentical(scanned->result.rows, scanned->contents);
			}
			PostMessageW(window, kScanDone, 0, reinterpret_cast<LPARAM>(scanned.release()));
		}).detach();
		SetStatus("Scanning...");
	}

	void OnScanned(std::unique_ptr<Scanned> a_scanned)
	{
		auto& result = a_scanned->result;
		EnableWindow(g_ui.scan, TRUE);
		SendMessageW(g_ui.progress, PBM_SETPOS, 1000, 0);
		g_ui.replacers = std::move(result.rows);
		g_ui.contents = std::move(a_scanned->contents);
		g_ui.archives = std::move(result.archives);
		g_ui.vfs = std::move(result.vfs);
		g_ui.textures = std::move(result.textures);
		g_ui.skeletons = std::move(result.skeletons);
		g_ui.fallbacks = std::move(result.fallbacks);
		if (!result.error.empty()) {
			SetStatus(result.error);
		} else {
			const auto ticked = LoadTicked();
			for (auto& replacer : g_ui.replacers) {
				replacer.bChecked = !ticked || ticked->contains(KeyOf(replacer));
			}
			SetStatus(std::format("{} skin replacers found, from {} skin textures the plugins name{}.", g_ui.replacers.size(), result.known,
				result.unreadable ? std::format("; {} plugins or meshes they name were not found", result.unreadable) : ""));
		}
		FillList();
	}

	void OnGenerate()
	{
		KeepChecks();
		// Only the rows the list shows go in the pack; hidden ones keep their ticks for later
		std::vector<Replacer> rows;
		for (const auto r : g_ui.shown) {
			if (g_ui.replacers[r].bChecked) {
				rows.push_back(g_ui.replacers[r]);
			}
		}
		if (rows.empty()) {
			SetStatus("Nothing is ticked.");
			return;
		}
		const auto cursor = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
		bool bPacked = false;
		SetStatus(Generate(FolderPath(), rows, bPacked));
		// The ticks are kept only for a pack that was made
		if (bPacked) {
			SaveTicked();
		}
		SetCursor(cursor);
	}

	HWND MakeControl(const wchar_t* a_class, const wchar_t* a_text, DWORD a_style, int a_id, DWORD a_exStyle = 0)
	{
		return CreateWindowExW(a_exStyle, a_class, a_text, WS_CHILD | WS_VISIBLE | a_style, 0, 0, 0, 0, g_ui.window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(a_id)), GetModuleHandleW(nullptr), nullptr);
	}

	constexpr int kSharedColumn = 3;

	// Over a row's Shared cell the tip asks again for its text; elsewhere it has none
	LRESULT CALLBACK ListMouse(HWND a_hwnd, UINT a_msg, WPARAM a_wParam, LPARAM a_lParam, UINT_PTR, DWORD_PTR)
	{
		if (a_msg == WM_MOUSEMOVE) {
			LVHITTESTINFO hit{ { GET_X_LPARAM(a_lParam), GET_Y_LPARAM(a_lParam) } };
			const int row = ListView_SubItemHitTest(a_hwnd, &hit) >= 0 && hit.iSubItem == kSharedColumn ? hit.iItem : -1;
			if (row != g_ui.tipRow) {
				g_ui.tipRow = row;
				SendMessageW(g_ui.tip, TTM_POP, 0, 0);
			}
		}
		// The tip asks the list, its tool's window, for its text
		if (a_msg == WM_NOTIFY && reinterpret_cast<NMHDR*>(a_lParam)->hwndFrom == g_ui.tip && reinterpret_cast<NMHDR*>(a_lParam)->code == TTN_GETDISPINFOW) {
			auto* info = reinterpret_cast<NMTTDISPINFOW*>(a_lParam);
			const auto row = static_cast<std::size_t>(g_ui.tipRow);
			info->lpszText = g_ui.tipRow >= 0 && row < g_ui.shown.size() && !g_ui.shared[g_ui.shown[row]].empty() ? g_ui.shared[g_ui.shown[row]].data() : const_cast<wchar_t*>(L"");
			return 0;
		}
		return DefSubclassProc(a_hwnd, a_msg, a_wParam, a_lParam);
	}

	void OnCreate()
	{
		const auto vortex = VortexStaging();
		g_ui.label = MakeControl(WC_STATICW, vortex ? L"Vortex staging:" : L"MO2 mods folder:", 0, 0);
		g_ui.folder = MakeControl(WC_EDITW, vortex ? vortex->c_str() : Wide(GuessModsFolder()).c_str(), WS_TABSTOP | ES_AUTOHSCROLL, kIdFolder, WS_EX_CLIENTEDGE);
		g_ui.browse = MakeControl(WC_BUTTONW, L"Browse...", WS_TABSTOP | BS_PUSHBUTTON, kIdBrowse);
		g_ui.scan = MakeControl(WC_BUTTONW, L"Scan", WS_TABSTOP | BS_DEFPUSHBUTTON, kIdScan);
		g_ui.disabled = MakeControl(WC_BUTTONW, L"Scan disabled mods", WS_TABSTOP | BS_AUTOCHECKBOX, kIdDisabled);
		g_ui.vanilla = MakeControl(WC_BUTTONW, L"Exclude vanilla archives", WS_TABSTOP | BS_AUTOCHECKBOX, kIdVanilla);
		Button_SetCheck(g_ui.vanilla, BST_CHECKED);
		g_ui.rsv = MakeControl(WC_BUTTONW, L"Include RSV", WS_TABSTOP | BS_AUTOCHECKBOX, kIdRsv);
		Button_SetCheck(g_ui.rsv, BST_CHECKED);
		g_ui.merge = MakeControl(WC_BUTTONW, L"Merge identical rows", WS_TABSTOP | BS_AUTOCHECKBOX, kIdMerge);
		Button_SetCheck(g_ui.merge, BST_CHECKED);
		g_ui.diffuse = MakeControl(WC_BUTTONW, L"Only sets with a diffuse", WS_TABSTOP | BS_AUTOCHECKBOX, kIdDiffuse);
		g_ui.list = MakeControl(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_SHOWSELALWAYS, kIdList, WS_EX_CLIENTEDGE);
		g_ui.generate = MakeControl(WC_BUTTONW, L"Generate", WS_TABSTOP | BS_PUSHBUTTON | WS_DISABLED, kIdGenerate);
		g_ui.progress = MakeControl(PROGRESS_CLASSW, L"", 0, 0);
		SendMessageW(g_ui.progress, PBM_SETRANGE32, 0, 1000);
		g_ui.status = MakeControl(STATUSCLASSNAMEW, L"", SBARS_SIZEGRIP, 0);
		g_ui.preview = Preview::Create(g_ui.window);

		SetWindowTheme(g_ui.list, L"Explorer", nullptr);
		ListView_SetExtendedListViewStyle(g_ui.list, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
		// The Shared column's warning, its tip the files and the rows they are shared with
		SHSTOCKICONINFO stock{ sizeof(stock) };
		if (SUCCEEDED(SHGetStockIconInfo(SIID_WARNING, SHGSI_ICON | SHGSI_SMALLICON, &stock))) {
			g_ui.warning = stock.hIcon;
		}
		g_ui.tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, 0, 0, 0, 0, g_ui.window, nullptr, GetModuleHandleW(nullptr), nullptr);
		TOOLINFOW tool{ sizeof(tool) };
		tool.uFlags = TTF_SUBCLASS;
		tool.hwnd = g_ui.list;
		tool.uId = 1;
		tool.rect = { 0, 0, 32767, 32767 };
		tool.lpszText = LPSTR_TEXTCALLBACKW;
		SendMessageW(g_ui.tip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
		SendMessageW(g_ui.tip, TTM_SETMAXTIPWIDTH, 0, Scale(600));
		SetWindowSubclass(g_ui.list, ListMouse, 0, 0);
		const std::array<std::pair<const wchar_t*, int>, 11> columns{ { { L"Mod", 300 }, { L"Kind", 140 }, { L"Type", 70 }, { L"", 32 }, { L"Head", 80 }, { L"Body", 80 }, { L"Hands", 80 }, { L"Feet", 80 }, { L"Penis", 80 }, { L"Mouth", 80 }, { L"Tail", 80 } } };
		for (int i = 0; i < static_cast<int>(columns.size()); ++i) {
			LVCOLUMNW column{};
			column.mask = LVCF_TEXT | LVCF_WIDTH;
			column.pszText = const_cast<wchar_t*>(columns[static_cast<std::size_t>(i)].first);
			column.cx = Scale(columns[static_cast<std::size_t>(i)].second);
			ListView_InsertColumn(g_ui.list, i, &column);
		}
		const auto header = ListView_GetHeader(g_ui.list);
		SetWindowLongPtrW(header, GWL_STYLE, GetWindowLongPtrW(header, GWL_STYLE) | HDS_CHECKBOXES);
		HDITEMW first{};
		first.mask = HDI_FORMAT;
		Header_GetItem(header, 0, &first);
		first.fmt |= HDF_CHECKBOX;
		Header_SetItem(header, 0, &first);
		ApplyFont();
		SetStatus(vortex ? "Vortex manages the game: press Scan." : "Pick MO2's mods folder and press Scan.");
	}

	LRESULT CALLBACK WndProc(HWND a_hwnd, UINT a_msg, WPARAM a_wParam, LPARAM a_lParam)
	{
		switch (a_msg) {
		case WM_CREATE:
			g_ui.window = a_hwnd;
			OnCreate();
			return 0;
		case WM_SIZE:
			Layout();
			return 0;
		case WM_GETMINMAXINFO:
			if (g_ui.window) {
				reinterpret_cast<MINMAXINFO*>(a_lParam)->ptMinTrackSize = { Scale(560), Scale(320) };
			}
			return 0;
		case WM_DPICHANGED:
			{
				const auto* rect = reinterpret_cast<RECT*>(a_lParam);
				SetWindowPos(a_hwnd, nullptr, rect->left, rect->top, rect->right - rect->left, rect->bottom - rect->top, SWP_NOZORDER | SWP_NOACTIVATE);
				ApplyFont();
				Layout();
				return 0;
			}
		case WM_NOTIFY:
			{
				const auto* notify = reinterpret_cast<NMHDR*>(a_lParam);
				// A shared row's warning drawn in its Shared cell
				if (notify->hwndFrom == g_ui.list && notify->code == NM_CUSTOMDRAW) {
					auto* draw = reinterpret_cast<NMLVCUSTOMDRAW*>(a_lParam);
					switch (draw->nmcd.dwDrawStage) {
					case CDDS_PREPAINT:
						return CDRF_NOTIFYITEMDRAW;
					case CDDS_ITEMPREPAINT:
						return CDRF_NOTIFYSUBITEMDRAW;
					case CDDS_ITEMPREPAINT | CDDS_SUBITEM:
						return draw->iSubItem == kSharedColumn ? CDRF_NOTIFYPOSTPAINT : CDRF_DODEFAULT;
					case CDDS_ITEMPOSTPAINT | CDDS_SUBITEM:
						if (const auto row = draw->nmcd.dwItemSpec; g_ui.warning && row < g_ui.shown.size() && !g_ui.shared[g_ui.shown[row]].empty()) {
							RECT cell;
							ListView_GetSubItemRect(g_ui.list, static_cast<int>(row), kSharedColumn, LVIR_BOUNDS, &cell);
							const int size = GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForWindow(g_ui.window));
							DrawIconEx(draw->nmcd.hdc, (cell.left + cell.right - size) / 2, (cell.top + cell.bottom - size) / 2, g_ui.warning, size, size, 0, nullptr, DI_NORMAL);
						}
						return CDRF_DODEFAULT;
					}
					return CDRF_DODEFAULT;
				}
				if (notify->hwndFrom == ListView_GetHeader(g_ui.list) && notify->code == HDN_ITEMSTATEICONCLICK) {
					HDITEMW item{};
					item.mask = HDI_FORMAT;
					Header_GetItem(notify->hwndFrom, 0, &item);
					const bool bCheck = !(item.fmt & HDF_CHECKED);
					ListView_SetCheckState(g_ui.list, -1, bCheck);
					SetHeaderCheck(bCheck);
					return 0;
				}
				// Space ticks every selected row like the focused one; the list then flips the focused row itself
				if (notify->hwndFrom == g_ui.list && notify->code == LVN_KEYDOWN && reinterpret_cast<NMLVKEYDOWN*>(a_lParam)->wVKey == VK_SPACE) {
					const int focused = ListView_GetNextItem(g_ui.list, -1, LVNI_FOCUSED);
					if (focused >= 0) {
						const bool bCheck = !ListView_GetCheckState(g_ui.list, focused);
						for (int i = ListView_GetNextItem(g_ui.list, -1, LVNI_SELECTED); i >= 0; i = ListView_GetNextItem(g_ui.list, i, LVNI_SELECTED)) {
							if (i != focused) {
								ListView_SetCheckState(g_ui.list, i, bCheck);
							}
						}
					}
					break;
				}
				if (notify->hwndFrom == g_ui.list && notify->code == LVN_ITEMCHANGED && (reinterpret_cast<NMLISTVIEW*>(a_lParam)->uChanged & LVIF_STATE)) {
					SyncHeaderCheck();
					if (const auto* changed = reinterpret_cast<NMLISTVIEW*>(a_lParam); changed->iItem >= 0 && (changed->uNewState & LVIS_SELECTED) && !(changed->uOldState & LVIS_SELECTED)) {
						ShowPreview(g_ui.shown[static_cast<std::size_t>(changed->iItem)]);
					}
				}
				break;
			}
		case WM_COMMAND:
			switch (LOWORD(a_wParam)) {
			case kIdBrowse:
				if (const auto picked = PickFolder(a_hwnd)) {
					SetWindowTextW(g_ui.folder, Wide(*picked).c_str());
				}
				return 0;
			case kIdFolder:
				if (HIWORD(a_wParam) == EN_CHANGE) {
					std::error_code ec;
					EnableWindow(g_ui.scan, fs::is_directory(FolderPath(), ec));
				}
				return 0;
			case kIdScan:
				OnScan();
				return 0;
			case kIdGenerate:
				OnGenerate();
				return 0;
			case kIdDiffuse:
				KeepChecks();
				FillList();
				return 0;
			}
			break;
		case kScanProgress:
			SendMessageW(g_ui.progress, PBM_SETPOS, a_wParam, 0);
			SetStatus(std::format("{}... {}%", reinterpret_cast<const char*>(a_lParam), a_wParam / 10));
			return 0;
		case kScanDone:
			OnScanned(std::unique_ptr<Scanned>(reinterpret_cast<Scanned*>(a_lParam)));
			return 0;
		case WM_DESTROY:
			if (g_ui.font) {
				DeleteObject(g_ui.font);
			}
			if (g_ui.warning) {
				DestroyIcon(g_ui.warning);
			}
			PostQuitMessage(0);
			return 0;
		}
		return DefWindowProcW(a_hwnd, a_msg, a_wParam, a_lParam);
	}
}

int WINAPI wWinMain(HINSTANCE a_instance, HINSTANCE, PWSTR a_command, int a_show)
{
	SelfCheck();
	// --dump <file>: the scan the window runs with its defaults, every row written out, no window
	if (const std::wstring_view command(a_command); command.starts_with(L"--dump ")) {
		auto result = Scan(FromUtf8(GuessModsFolder()), false, false, true, [](float, const char*) {});
		MergeIdentical(result.rows, Contents(result.rows, [](float, const char*) {}));
		std::ofstream out(fs::path(command.substr(7)));
		out << "error: " << result.error << "\nrows: " << result.rows.size() << "\n";
		for (const auto& row : result.rows) {
			out << "\n" << row.mod << " | " << row.kind << " | " << row.type << (row.bDefault ? " | default" : "") << (row.entry.empty() ? "" : " | entry " + row.entry) << "\n";
			for (std::size_t p = 0; p < kParts.size(); ++p) {
				for (std::size_t m = 0; m < kMaps.size(); ++m) {
					if (const auto& file = row.files[p][m]; !file.Empty()) {
						out << "  " << kParts[p] << " " << kMaps[m] << ": " << file.entry << (file.loose.empty() ? " (archive)" : "") << "\n";
					}
				}
				if (!row.meshes[p].empty() && !MapsText(row, p).empty()) {
					out << "  " << kParts[p] << " mesh: " << row.meshes[p] << "\n";
				}
			}
		}
		return 0;
	}
	// --generate: the scan with its defaults, every row with a diffuse packed, no window
	if (std::wstring_view(a_command) == L"--generate") {
		const auto mods = FromUtf8(GuessModsFolder());
		auto result = Scan(mods, false, false, true, [](float, const char*) {});
		MergeIdentical(result.rows, Contents(result.rows, [](float, const char*) {}));
		std::erase_if(result.rows, [](const Replacer& a_row) { return std::ranges::none_of(a_row.files, [](const auto& a_part) { return !a_part[0].Empty(); }); });
		for (auto& row : result.rows) {
			row.bChecked = true;
		}
		bool bPacked = false;
		std::ofstream(fs::temp_directory_path() / "SkinPack.generate.txt") << Generate(mods, result.rows, bPacked) << "\n";
		return bPacked ? 0 : 1;
	}
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	const INITCOMMONCONTROLSEX controls{ sizeof(controls), ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES | ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS };
	InitCommonControlsEx(&controls);

	WNDCLASSEXW wc{ sizeof(wc) };
	wc.lpfnWndProc = WndProc;
	wc.hInstance = a_instance;
	wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
	wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
	wc.lpszClassName = L"DCMFSkinPack";
	RegisterClassExW(&wc);

	const auto dpi = GetDpiForSystem();
	HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"DCMF Skin Pack", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, MulDiv(1200, static_cast<int>(dpi), 96), MulDiv(600, static_cast<int>(dpi), 96), nullptr, nullptr, a_instance, nullptr);
	ShowWindow(hwnd, a_show);
	{
		std::error_code ec;
		EnableWindow(g_ui.scan, fs::is_directory(FolderPath(), ec));
	}

	MSG msg;
	while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
		if (!IsDialogMessageW(hwnd, &msg)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	}
	CoUninitialize();
	return 0;
}
