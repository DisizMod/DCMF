#include "Preview.h"

#include <Windows.h>
#include <CommCtrl.h>
#include <Uxtheme.h>
#include <vssym32.h>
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
#include <deque>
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

	// A file's last a_count bytes, or all of it when shorter
	std::optional<std::vector<char>> ReadTail(const fs::path& a_path, std::size_t a_count)
	{
		std::ifstream file(a_path, std::ios::binary | std::ios::ate);
		if (!file) {
			return std::nullopt;
		}
		const auto size = static_cast<std::size_t>(file.tellg());
		std::vector<char> out(std::min(size, a_count));
		file.seekg(static_cast<std::streamoff>(size - out.size()));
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

		// A file's last a_count bytes: an uncompressed block's read alone, a compressed one's from the whole file
		std::optional<std::vector<char>> ReadTail(const std::string& a_key, std::size_t a_count) const
		{
			const auto it = _entries.find(a_key);
			if (it == _entries.end()) {
				return std::nullopt;
			}
			// A short block may start with an embedded name the tail would reach
			if (it->second.bCompressed || it->second.size <= a_count + 257) {
				auto bytes = Read(a_key);
				if (bytes && bytes->size() > a_count) {
					bytes->erase(bytes->begin(), bytes->end() - static_cast<std::ptrdiff_t>(a_count));
				}
				return bytes;
			}
			std::ifstream file(_path, std::ios::binary);
			std::vector<char> out(a_count);
			file.seekg(it->second.offset + it->second.size - a_count);
			if (!file.read(out.data(), static_cast<std::streamsize>(out.size()))) {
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

	constexpr std::array kBaseGame{ "Skyrim.esm", "Update.esm", "Dawnguard.esm", "HearthFires.esm", "Dragonborn.esm" };

	// The plugins the game loads, in order: the base game and DLC, Skyrim.ccc's, then plugins.txt's active ones
	std::vector<std::string> LoadOrder(const Instance& a_instance, Vfs& a_vfs)
	{
		std::vector<std::string> out;
		const auto add = [&](const std::string& a_name) {
			if (!a_name.empty() && a_vfs.Loose(Lower(a_name)) && std::ranges::find(out, Lower(a_name)) == out.end()) {
				out.push_back(Lower(a_name));
			}
		};
		for (const auto* name : kBaseGame) {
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

	// A form across plugins: its plugin's index in Records::plugins, high, and its id in that plugin
	using FormKey = std::uint64_t;

	// The records a race's skin is made of
	struct Records
	{
		struct Addon
		{
			std::uint32_t slots = 0;
			std::array<std::string, 2> models;  // male, female
			std::array<FormKey, 2> skins{};     // their texture sets
			FormKey race = 0;
			std::vector<FormKey> races;  // the others it is made for
		};
		struct Race
		{
			FormKey skin = 0;
			std::array<std::string, 2> skeletons;  // male, female
			std::array<std::vector<FormKey>, 2> headParts;  // male, female
			std::string name;  // its FULL, else its editor ID
			bool bPlayable = false;
		};
		struct HeadPart
		{
			std::uint32_t type = 0;
			FormKey textures = 0;
			std::string model;
		};

		std::vector<std::string> plugins{ "" };  // lowercase; 0 is none, so a FormKey of 0 is none
		std::map<FormKey, std::array<std::string, 8>> textureSets;
		std::map<FormKey, std::vector<FormKey>> armors;
		std::map<FormKey, Addon> addons;
		std::map<FormKey, Race> races;
		std::map<FormKey, HeadPart> headParts;
		std::map<FormKey, std::vector<FormKey>> armorKeywords;
		std::map<FormKey, std::string> names;     // an armor's FULL else editor ID, an addon's editor ID
		std::map<FormKey, std::string> keywords;  // their editor IDs
		std::vector<FormKey> schlongs;            // the armors SOS's addon quests register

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

	// One plugin's records of the types a race's skin uses; false when it cannot be read
	bool ReadPlugin(const std::vector<char>& a_file, const std::string& a_name, Records& a_out)
	{
		static const std::set<std::string_view> kTypes{ "TXST", "ARMO", "ARMA", "RACE", "HDPT", "KYWD", "QUST" };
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
			if (a_type == "TXST") {
				auto& maps = a_out.textureSets[form] = {};
				ForFields(a_data, [&](std::string_view a_field, std::string_view a_value) {
					if (a_field.starts_with("TX0") && a_field[3] >= '0' && a_field[3] <= '7') {
						maps[static_cast<std::size_t>(a_field[3] - '0')] = ZString(a_value);
					}
				});
			} else if (a_type == "ARMO") {
				auto& addons = a_out.armors[form] = {};
				ForFields(a_data, [&](std::string_view a_field, std::string_view a_value) {
					if (a_field == "MODL") {
						addons.push_back(key(a_value));
					} else if (a_field == "KWDA") {
						for (std::size_t at = 0; at + 4 <= a_value.size(); at += 4) {
							a_out.armorKeywords[form].push_back(key(a_value.substr(at, 4)));
						}
					} else if (a_field == "EDID" || (a_field == "FULL" && !bLocalized)) {
						a_out.names[form] = ZString(a_value);
					}
				});
			} else if (a_type == "KYWD") {
				ForFields(a_data, [&](std::string_view a_field, std::string_view a_value) {
					if (a_field == "EDID") {
						a_out.keywords[form] = ZString(a_value);
					}
				});
			} else if (a_type == "QUST") {
				ForFields(a_data, [&](std::string_view a_field, std::string_view a_value) {
					if (a_field != "VMAD" || a_value.size() < 6) {
						return;
					}
					// Its scripts and their properties: SOS's addon quest names its schlong armor in SOS_Addon_Genitals
					const bool bStatus = static_cast<std::int16_t>(U16(a_value.data())) >= 4;
					const auto objectFormat = U16(a_value.data() + 2);
					std::size_t at = 6;
					const auto fits = [&](std::size_t a_size) { return at + a_size <= a_value.size(); };
					const auto text = [&]() -> std::optional<std::string_view> {
						if (!fits(2)) {
							return std::nullopt;
						}
						const std::size_t size = U16(a_value.data() + at);
						at += 2;
						if (!fits(size)) {
							return std::nullopt;
						}
						at += size;
						return a_value.substr(at - size, size);
					};
					for (auto scripts = U16(a_value.data() + 4); scripts > 0; --scripts) {
						const auto script = text();
						if (!script || !fits(bStatus + 2u)) {
							return;
						}
						at += bStatus;
						const bool bSos = Lower(std::string(*script)) == "sos_addonquest_script";
						auto properties = U16(a_value.data() + at);
						at += 2;
						for (; properties > 0; --properties) {
							const auto name = text();
							if (!name || !fits(1u + bStatus)) {
								return;
							}
							const auto type = static_cast<std::uint8_t>(a_value[at]);
							at += 1u + bStatus;
							// 1 object, 2 string, 3 int, 4 float, 5 bool; 11 to 15 arrays of them behind a count
							std::size_t count = 1;
							if (type >= 11 && type <= 15) {
								if (!fits(4)) {
									return;
								}
								count = U32(a_value.data() + at);
								at += 4;
							}
							const auto element = type >= 11 ? type - 10 : type;
							if (element == 1 && type == 1 && bSos && *name == "SOS_Addon_Genitals" && fits(8)) {
								a_out.schlongs.push_back(key(a_value.substr(at + (objectFormat == 1 ? 0 : 4), 4)));
							}
							for (std::size_t i = 0; i < count; ++i) {
								if (element == 2) {
									if (!text()) {
										return;
									}
									continue;
								}
								const std::size_t size = element == 1 ? 8 : element == 3 || element == 4 ? 4 : element == 5 ? 1 : 0;
								if (size == 0 || !fits(size)) {
									return;
								}
								at += size;
							}
						}
					}
				});
			} else if (a_type == "ARMA") {
				auto& addon = a_out.addons[form] = {};
				ForFields(a_data, [&](std::string_view a_field, std::string_view a_value) {
					if (a_field == "EDID") {
						a_out.names[form] = ZString(a_value);
					} else if ((a_field == "BOD2" || a_field == "BODT") && a_value.size() >= 4) {
						addon.slots = U32(a_value.data());
					} else if (a_field == "MOD2" || a_field == "MOD3") {
						addon.models[a_field == "MOD3"] = ZString(a_value);
					} else if (a_field == "NAM0" || a_field == "NAM1") {
						addon.skins[a_field == "NAM1"] = key(a_value);
					} else if (a_field == "RNAM") {
						addon.race = key(a_value);
					} else if (a_field == "MODL") {
						addon.races.push_back(key(a_value));
					}
				});
			} else if (a_type == "RACE") {
				auto& race = a_out.races[form] = {};
				std::string editorId;
				std::size_t sex = 0;  // MNAM and FNAM mark whose ANAM or HEAD follows
				ForFields(a_data, [&](std::string_view a_field, std::string_view a_value) {
					if (a_field == "WNAM") {
						race.skin = key(a_value);
					} else if (a_field == "DATA" && a_value.size() >= 36) {
						race.bPlayable = U32(a_value.data() + 32) & 1;
					} else if (a_field == "MNAM" || a_field == "FNAM") {
						sex = a_field == "FNAM";
					} else if (a_field == "ANAM") {
						race.skeletons[sex] = ZString(a_value);
					} else if (a_field == "HEAD" && a_value.size() >= 4) {
						race.headParts[sex].push_back(key(a_value));
					} else if (a_field == "FULL" && !bLocalized) {
						race.name = ZString(a_value);
					} else if (a_field == "EDID") {
						editorId = ZString(a_value);
					}
				});
				if (race.name.empty()) {
					race.name = editorId;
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
					}
				});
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

	// Every skin texture the table names: its part and map, and the mesh it shows on
	struct Known
	{
		std::vector<std::pair<int, int>> slots;
		std::map<int, std::string> meshes;  // a mesh for each part it is, under Data: what the preview draws it on
	};
	using KnownTextures = std::unordered_map<std::string, Known>;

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
		std::array<std::string, kParts.size()> meshes;  // the mesh each part shows on, under Data, for the preview
		bool bRace = false;  // a race's variant of the base skin
		bool bRsv = false;   // RSV's
		bool bNpc = false;   // an NPC's own skin
		bool bNewRace = false;  // a race a mod adds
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

	// A set's name in DCMF: "<kind> - Default" for the original, "<kind> - <mod>" for a replacer of it, the kind alone for RSV
	std::string SetName(const Replacer& a_replacer)
	{
		if (a_replacer.bRsv) {
			return a_replacer.kind;
		}
		return a_replacer.kind + " - " + (a_replacer.bDefault ? "Default" : a_replacer.title);
	}

	// Every skin texture the tool knows, by its path under Textures: the row kind it goes in, the parts it skins and its map. The vanilla paths
	// are the game's own files, UBE's its body and head
	struct SkinPath
	{
		std::string_view path;
		std::string_view kind;
		std::vector<int> parts;
		int map;
		bool bKey = true;  // only this kind has it: a mod's row of the kind needs one
	};

	const std::vector<SkinPath>& SkinPaths()
	{
		static const std::vector<SkinPath> paths{
		{ "actors\\character\\female\\femalebody_1.dds", "Female", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\female\\femalebody_1_msn.dds", "Female", { kBody, kFeet }, kNormal },
		{ "actors\\character\\female\\femalebody_1_s.dds", "Female", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\female\\femalebody_1_sk.dds", "Female", { kBody, kFeet }, kSubsurface },
		{ "actors\\character\\female\\femalehands_1.dds", "Female", { kHands }, kDiffuse },
		{ "actors\\character\\female\\femalehands_1_msn.dds", "Female", { kHands }, kNormal },
		{ "actors\\character\\female\\femalehands_1_s.dds", "Female", { kHands }, kSpecular },
		{ "actors\\character\\female\\femalehands_1_sk.dds", "Female", { kHands }, kSubsurface },
		{ "actors\\character\\female\\femalehead.dds", "Female", { kHead }, kDiffuse },
		{ "actors\\character\\female\\femalehead_msn.dds", "Female", { kHead }, kNormal },
		{ "actors\\character\\female\\femalehead_s.dds", "Female", { kHead }, kSpecular },
		{ "actors\\character\\female\\femalehead_sk.dds", "Female", { kHead }, kSubsurface },
		{ "actors\\character\\male\\malebody_1.dds", "Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\male\\malebody_1_msn.dds", "Male", { kBody, kFeet }, kNormal },
		{ "actors\\character\\male\\malebody_1_s.dds", "Male", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\male\\malebody_1_sk.dds", "Male", { kBody, kFeet }, kSubsurface },
		{ "actors\\character\\male\\malehands_1.dds", "Male", { kHands }, kDiffuse },
		{ "actors\\character\\male\\malehands_1_msn.dds", "Male", { kHands }, kNormal },
		{ "actors\\character\\male\\malehands_1_s.dds", "Male", { kHands }, kSpecular },
		{ "actors\\character\\male\\malehands_1_sk.dds", "Male", { kHands }, kSubsurface },
		{ "actors\\character\\male\\malehead.dds", "Male", { kHead }, kDiffuse },
		{ "actors\\character\\male\\malehead_msn.dds", "Male", { kHead }, kNormal },
		{ "actors\\character\\male\\malehead_s.dds", "Male", { kHead }, kSpecular },
		{ "actors\\character\\male\\malehead_sk.dds", "Male", { kHead }, kSubsurface },
		{ "actors\\character\\femaleold\\femalebody_1_msn.dds", "Old Female", { kBody, kFeet }, kNormal },
		{ "actors\\character\\femaleold\\femalehands_1_msn.dds", "Old Female", { kHands }, kNormal },
		{ "actors\\character\\femaleold\\femalehead_msn.dds", "Old Female", { kHead }, kNormal },
		{ "actors\\character\\maleold\\malebody_1_msn.dds", "Old Male", { kBody, kFeet }, kNormal },
		{ "actors\\character\\maleold\\malehands_1_msn.dds", "Old Male", { kHands }, kNormal },
		{ "actors\\character\\maleold\\malehead_msn.dds", "Old Male", { kHead }, kNormal },
		{ "actors\\character\\femaleorc\\femaleheadorc_msn.dds", "Orc Female", { kHead }, kNormal },
		{ "actors\\character\\orcmale\\maleheadorc_msn.dds", "Orc Male", { kHead }, kNormal },
		// NPCs with a skin of their own: the race the game gives them names their files
		{ "actors\\character\\female\\astridbody.dds", "Astrid", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\female\\astridbody_msn.dds", "Astrid", { kBody, kFeet }, kNormal },
		{ "actors\\character\\female\\astridbody_s.dds", "Astrid", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\female\\astridhands.dds", "Astrid", { kHands }, kDiffuse },
		{ "actors\\character\\female\\astridhands_msn.dds", "Astrid", { kHands }, kNormal },
		{ "actors\\character\\female\\astridhands_s.dds", "Astrid", { kHands }, kSpecular },
		{ "actors\\character\\female\\astridhead.dds", "Astrid", { kHead }, kDiffuse },
		{ "actors\\character\\female\\astridhead_msn.dds", "Astrid", { kHead }, kNormal },
		{ "actors\\character\\female\\astridhead_s.dds", "Astrid", { kHead }, kSpecular },
		{ "actors\\character\\female\\femalebodyafflicted.dds", "Afflicted Female", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\male\\malehandsafflicted.dds", "Afflicted Female", { kHands }, kDiffuse, false },
		{ "actors\\character\\female\\femaleheadafflicted.dds", "Afflicted Female", { kHead }, kDiffuse },
		{ "actors\\character\\male\\malebodyafflicted.dds", "Afflicted Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\male\\malehandsafflicted.dds", "Afflicted Male", { kHands }, kDiffuse },
		{ "actors\\character\\male\\maleheadafflicted.dds", "Afflicted Male", { kHead }, kDiffuse },
		{ "actors\\character\\male\\malebodysnowelf.dds", "Snow Elf Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\male\\malehandssnowelf.dds", "Snow Elf Male", { kHands }, kDiffuse },
		{ "actors\\character\\male\\maleheadsnowelf.dds", "Snow Elf Male", { kHead }, kDiffuse },
		{ "actors\\character\\argonianfemale\\argonianfemalebody.dds", "Argonian Female", { kBody, kFeet, kTail }, kDiffuse },
		{ "actors\\character\\argonianfemale\\argonianfemalebody_msn.dds", "Argonian Female", { kBody, kFeet, kTail }, kNormal },
		{ "actors\\character\\argonianfemale\\argonianfemalebody_s.dds", "Argonian Female", { kBody, kFeet, kTail }, kSpecular },
		{ "actors\\character\\argonianfemale\\argonianfemalehands.dds", "Argonian Female", { kHands }, kDiffuse },
		{ "actors\\character\\argonianfemale\\argonianfemalehands_msn.dds", "Argonian Female", { kHands }, kNormal },
		{ "actors\\character\\argonianfemale\\argonianfemalehands_s.dds", "Argonian Female", { kHands }, kSpecular },
		{ "actors\\character\\argonianfemale\\argonianfemalehead.dds", "Argonian Female", { kHead }, kDiffuse },
		{ "actors\\character\\argonianfemale\\argonianfemalehead_msn.dds", "Argonian Female", { kHead }, kNormal },
		{ "actors\\character\\argonianfemale\\argonianfemalehead_s.dds", "Argonian Female", { kHead }, kSpecular },
		{ "actors\\character\\argonianmale\\argonianmalebody.dds", "Argonian Male", { kBody, kFeet, kTail }, kDiffuse },
		{ "actors\\character\\argonianmale\\argonianmalebody_msn.dds", "Argonian Male", { kBody, kFeet, kTail }, kNormal },
		{ "actors\\character\\argonianmale\\argonianmalebody_s.dds", "Argonian Male", { kBody, kFeet, kTail }, kSpecular },
		{ "actors\\character\\argonianmale\\argonianmalehands.dds", "Argonian Male", { kHands }, kDiffuse },
		{ "actors\\character\\argonianmale\\argonianmalehands_msn.dds", "Argonian Male", { kHands }, kNormal },
		{ "actors\\character\\argonianmale\\argonianmalehands_s.dds", "Argonian Male", { kHands }, kSpecular },
		{ "actors\\character\\argonianmale\\argonianmalehead.dds", "Argonian Male", { kHead }, kDiffuse },
		{ "actors\\character\\argonianmale\\argonianmalehead_msn.dds", "Argonian Male", { kHead }, kNormal },
		{ "actors\\character\\argonianmale\\argonianmalehead_s.dds", "Argonian Male", { kHead }, kSpecular },
		{ "actors\\character\\argonianmale\\argonianmouth.dds", "Argonian Male", { kMouth }, kDiffuse },
		{ "actors\\character\\argonianmale\\argonianmouth_msn.dds", "Argonian Male", { kMouth }, kNormal },
		{ "actors\\character\\argonianmale\\argonianmouth_s.dds", "Argonian Male", { kMouth }, kSpecular },
		{ "actors\\character\\khajiitfemale\\femalebody.dds", "Khajiit Female", { kBody, kFeet, kTail }, kDiffuse },
		{ "actors\\character\\khajiitfemale\\femalebody_msn.dds", "Khajiit Female", { kBody, kFeet, kTail }, kNormal },
		{ "actors\\character\\khajiitfemale\\femalebody_s.dds", "Khajiit Female", { kBody, kFeet, kTail }, kSpecular },
		{ "actors\\character\\khajiitfemale\\femalehands.dds", "Khajiit Female", { kHands }, kDiffuse },
		{ "actors\\character\\khajiitfemale\\femalehands_msn.dds", "Khajiit Female", { kHands }, kNormal },
		{ "actors\\character\\khajiitfemale\\femalehands_s.dds", "Khajiit Female", { kHands }, kSpecular },
		{ "actors\\character\\khajiitfemale\\femalehead.dds", "Khajiit Female", { kHead }, kDiffuse },
		{ "actors\\character\\khajiitfemale\\femalehead_msn.dds", "Khajiit Female", { kHead }, kNormal },
		{ "actors\\character\\khajiitfemale\\femalehead_s.dds", "Khajiit Female", { kHead }, kSpecular },
		{ "actors\\character\\khajiitmale\\bodymale.dds", "Khajiit Male", { kBody, kFeet, kTail }, kDiffuse },
		{ "actors\\character\\khajiitmale\\bodymale_msn.dds", "Khajiit Male", { kBody, kFeet, kTail }, kNormal },
		{ "actors\\character\\khajiitmale\\bodymale_s.dds", "Khajiit Male", { kBody, kFeet, kTail }, kSpecular },
		{ "actors\\character\\khajiitmale\\handsmale.dds", "Khajiit Male", { kHands }, kDiffuse },
		{ "actors\\character\\khajiitmale\\handsmale_msn.dds", "Khajiit Male", { kHands }, kNormal },
		{ "actors\\character\\khajiitmale\\handsmale_s.dds", "Khajiit Male", { kHands }, kSpecular },
		{ "actors\\character\\khajiitmale\\khajiitmalehead.dds", "Khajiit Male", { kHead }, kDiffuse },
		{ "actors\\character\\khajiitmale\\khajiitmalehead_msn.dds", "Khajiit Male", { kHead }, kNormal },
		{ "actors\\character\\khajiitmale\\khajiitmalehead_s.dds", "Khajiit Male", { kHead }, kSpecular },
		{ "actors\\character\\khajiitmale\\khajiitmouth.dds", "Khajiit Male", { kMouth }, kDiffuse },
		{ "actors\\character\\khajiitmale\\khajiitmouth_msn.dds", "Khajiit Male", { kMouth }, kNormal },
		{ "actors\\character\\khajiitmale\\khajiitmouth_s.dds", "Khajiit Male", { kMouth }, kSpecular },
		{ "actors\\character\\bretonfemale\\femalehead_msn.dds", "Breton Female", { kHead }, kNormal },
		{ "actors\\character\\bretonmale\\malehead_msn.dds", "Breton Male", { kHead }, kNormal },
		{ "actors\\character\\darkelffemale\\femalehead_msn.dds", "Dark Elf Female", { kHead }, kNormal },
		{ "actors\\character\\darkelfmale\\malehead_msn.dds", "Dark Elf Male", { kHead }, kNormal },
		{ "actors\\character\\highelffemale\\femalehead_msn.dds", "High Elf Female", { kHead }, kNormal },
		{ "actors\\character\\highelfmale\\malehead_msn.dds", "High Elf Male", { kHead }, kNormal },
		{ "actors\\character\\imperialfemale\\femalehead_msn.dds", "Imperial Female", { kHead }, kNormal },
		{ "actors\\character\\imperialmale\\malehead_msn.dds", "Imperial Male", { kHead }, kNormal },
		{ "actors\\character\\redguardfemale\\femalehead_msn.dds", "Redguard Female", { kHead }, kNormal },
		{ "actors\\character\\redguardmale\\malehead_msn.dds", "Redguard Male", { kHead }, kNormal },
		{ "actors\\character\\woodelfmale\\malehead_msn.dds", "Wood Elf Male", { kHead }, kNormal },
		{ "!ube\\body\\femalebody_1_d.dds", "UBE", { kBody, kHands, kFeet }, kDiffuse },
		{ "!ube\\body\\femalebody_1_n.dds", "UBE", { kBody, kHands, kFeet }, kNormal },
		{ "!ube\\body\\femalebody_1_sk.dds", "UBE", { kBody, kHands, kFeet }, kSubsurface },
		{ "!ube\\body\\malebody_1_d.dds", "UBE", { kPenis }, kDiffuse },
		{ "!ube\\body\\malebody_1_n.dds", "UBE", { kPenis }, kNormal },
		{ "!ube\\head\\femalehead_d.dds", "UBE", { kHead }, kDiffuse },
		{ "!ube\\head\\femalehead_n.dds", "UBE", { kHead }, kNormal },
		{ "!ube\\head\\femalehead_sk.dds", "UBE", { kHead }, kSubsurface },
		// RSV's looks, Rule Based Skin Distribution's way: each folder's own diffuse and specular, the subsurface RSV's sex folder shares, an
		// age's head normal for its Old and Young kinds; files another look has too are no key
		{ "actors\\character\\rsv\\nordfemale\\femalehead.dds", "RSV Nord Female", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\nordfemale\\femalehead_s.dds", "RSV Nord Female", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\nordfemale\\femalebody_1.dds", "RSV Nord Female", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\nordfemale\\femalebody_1_s.dds", "RSV Nord Female", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\nordfemale\\femalehands_1.dds", "RSV Nord Female", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\nordfemale\\femalehands_1_s.dds", "RSV Nord Female", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Nord Female", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Nord Female", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Nord Female", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\nordfemale\\femalehead.dds", "RSV Nord Female Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordfemale\\femalehead_s.dds", "RSV Nord Female Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\nordfemale\\femalebody_1.dds", "RSV Nord Female Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordfemale\\femalebody_1_s.dds", "RSV Nord Female Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\nordfemale\\femalehands_1.dds", "RSV Nord Female Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordfemale\\femalehands_1_s.dds", "RSV Nord Female Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Nord Female Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Nord Female Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Nord Female Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\nordfemale\\femalehead_msn.dds", "RSV Nord Female Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\nordfemale\\femalehead.dds", "RSV Nord Female Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordfemale\\femalehead_s.dds", "RSV Nord Female Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\nordfemale\\femalebody_1.dds", "RSV Nord Female Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordfemale\\femalebody_1_s.dds", "RSV Nord Female Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\nordfemale\\femalehands_1.dds", "RSV Nord Female Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordfemale\\femalehands_1_s.dds", "RSV Nord Female Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Nord Female Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Nord Female Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Nord Female Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\nordfemale\\femalehead_msn.dds", "RSV Nord Female Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\nordfemale\\femaleheadvampire.dds", "RSV Nord Female Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\nordfemale\\femaleheadvampire_s.dds", "RSV Nord Female Vampire", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\nordfemale\\femalebody_1.dds", "RSV Nord Female Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordfemale\\femalebody_1_s.dds", "RSV Nord Female Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\nordfemale\\femalehands_1.dds", "RSV Nord Female Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordfemale\\femalehands_1_s.dds", "RSV Nord Female Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Nord Female Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Nord Female Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Nord Female Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\nordfemale\\femaleheadvampire.dds", "RSV Nord Female Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordfemale\\femaleheadvampire_s.dds", "RSV Nord Female Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\nordfemale\\femalebody_1.dds", "RSV Nord Female Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordfemale\\femalebody_1_s.dds", "RSV Nord Female Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\nordfemale\\femalehands_1.dds", "RSV Nord Female Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordfemale\\femalehands_1_s.dds", "RSV Nord Female Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Nord Female Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Nord Female Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Nord Female Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\nordfemale\\femaleheadvampire_msn.dds", "RSV Nord Female Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\nordfemale\\femaleheadvampire.dds", "RSV Nord Female Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordfemale\\femaleheadvampire_s.dds", "RSV Nord Female Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\nordfemale\\femalebody_1.dds", "RSV Nord Female Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordfemale\\femalebody_1_s.dds", "RSV Nord Female Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\nordfemale\\femalehands_1.dds", "RSV Nord Female Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordfemale\\femalehands_1_s.dds", "RSV Nord Female Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Nord Female Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Nord Female Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Nord Female Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\nordfemale\\femaleheadvampire_msn.dds", "RSV Nord Female Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\bretonfemale\\femalehead.dds", "RSV Breton Female", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\bretonfemale\\femalehead_s.dds", "RSV Breton Female", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\bretonfemale\\femalebody_1.dds", "RSV Breton Female", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\bretonfemale\\femalebody_1_s.dds", "RSV Breton Female", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\bretonfemale\\femalehands_1.dds", "RSV Breton Female", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\bretonfemale\\femalehands_1_s.dds", "RSV Breton Female", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Breton Female", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Breton Female", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Breton Female", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalehead.dds", "RSV Breton Female Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalehead_s.dds", "RSV Breton Female Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalebody_1.dds", "RSV Breton Female Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalebody_1_s.dds", "RSV Breton Female Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalehands_1.dds", "RSV Breton Female Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalehands_1_s.dds", "RSV Breton Female Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Breton Female Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Breton Female Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Breton Female Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\bretonfemale\\femalehead_msn.dds", "RSV Breton Female Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\bretonfemale\\femalehead.dds", "RSV Breton Female Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalehead_s.dds", "RSV Breton Female Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalebody_1.dds", "RSV Breton Female Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalebody_1_s.dds", "RSV Breton Female Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalehands_1.dds", "RSV Breton Female Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalehands_1_s.dds", "RSV Breton Female Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Breton Female Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Breton Female Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Breton Female Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\bretonfemale\\femalehead_msn.dds", "RSV Breton Female Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\bretonfemale\\femaleheadvampire.dds", "RSV Breton Female Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\bretonfemale\\femaleheadvampire_s.dds", "RSV Breton Female Vampire", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\bretonfemale\\femalebody_1.dds", "RSV Breton Female Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalebody_1_s.dds", "RSV Breton Female Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalehands_1.dds", "RSV Breton Female Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalehands_1_s.dds", "RSV Breton Female Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Breton Female Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Breton Female Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Breton Female Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\bretonfemale\\femaleheadvampire.dds", "RSV Breton Female Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonfemale\\femaleheadvampire_s.dds", "RSV Breton Female Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalebody_1.dds", "RSV Breton Female Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalebody_1_s.dds", "RSV Breton Female Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalehands_1.dds", "RSV Breton Female Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalehands_1_s.dds", "RSV Breton Female Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Breton Female Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Breton Female Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Breton Female Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\bretonfemale\\femaleheadvampire_msn.dds", "RSV Breton Female Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\bretonfemale\\femaleheadvampire.dds", "RSV Breton Female Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonfemale\\femaleheadvampire_s.dds", "RSV Breton Female Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalebody_1.dds", "RSV Breton Female Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalebody_1_s.dds", "RSV Breton Female Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalehands_1.dds", "RSV Breton Female Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonfemale\\femalehands_1_s.dds", "RSV Breton Female Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Breton Female Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Breton Female Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Breton Female Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\bretonfemale\\femaleheadvampire_msn.dds", "RSV Breton Female Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\darkelffemale\\femalehead.dds", "RSV Dark Elf Female", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\darkelffemale\\femalehead_s.dds", "RSV Dark Elf Female", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\darkelffemale\\femalebody_1.dds", "RSV Dark Elf Female", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\darkelffemale\\femalebody_1_s.dds", "RSV Dark Elf Female", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\darkelffemale\\femalehands_1.dds", "RSV Dark Elf Female", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\darkelffemale\\femalehands_1_s.dds", "RSV Dark Elf Female", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Dark Elf Female", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Dark Elf Female", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Dark Elf Female", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehead.dds", "RSV Dark Elf Female Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehead_s.dds", "RSV Dark Elf Female Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalebody_1.dds", "RSV Dark Elf Female Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalebody_1_s.dds", "RSV Dark Elf Female Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehands_1.dds", "RSV Dark Elf Female Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehands_1_s.dds", "RSV Dark Elf Female Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Dark Elf Female Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Dark Elf Female Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Dark Elf Female Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\darkelffemale\\femalehead_msn.dds", "RSV Dark Elf Female Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\darkelffemale\\femalehead.dds", "RSV Dark Elf Female Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehead_s.dds", "RSV Dark Elf Female Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalebody_1.dds", "RSV Dark Elf Female Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalebody_1_s.dds", "RSV Dark Elf Female Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehands_1.dds", "RSV Dark Elf Female Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehands_1_s.dds", "RSV Dark Elf Female Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Dark Elf Female Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Dark Elf Female Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Dark Elf Female Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\darkelffemale\\femalehead_msn.dds", "RSV Dark Elf Female Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\darkelffemale\\femaleheadvampire.dds", "RSV Dark Elf Female Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\darkelffemale\\femaleheadvampire_s.dds", "RSV Dark Elf Female Vampire", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\darkelffemale\\femalebody_1.dds", "RSV Dark Elf Female Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalebody_1_s.dds", "RSV Dark Elf Female Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehands_1.dds", "RSV Dark Elf Female Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehands_1_s.dds", "RSV Dark Elf Female Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Dark Elf Female Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Dark Elf Female Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Dark Elf Female Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\darkelffemale\\femaleheadvampire.dds", "RSV Dark Elf Female Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femaleheadvampire_s.dds", "RSV Dark Elf Female Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalebody_1.dds", "RSV Dark Elf Female Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalebody_1_s.dds", "RSV Dark Elf Female Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehands_1.dds", "RSV Dark Elf Female Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehands_1_s.dds", "RSV Dark Elf Female Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Dark Elf Female Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Dark Elf Female Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Dark Elf Female Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\darkelffemale\\femaleheadvampire_msn.dds", "RSV Dark Elf Female Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\darkelffemale\\femaleheadvampire.dds", "RSV Dark Elf Female Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femaleheadvampire_s.dds", "RSV Dark Elf Female Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalebody_1.dds", "RSV Dark Elf Female Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalebody_1_s.dds", "RSV Dark Elf Female Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehands_1.dds", "RSV Dark Elf Female Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehands_1_s.dds", "RSV Dark Elf Female Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Dark Elf Female Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Dark Elf Female Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Dark Elf Female Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\darkelffemale\\femaleheadvampire_msn.dds", "RSV Dark Elf Female Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\darkelffemale\\femaleheadfantasy.dds", "RSV Dark Elf Female Fantasy", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\darkelffemale\\femaleheadfantasy_s.dds", "RSV Dark Elf Female Fantasy", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\darkelffemale\\femalebodyfantasy_1.dds", "RSV Dark Elf Female Fantasy", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\darkelffemale\\femalebodyfantasy_1_s.dds", "RSV Dark Elf Female Fantasy", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\darkelffemale\\femalehandsfantasy_1.dds", "RSV Dark Elf Female Fantasy", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\darkelffemale\\femalehandsfantasy_1_s.dds", "RSV Dark Elf Female Fantasy", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Dark Elf Female Fantasy", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Dark Elf Female Fantasy", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Dark Elf Female Fantasy", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\darkelffemale\\femaleheadfantasy.dds", "RSV Dark Elf Female Fantasy Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femaleheadfantasy_s.dds", "RSV Dark Elf Female Fantasy Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalebodyfantasy_1.dds", "RSV Dark Elf Female Fantasy Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalebodyfantasy_1_s.dds", "RSV Dark Elf Female Fantasy Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehandsfantasy_1.dds", "RSV Dark Elf Female Fantasy Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehandsfantasy_1_s.dds", "RSV Dark Elf Female Fantasy Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Dark Elf Female Fantasy Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Dark Elf Female Fantasy Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Dark Elf Female Fantasy Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\darkelffemale\\femaleheadfantasy_msn.dds", "RSV Dark Elf Female Fantasy Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\darkelffemale\\femaleheadfantasy.dds", "RSV Dark Elf Female Fantasy Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femaleheadfantasy_s.dds", "RSV Dark Elf Female Fantasy Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalebodyfantasy_1.dds", "RSV Dark Elf Female Fantasy Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalebodyfantasy_1_s.dds", "RSV Dark Elf Female Fantasy Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehandsfantasy_1.dds", "RSV Dark Elf Female Fantasy Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelffemale\\femalehandsfantasy_1_s.dds", "RSV Dark Elf Female Fantasy Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Dark Elf Female Fantasy Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Dark Elf Female Fantasy Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Dark Elf Female Fantasy Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\darkelffemale\\femaleheadfantasy_msn.dds", "RSV Dark Elf Female Fantasy Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\highelffemale\\femalehead.dds", "RSV High Elf Female", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\highelffemale\\femalehead_s.dds", "RSV High Elf Female", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\highelffemale\\femalebody_1.dds", "RSV High Elf Female", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\highelffemale\\femalebody_1_s.dds", "RSV High Elf Female", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\highelffemale\\femalehands_1.dds", "RSV High Elf Female", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\highelffemale\\femalehands_1_s.dds", "RSV High Elf Female", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV High Elf Female", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV High Elf Female", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV High Elf Female", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehead.dds", "RSV High Elf Female Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehead_s.dds", "RSV High Elf Female Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\highelffemale\\femalebody_1.dds", "RSV High Elf Female Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalebody_1_s.dds", "RSV High Elf Female Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehands_1.dds", "RSV High Elf Female Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehands_1_s.dds", "RSV High Elf Female Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV High Elf Female Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV High Elf Female Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV High Elf Female Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\highelffemale\\femalehead_msn.dds", "RSV High Elf Female Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\highelffemale\\femalehead.dds", "RSV High Elf Female Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehead_s.dds", "RSV High Elf Female Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\highelffemale\\femalebody_1.dds", "RSV High Elf Female Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalebody_1_s.dds", "RSV High Elf Female Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehands_1.dds", "RSV High Elf Female Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehands_1_s.dds", "RSV High Elf Female Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV High Elf Female Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV High Elf Female Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV High Elf Female Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\highelffemale\\femalehead_msn.dds", "RSV High Elf Female Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\highelffemale\\femaleheadvampire.dds", "RSV High Elf Female Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\highelffemale\\femaleheadvampire_s.dds", "RSV High Elf Female Vampire", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\highelffemale\\femalebody_1.dds", "RSV High Elf Female Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalebody_1_s.dds", "RSV High Elf Female Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehands_1.dds", "RSV High Elf Female Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehands_1_s.dds", "RSV High Elf Female Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV High Elf Female Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV High Elf Female Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV High Elf Female Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\highelffemale\\femaleheadvampire.dds", "RSV High Elf Female Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femaleheadvampire_s.dds", "RSV High Elf Female Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\highelffemale\\femalebody_1.dds", "RSV High Elf Female Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalebody_1_s.dds", "RSV High Elf Female Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehands_1.dds", "RSV High Elf Female Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehands_1_s.dds", "RSV High Elf Female Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV High Elf Female Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV High Elf Female Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV High Elf Female Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\highelffemale\\femaleheadvampire_msn.dds", "RSV High Elf Female Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\highelffemale\\femaleheadvampire.dds", "RSV High Elf Female Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femaleheadvampire_s.dds", "RSV High Elf Female Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\highelffemale\\femalebody_1.dds", "RSV High Elf Female Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalebody_1_s.dds", "RSV High Elf Female Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehands_1.dds", "RSV High Elf Female Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehands_1_s.dds", "RSV High Elf Female Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV High Elf Female Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV High Elf Female Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV High Elf Female Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\highelffemale\\femaleheadvampire_msn.dds", "RSV High Elf Female Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\highelffemale\\femaleheadfantasy.dds", "RSV High Elf Female Fantasy", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\highelffemale\\femaleheadfantasy_s.dds", "RSV High Elf Female Fantasy", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\highelffemale\\femalebodyfantasy_1.dds", "RSV High Elf Female Fantasy", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\highelffemale\\femalebodyfantasy_1_s.dds", "RSV High Elf Female Fantasy", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\highelffemale\\femalehandsfantasy_1.dds", "RSV High Elf Female Fantasy", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\highelffemale\\femalehandsfantasy_1_s.dds", "RSV High Elf Female Fantasy", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV High Elf Female Fantasy", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV High Elf Female Fantasy", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV High Elf Female Fantasy", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\highelffemale\\femaleheadfantasy.dds", "RSV High Elf Female Fantasy Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femaleheadfantasy_s.dds", "RSV High Elf Female Fantasy Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\highelffemale\\femalebodyfantasy_1.dds", "RSV High Elf Female Fantasy Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalebodyfantasy_1_s.dds", "RSV High Elf Female Fantasy Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehandsfantasy_1.dds", "RSV High Elf Female Fantasy Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehandsfantasy_1_s.dds", "RSV High Elf Female Fantasy Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV High Elf Female Fantasy Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV High Elf Female Fantasy Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV High Elf Female Fantasy Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\highelffemale\\femaleheadfantasy_msn.dds", "RSV High Elf Female Fantasy Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\highelffemale\\femaleheadfantasy.dds", "RSV High Elf Female Fantasy Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femaleheadfantasy_s.dds", "RSV High Elf Female Fantasy Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\highelffemale\\femalebodyfantasy_1.dds", "RSV High Elf Female Fantasy Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalebodyfantasy_1_s.dds", "RSV High Elf Female Fantasy Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehandsfantasy_1.dds", "RSV High Elf Female Fantasy Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelffemale\\femalehandsfantasy_1_s.dds", "RSV High Elf Female Fantasy Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV High Elf Female Fantasy Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV High Elf Female Fantasy Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV High Elf Female Fantasy Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\highelffemale\\femaleheadfantasy_msn.dds", "RSV High Elf Female Fantasy Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\imperialfemale\\femalehead.dds", "RSV Imperial Female", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\imperialfemale\\femalehead_s.dds", "RSV Imperial Female", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\imperialfemale\\femalebody_1.dds", "RSV Imperial Female", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\imperialfemale\\femalebody_1_s.dds", "RSV Imperial Female", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\imperialfemale\\femalehands_1.dds", "RSV Imperial Female", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\imperialfemale\\femalehands_1_s.dds", "RSV Imperial Female", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Imperial Female", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Imperial Female", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Imperial Female", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalehead.dds", "RSV Imperial Female Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalehead_s.dds", "RSV Imperial Female Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalebody_1.dds", "RSV Imperial Female Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalebody_1_s.dds", "RSV Imperial Female Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalehands_1.dds", "RSV Imperial Female Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalehands_1_s.dds", "RSV Imperial Female Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Imperial Female Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Imperial Female Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Imperial Female Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\imperialfemale\\femalehead_msn.dds", "RSV Imperial Female Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\imperialfemale\\femalehead.dds", "RSV Imperial Female Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalehead_s.dds", "RSV Imperial Female Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalebody_1.dds", "RSV Imperial Female Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalebody_1_s.dds", "RSV Imperial Female Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalehands_1.dds", "RSV Imperial Female Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalehands_1_s.dds", "RSV Imperial Female Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Imperial Female Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Imperial Female Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Imperial Female Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\imperialfemale\\femalehead_msn.dds", "RSV Imperial Female Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\imperialfemale\\femaleheadvampire.dds", "RSV Imperial Female Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\imperialfemale\\femaleheadvampire_s.dds", "RSV Imperial Female Vampire", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\imperialfemale\\femalebody_1.dds", "RSV Imperial Female Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalebody_1_s.dds", "RSV Imperial Female Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalehands_1.dds", "RSV Imperial Female Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalehands_1_s.dds", "RSV Imperial Female Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Imperial Female Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Imperial Female Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Imperial Female Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\imperialfemale\\femaleheadvampire.dds", "RSV Imperial Female Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialfemale\\femaleheadvampire_s.dds", "RSV Imperial Female Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalebody_1.dds", "RSV Imperial Female Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalebody_1_s.dds", "RSV Imperial Female Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalehands_1.dds", "RSV Imperial Female Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalehands_1_s.dds", "RSV Imperial Female Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Imperial Female Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Imperial Female Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Imperial Female Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\imperialfemale\\femaleheadvampire_msn.dds", "RSV Imperial Female Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\imperialfemale\\femaleheadvampire.dds", "RSV Imperial Female Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialfemale\\femaleheadvampire_s.dds", "RSV Imperial Female Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalebody_1.dds", "RSV Imperial Female Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalebody_1_s.dds", "RSV Imperial Female Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalehands_1.dds", "RSV Imperial Female Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialfemale\\femalehands_1_s.dds", "RSV Imperial Female Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Imperial Female Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Imperial Female Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Imperial Female Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\imperialfemale\\femaleheadvampire_msn.dds", "RSV Imperial Female Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\redguardfemale\\femalehead.dds", "RSV Redguard Female", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\redguardfemale\\femalehead_s.dds", "RSV Redguard Female", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\redguardfemale\\femalebody_1.dds", "RSV Redguard Female", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\redguardfemale\\femalebody_1_s.dds", "RSV Redguard Female", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\redguardfemale\\femalehands_1.dds", "RSV Redguard Female", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\redguardfemale\\femalehands_1_s.dds", "RSV Redguard Female", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Redguard Female", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Redguard Female", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Redguard Female", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalehead.dds", "RSV Redguard Female Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalehead_s.dds", "RSV Redguard Female Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalebody_1.dds", "RSV Redguard Female Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalebody_1_s.dds", "RSV Redguard Female Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalehands_1.dds", "RSV Redguard Female Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalehands_1_s.dds", "RSV Redguard Female Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Redguard Female Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Redguard Female Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Redguard Female Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\redguardfemale\\femalehead_msn.dds", "RSV Redguard Female Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\redguardfemale\\femalehead.dds", "RSV Redguard Female Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalehead_s.dds", "RSV Redguard Female Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalebody_1.dds", "RSV Redguard Female Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalebody_1_s.dds", "RSV Redguard Female Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalehands_1.dds", "RSV Redguard Female Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalehands_1_s.dds", "RSV Redguard Female Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Redguard Female Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Redguard Female Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Redguard Female Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\redguardfemale\\femalehead_msn.dds", "RSV Redguard Female Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\redguardfemale\\femaleheadvampire.dds", "RSV Redguard Female Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\redguardfemale\\femaleheadvampire_s.dds", "RSV Redguard Female Vampire", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\redguardfemale\\femalebody_1.dds", "RSV Redguard Female Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalebody_1_s.dds", "RSV Redguard Female Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalehands_1.dds", "RSV Redguard Female Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalehands_1_s.dds", "RSV Redguard Female Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Redguard Female Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Redguard Female Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Redguard Female Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\redguardfemale\\femaleheadvampire.dds", "RSV Redguard Female Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardfemale\\femaleheadvampire_s.dds", "RSV Redguard Female Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalebody_1.dds", "RSV Redguard Female Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalebody_1_s.dds", "RSV Redguard Female Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalehands_1.dds", "RSV Redguard Female Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalehands_1_s.dds", "RSV Redguard Female Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Redguard Female Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Redguard Female Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Redguard Female Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\redguardfemale\\femaleheadvampire_msn.dds", "RSV Redguard Female Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\redguardfemale\\femaleheadvampire.dds", "RSV Redguard Female Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardfemale\\femaleheadvampire_s.dds", "RSV Redguard Female Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalebody_1.dds", "RSV Redguard Female Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalebody_1_s.dds", "RSV Redguard Female Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalehands_1.dds", "RSV Redguard Female Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardfemale\\femalehands_1_s.dds", "RSV Redguard Female Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Redguard Female Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Redguard Female Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Redguard Female Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\redguardfemale\\femaleheadvampire_msn.dds", "RSV Redguard Female Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\woodelffemale\\femalehead.dds", "RSV Wood Elf Female", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\woodelffemale\\femalehead_s.dds", "RSV Wood Elf Female", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\woodelffemale\\femalebody_1.dds", "RSV Wood Elf Female", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\woodelffemale\\femalebody_1_s.dds", "RSV Wood Elf Female", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\woodelffemale\\femalehands_1.dds", "RSV Wood Elf Female", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\woodelffemale\\femalehands_1_s.dds", "RSV Wood Elf Female", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Wood Elf Female", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Wood Elf Female", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Wood Elf Female", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehead.dds", "RSV Wood Elf Female Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehead_s.dds", "RSV Wood Elf Female Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalebody_1.dds", "RSV Wood Elf Female Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalebody_1_s.dds", "RSV Wood Elf Female Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehands_1.dds", "RSV Wood Elf Female Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehands_1_s.dds", "RSV Wood Elf Female Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Wood Elf Female Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Wood Elf Female Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Wood Elf Female Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\woodelffemale\\femalehead_msn.dds", "RSV Wood Elf Female Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\woodelffemale\\femalehead.dds", "RSV Wood Elf Female Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehead_s.dds", "RSV Wood Elf Female Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalebody_1.dds", "RSV Wood Elf Female Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalebody_1_s.dds", "RSV Wood Elf Female Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehands_1.dds", "RSV Wood Elf Female Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehands_1_s.dds", "RSV Wood Elf Female Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Wood Elf Female Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Wood Elf Female Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Wood Elf Female Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\woodelffemale\\femalehead_msn.dds", "RSV Wood Elf Female Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\woodelffemale\\femaleheadvampire.dds", "RSV Wood Elf Female Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\woodelffemale\\femaleheadvampire_s.dds", "RSV Wood Elf Female Vampire", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\woodelffemale\\femalebody_1.dds", "RSV Wood Elf Female Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalebody_1_s.dds", "RSV Wood Elf Female Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehands_1.dds", "RSV Wood Elf Female Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehands_1_s.dds", "RSV Wood Elf Female Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Wood Elf Female Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Wood Elf Female Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Wood Elf Female Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\woodelffemale\\femaleheadvampire.dds", "RSV Wood Elf Female Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femaleheadvampire_s.dds", "RSV Wood Elf Female Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalebody_1.dds", "RSV Wood Elf Female Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalebody_1_s.dds", "RSV Wood Elf Female Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehands_1.dds", "RSV Wood Elf Female Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehands_1_s.dds", "RSV Wood Elf Female Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Wood Elf Female Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Wood Elf Female Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Wood Elf Female Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\woodelffemale\\femaleheadvampire_msn.dds", "RSV Wood Elf Female Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\woodelffemale\\femaleheadvampire.dds", "RSV Wood Elf Female Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femaleheadvampire_s.dds", "RSV Wood Elf Female Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalebody_1.dds", "RSV Wood Elf Female Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalebody_1_s.dds", "RSV Wood Elf Female Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehands_1.dds", "RSV Wood Elf Female Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehands_1_s.dds", "RSV Wood Elf Female Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Wood Elf Female Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Wood Elf Female Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Wood Elf Female Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\woodelffemale\\femaleheadvampire_msn.dds", "RSV Wood Elf Female Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\woodelffemale\\femaleheadfantasy.dds", "RSV Wood Elf Female Fantasy", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\woodelffemale\\femaleheadfantasy_s.dds", "RSV Wood Elf Female Fantasy", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\woodelffemale\\femalebodyfantasy_1.dds", "RSV Wood Elf Female Fantasy", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\woodelffemale\\femalebodyfantasy_1_s.dds", "RSV Wood Elf Female Fantasy", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\woodelffemale\\femalehandsfantasy_1.dds", "RSV Wood Elf Female Fantasy", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\woodelffemale\\femalehandsfantasy_1_s.dds", "RSV Wood Elf Female Fantasy", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Wood Elf Female Fantasy", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Wood Elf Female Fantasy", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Wood Elf Female Fantasy", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\woodelffemale\\femaleheadfantasy.dds", "RSV Wood Elf Female Fantasy Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femaleheadfantasy_s.dds", "RSV Wood Elf Female Fantasy Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalebodyfantasy_1.dds", "RSV Wood Elf Female Fantasy Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalebodyfantasy_1_s.dds", "RSV Wood Elf Female Fantasy Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehandsfantasy_1.dds", "RSV Wood Elf Female Fantasy Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehandsfantasy_1_s.dds", "RSV Wood Elf Female Fantasy Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Wood Elf Female Fantasy Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Wood Elf Female Fantasy Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Wood Elf Female Fantasy Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\woodelffemale\\femaleheadfantasy_msn.dds", "RSV Wood Elf Female Fantasy Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\woodelffemale\\femaleheadfantasy.dds", "RSV Wood Elf Female Fantasy Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femaleheadfantasy_s.dds", "RSV Wood Elf Female Fantasy Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalebodyfantasy_1.dds", "RSV Wood Elf Female Fantasy Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalebodyfantasy_1_s.dds", "RSV Wood Elf Female Fantasy Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehandsfantasy_1.dds", "RSV Wood Elf Female Fantasy Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelffemale\\femalehandsfantasy_1_s.dds", "RSV Wood Elf Female Fantasy Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Wood Elf Female Fantasy Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Wood Elf Female Fantasy Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Wood Elf Female Fantasy Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\woodelffemale\\femaleheadfantasy_msn.dds", "RSV Wood Elf Female Fantasy Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\asianfemale\\femalehead.dds", "RSV Asian Female", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\asianfemale\\femalehead_s.dds", "RSV Asian Female", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\asianfemale\\femalebody_1.dds", "RSV Asian Female", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\asianfemale\\femalebody_1_s.dds", "RSV Asian Female", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\asianfemale\\femalehands_1.dds", "RSV Asian Female", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\asianfemale\\femalehands_1_s.dds", "RSV Asian Female", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Asian Female", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Asian Female", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Asian Female", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\asianfemale\\femalehead.dds", "RSV Asian Female Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianfemale\\femalehead_s.dds", "RSV Asian Female Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\asianfemale\\femalebody_1.dds", "RSV Asian Female Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianfemale\\femalebody_1_s.dds", "RSV Asian Female Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\asianfemale\\femalehands_1.dds", "RSV Asian Female Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianfemale\\femalehands_1_s.dds", "RSV Asian Female Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Asian Female Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Asian Female Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Asian Female Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\asianfemale\\femalehead_msn.dds", "RSV Asian Female Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\asianfemale\\femalehead.dds", "RSV Asian Female Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianfemale\\femalehead_s.dds", "RSV Asian Female Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\asianfemale\\femalebody_1.dds", "RSV Asian Female Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianfemale\\femalebody_1_s.dds", "RSV Asian Female Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\asianfemale\\femalehands_1.dds", "RSV Asian Female Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianfemale\\femalehands_1_s.dds", "RSV Asian Female Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Asian Female Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Asian Female Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Asian Female Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\asianfemale\\femalehead_msn.dds", "RSV Asian Female Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\asianfemale\\femaleheadvampire.dds", "RSV Asian Female Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\asianfemale\\femaleheadvampire_s.dds", "RSV Asian Female Vampire", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\asianfemale\\femalebody_1.dds", "RSV Asian Female Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianfemale\\femalebody_1_s.dds", "RSV Asian Female Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\asianfemale\\femalehands_1.dds", "RSV Asian Female Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianfemale\\femalehands_1_s.dds", "RSV Asian Female Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Asian Female Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Asian Female Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Asian Female Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\asianfemale\\femaleheadvampire.dds", "RSV Asian Female Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianfemale\\femaleheadvampire_s.dds", "RSV Asian Female Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\asianfemale\\femalebody_1.dds", "RSV Asian Female Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianfemale\\femalebody_1_s.dds", "RSV Asian Female Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\asianfemale\\femalehands_1.dds", "RSV Asian Female Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianfemale\\femalehands_1_s.dds", "RSV Asian Female Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Asian Female Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Asian Female Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Asian Female Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\asianfemale\\femaleheadvampire_msn.dds", "RSV Asian Female Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\asianfemale\\femaleheadvampire.dds", "RSV Asian Female Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianfemale\\femaleheadvampire_s.dds", "RSV Asian Female Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\asianfemale\\femalebody_1.dds", "RSV Asian Female Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianfemale\\femalebody_1_s.dds", "RSV Asian Female Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\asianfemale\\femalehands_1.dds", "RSV Asian Female Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianfemale\\femalehands_1_s.dds", "RSV Asian Female Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Asian Female Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Asian Female Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Asian Female Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\asianfemale\\femaleheadvampire_msn.dds", "RSV Asian Female Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\dremorafemale\\femalehead.dds", "RSV Dremora Female", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\dremorafemale\\femalehead_s.dds", "RSV Dremora Female", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\dremorafemale\\femalebody_1.dds", "RSV Dremora Female", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\dremorafemale\\femalebody_1_s.dds", "RSV Dremora Female", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\dremorafemale\\femalehands_1.dds", "RSV Dremora Female", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\dremorafemale\\femalehands_1_s.dds", "RSV Dremora Female", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Dremora Female", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Dremora Female", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Dremora Female", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehead.dds", "RSV Orc Female", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\femaleorc\\femalehead_s.dds", "RSV Orc Female", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\femaleorc\\femalebody_1.dds", "RSV Orc Female", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\femaleorc\\femalebody_1_s.dds", "RSV Orc Female", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\femaleorc\\femalehands_1.dds", "RSV Orc Female", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\femaleorc\\femalehands_1_s.dds", "RSV Orc Female", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Orc Female", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Orc Female", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Orc Female", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehead.dds", "RSV Orc Female Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehead_s.dds", "RSV Orc Female Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\femaleorc\\femalebody_1.dds", "RSV Orc Female Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalebody_1_s.dds", "RSV Orc Female Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehands_1.dds", "RSV Orc Female Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehands_1_s.dds", "RSV Orc Female Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Orc Female Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Orc Female Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Orc Female Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\femaleorc\\femalehead_msn.dds", "RSV Orc Female Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\femaleorc\\femalehead.dds", "RSV Orc Female Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehead_s.dds", "RSV Orc Female Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\femaleorc\\femalebody_1.dds", "RSV Orc Female Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalebody_1_s.dds", "RSV Orc Female Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehands_1.dds", "RSV Orc Female Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehands_1_s.dds", "RSV Orc Female Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Orc Female Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Orc Female Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Orc Female Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\femaleorc\\femalehead_msn.dds", "RSV Orc Female Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\femaleorc\\femaleheadvampire.dds", "RSV Orc Female Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\femaleorc\\femaleheadvampire_s.dds", "RSV Orc Female Vampire", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\femaleorc\\femalebody_1.dds", "RSV Orc Female Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalebody_1_s.dds", "RSV Orc Female Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehands_1.dds", "RSV Orc Female Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehands_1_s.dds", "RSV Orc Female Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Orc Female Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Orc Female Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Orc Female Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\femaleorc\\femaleheadvampire.dds", "RSV Orc Female Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femaleheadvampire_s.dds", "RSV Orc Female Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\femaleorc\\femalebody_1.dds", "RSV Orc Female Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalebody_1_s.dds", "RSV Orc Female Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehands_1.dds", "RSV Orc Female Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehands_1_s.dds", "RSV Orc Female Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Orc Female Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Orc Female Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Orc Female Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\femaleorc\\femaleheadvampire_msn.dds", "RSV Orc Female Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\femaleorc\\femaleheadvampire.dds", "RSV Orc Female Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femaleheadvampire_s.dds", "RSV Orc Female Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\femaleorc\\femalebody_1.dds", "RSV Orc Female Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalebody_1_s.dds", "RSV Orc Female Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehands_1.dds", "RSV Orc Female Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehands_1_s.dds", "RSV Orc Female Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Orc Female Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Orc Female Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Orc Female Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\femaleorc\\femaleheadvampire_msn.dds", "RSV Orc Female Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\femaleorc\\femaleheadfantasy.dds", "RSV Orc Female Fantasy", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\femaleorc\\femaleheadfantasy_s.dds", "RSV Orc Female Fantasy", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\femaleorc\\femalebodyfantasy_1.dds", "RSV Orc Female Fantasy", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\femaleorc\\femalebodyfantasy_1_s.dds", "RSV Orc Female Fantasy", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\femaleorc\\femalehandsfantasy_1.dds", "RSV Orc Female Fantasy", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\femaleorc\\femalehandsfantasy_1_s.dds", "RSV Orc Female Fantasy", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Orc Female Fantasy", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Orc Female Fantasy", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Orc Female Fantasy", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\femaleorc\\femaleheadfantasy.dds", "RSV Orc Female Fantasy Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femaleheadfantasy_s.dds", "RSV Orc Female Fantasy Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\femaleorc\\femalebodyfantasy_1.dds", "RSV Orc Female Fantasy Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalebodyfantasy_1_s.dds", "RSV Orc Female Fantasy Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehandsfantasy_1.dds", "RSV Orc Female Fantasy Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehandsfantasy_1_s.dds", "RSV Orc Female Fantasy Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Orc Female Fantasy Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Orc Female Fantasy Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Orc Female Fantasy Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\femaleorc\\femaleheadfantasy_msn.dds", "RSV Orc Female Fantasy Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\femaleorc\\femaleheadfantasy.dds", "RSV Orc Female Fantasy Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femaleheadfantasy_s.dds", "RSV Orc Female Fantasy Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\femaleorc\\femalebodyfantasy_1.dds", "RSV Orc Female Fantasy Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalebodyfantasy_1_s.dds", "RSV Orc Female Fantasy Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehandsfantasy_1.dds", "RSV Orc Female Fantasy Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\femaleorc\\femalehandsfantasy_1_s.dds", "RSV Orc Female Fantasy Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Orc Female Fantasy Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Orc Female Fantasy Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Orc Female Fantasy Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\femaleorc\\femaleheadfantasy_msn.dds", "RSV Orc Female Fantasy Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\afflictedfemale\\femaleheadafflicted.dds", "RSV Afflicted Female", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\afflictedfemale\\femaleheadafflicted_s.dds", "RSV Afflicted Female", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\afflictedfemale\\femalebodyafflicted.dds", "RSV Afflicted Female", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\afflictedfemale\\femalebodyafflicted_s.dds", "RSV Afflicted Female", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\afflictedfemale\\femalehandsafflicted.dds", "RSV Afflicted Female", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\afflictedfemale\\femalehandsafflicted_s.dds", "RSV Afflicted Female", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Afflicted Female", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Afflicted Female", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Afflicted Female", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\femaleold\\femalehead.dds", "RSV Old Female", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\femaleold\\femalehead_s.dds", "RSV Old Female", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\femaleold\\femalebody_1.dds", "RSV Old Female", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\femaleold\\femalebody_1_s.dds", "RSV Old Female", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\femaleold\\femalehands_1.dds", "RSV Old Female", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\femaleold\\femalehands_1_s.dds", "RSV Old Female", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femalehead_sk.dds", "RSV Old Female", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Old Female", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Old Female", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\vampirebeastfemale\\femaleheadvampire.dds", "RSV Vampire Beast Female", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\vampirebeastfemale\\femaleheadvampire_s.dds", "RSV Vampire Beast Female", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\vampirebeastfemale\\femalebody_1.dds", "RSV Vampire Beast Female", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\vampirebeastfemale\\femalebody_1_s.dds", "RSV Vampire Beast Female", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\vampirebeastfemale\\femalehands_1.dds", "RSV Vampire Beast Female", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\vampirebeastfemale\\femalehands_1_s.dds", "RSV Vampire Beast Female", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\female\\femaleheadvampire_sk.dds", "RSV Vampire Beast Female", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalebody_1_sk.dds", "RSV Vampire Beast Female", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\female\\femalehands_1_sk.dds", "RSV Vampire Beast Female", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\nordmale\\malehead.dds", "RSV Nord Male", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\nordmale\\malehead_s.dds", "RSV Nord Male", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\nordmale\\malebody_1.dds", "RSV Nord Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\nordmale\\malebody_1_s.dds", "RSV Nord Male", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\nordmale\\malehands_1.dds", "RSV Nord Male", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\nordmale\\malehands_1_s.dds", "RSV Nord Male", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Nord Male", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Nord Male", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Nord Male", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\nordmale\\malehead.dds", "RSV Nord Male Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordmale\\malehead_s.dds", "RSV Nord Male Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\nordmale\\malebody_1.dds", "RSV Nord Male Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordmale\\malebody_1_s.dds", "RSV Nord Male Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\nordmale\\malehands_1.dds", "RSV Nord Male Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordmale\\malehands_1_s.dds", "RSV Nord Male Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Nord Male Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Nord Male Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Nord Male Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\nordmale\\malehead_msn.dds", "RSV Nord Male Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\nordmale\\malehead.dds", "RSV Nord Male Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordmale\\malehead_s.dds", "RSV Nord Male Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\nordmale\\malebody_1.dds", "RSV Nord Male Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordmale\\malebody_1_s.dds", "RSV Nord Male Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\nordmale\\malehands_1.dds", "RSV Nord Male Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordmale\\malehands_1_s.dds", "RSV Nord Male Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Nord Male Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Nord Male Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Nord Male Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\nordmale\\malehead_msn.dds", "RSV Nord Male Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\nordmale\\maleheadvampire.dds", "RSV Nord Male Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\nordmale\\malehead_s.dds", "RSV Nord Male Vampire", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\nordmale\\malebody_1.dds", "RSV Nord Male Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordmale\\malebody_1_s.dds", "RSV Nord Male Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\nordmale\\malehands_1.dds", "RSV Nord Male Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordmale\\malehands_1_s.dds", "RSV Nord Male Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Nord Male Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Nord Male Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Nord Male Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\nordmale\\maleheadvampire.dds", "RSV Nord Male Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordmale\\malehead_s.dds", "RSV Nord Male Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\nordmale\\malebody_1.dds", "RSV Nord Male Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordmale\\malebody_1_s.dds", "RSV Nord Male Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\nordmale\\malehands_1.dds", "RSV Nord Male Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordmale\\malehands_1_s.dds", "RSV Nord Male Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Nord Male Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Nord Male Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Nord Male Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\nordmale\\maleheadvampire_msn.dds", "RSV Nord Male Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\nordmale\\maleheadvampire.dds", "RSV Nord Male Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordmale\\malehead_s.dds", "RSV Nord Male Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\nordmale\\malebody_1.dds", "RSV Nord Male Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordmale\\malebody_1_s.dds", "RSV Nord Male Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\nordmale\\malehands_1.dds", "RSV Nord Male Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\nordmale\\malehands_1_s.dds", "RSV Nord Male Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Nord Male Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Nord Male Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Nord Male Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\nordmale\\maleheadvampire_msn.dds", "RSV Nord Male Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\bretonmale\\malehead.dds", "RSV Breton Male", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\bretonmale\\malehead_s.dds", "RSV Breton Male", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\bretonmale\\malebody_1.dds", "RSV Breton Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\bretonmale\\malebody_1_s.dds", "RSV Breton Male", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\bretonmale\\malehands_1.dds", "RSV Breton Male", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\bretonmale\\malehands_1_s.dds", "RSV Breton Male", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Breton Male", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Breton Male", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Breton Male", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\bretonmale\\malehead.dds", "RSV Breton Male Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonmale\\malehead_s.dds", "RSV Breton Male Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonmale\\malebody_1.dds", "RSV Breton Male Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonmale\\malebody_1_s.dds", "RSV Breton Male Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonmale\\malehands_1.dds", "RSV Breton Male Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonmale\\malehands_1_s.dds", "RSV Breton Male Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Breton Male Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Breton Male Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Breton Male Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\bretonmale\\malehead_msn.dds", "RSV Breton Male Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\bretonmale\\malehead.dds", "RSV Breton Male Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonmale\\malehead_s.dds", "RSV Breton Male Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonmale\\malebody_1.dds", "RSV Breton Male Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonmale\\malebody_1_s.dds", "RSV Breton Male Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonmale\\malehands_1.dds", "RSV Breton Male Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonmale\\malehands_1_s.dds", "RSV Breton Male Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Breton Male Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Breton Male Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Breton Male Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\bretonmale\\malehead_msn.dds", "RSV Breton Male Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\bretonmale\\maleheadvampire.dds", "RSV Breton Male Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\bretonmale\\malehead_s.dds", "RSV Breton Male Vampire", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonmale\\malebody_1.dds", "RSV Breton Male Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonmale\\malebody_1_s.dds", "RSV Breton Male Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonmale\\malehands_1.dds", "RSV Breton Male Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonmale\\malehands_1_s.dds", "RSV Breton Male Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Breton Male Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Breton Male Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Breton Male Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\bretonmale\\maleheadvampire.dds", "RSV Breton Male Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonmale\\malehead_s.dds", "RSV Breton Male Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonmale\\malebody_1.dds", "RSV Breton Male Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonmale\\malebody_1_s.dds", "RSV Breton Male Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonmale\\malehands_1.dds", "RSV Breton Male Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonmale\\malehands_1_s.dds", "RSV Breton Male Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Breton Male Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Breton Male Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Breton Male Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\bretonmale\\maleheadvampire_msn.dds", "RSV Breton Male Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\bretonmale\\maleheadvampire.dds", "RSV Breton Male Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonmale\\malehead_s.dds", "RSV Breton Male Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonmale\\malebody_1.dds", "RSV Breton Male Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonmale\\malebody_1_s.dds", "RSV Breton Male Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\bretonmale\\malehands_1.dds", "RSV Breton Male Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\bretonmale\\malehands_1_s.dds", "RSV Breton Male Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Breton Male Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Breton Male Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Breton Male Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\bretonmale\\maleheadvampire_msn.dds", "RSV Breton Male Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\darkelfmale\\malehead.dds", "RSV Dark Elf Male", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\darkelfmale\\malehead_s.dds", "RSV Dark Elf Male", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\darkelfmale\\malebody_1.dds", "RSV Dark Elf Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\darkelfmale\\malebody_1_s.dds", "RSV Dark Elf Male", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\darkelfmale\\malehands_1.dds", "RSV Dark Elf Male", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\darkelfmale\\malehands_1_s.dds", "RSV Dark Elf Male", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Dark Elf Male", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Dark Elf Male", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Dark Elf Male", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehead.dds", "RSV Dark Elf Male Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehead_s.dds", "RSV Dark Elf Male Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelfmale\\malebody_1.dds", "RSV Dark Elf Male Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malebody_1_s.dds", "RSV Dark Elf Male Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehands_1.dds", "RSV Dark Elf Male Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehands_1_s.dds", "RSV Dark Elf Male Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Dark Elf Male Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Dark Elf Male Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Dark Elf Male Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\darkelfmale\\malehead_msn.dds", "RSV Dark Elf Male Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\darkelfmale\\malehead.dds", "RSV Dark Elf Male Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehead_s.dds", "RSV Dark Elf Male Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelfmale\\malebody_1.dds", "RSV Dark Elf Male Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malebody_1_s.dds", "RSV Dark Elf Male Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehands_1.dds", "RSV Dark Elf Male Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehands_1_s.dds", "RSV Dark Elf Male Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Dark Elf Male Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Dark Elf Male Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Dark Elf Male Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\darkelfmale\\malehead_msn.dds", "RSV Dark Elf Male Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\darkelfmale\\maleheadvampire.dds", "RSV Dark Elf Male Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\darkelfmale\\malehead_s.dds", "RSV Dark Elf Male Vampire", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelfmale\\malebody_1.dds", "RSV Dark Elf Male Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malebody_1_s.dds", "RSV Dark Elf Male Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehands_1.dds", "RSV Dark Elf Male Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehands_1_s.dds", "RSV Dark Elf Male Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Dark Elf Male Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Dark Elf Male Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Dark Elf Male Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\darkelfmale\\maleheadvampire.dds", "RSV Dark Elf Male Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehead_s.dds", "RSV Dark Elf Male Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelfmale\\malebody_1.dds", "RSV Dark Elf Male Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malebody_1_s.dds", "RSV Dark Elf Male Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehands_1.dds", "RSV Dark Elf Male Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehands_1_s.dds", "RSV Dark Elf Male Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Dark Elf Male Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Dark Elf Male Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Dark Elf Male Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\darkelfmale\\maleheadvampire_msn.dds", "RSV Dark Elf Male Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\darkelfmale\\maleheadvampire.dds", "RSV Dark Elf Male Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehead_s.dds", "RSV Dark Elf Male Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelfmale\\malebody_1.dds", "RSV Dark Elf Male Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malebody_1_s.dds", "RSV Dark Elf Male Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehands_1.dds", "RSV Dark Elf Male Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehands_1_s.dds", "RSV Dark Elf Male Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Dark Elf Male Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Dark Elf Male Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Dark Elf Male Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\darkelfmale\\maleheadvampire_msn.dds", "RSV Dark Elf Male Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\darkelfmale\\maleheadfantasy.dds", "RSV Dark Elf Male Fantasy", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\darkelfmale\\maleheadfantasy_s.dds", "RSV Dark Elf Male Fantasy", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\darkelfmale\\malebodyfantasy_1.dds", "RSV Dark Elf Male Fantasy", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\darkelfmale\\malebodyfantasy_1_s.dds", "RSV Dark Elf Male Fantasy", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\darkelfmale\\malehandsfantasy_1.dds", "RSV Dark Elf Male Fantasy", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\darkelfmale\\malehandsfantasy_1_s.dds", "RSV Dark Elf Male Fantasy", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Dark Elf Male Fantasy", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Dark Elf Male Fantasy", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Dark Elf Male Fantasy", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\darkelfmale\\maleheadfantasy.dds", "RSV Dark Elf Male Fantasy Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\maleheadfantasy_s.dds", "RSV Dark Elf Male Fantasy Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelfmale\\malebodyfantasy_1.dds", "RSV Dark Elf Male Fantasy Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malebodyfantasy_1_s.dds", "RSV Dark Elf Male Fantasy Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehandsfantasy_1.dds", "RSV Dark Elf Male Fantasy Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehandsfantasy_1_s.dds", "RSV Dark Elf Male Fantasy Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Dark Elf Male Fantasy Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Dark Elf Male Fantasy Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Dark Elf Male Fantasy Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\darkelfmale\\maleheadfantasy_msn.dds", "RSV Dark Elf Male Fantasy Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\darkelfmale\\maleheadfantasy.dds", "RSV Dark Elf Male Fantasy Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\maleheadfantasy_s.dds", "RSV Dark Elf Male Fantasy Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelfmale\\malebodyfantasy_1.dds", "RSV Dark Elf Male Fantasy Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malebodyfantasy_1_s.dds", "RSV Dark Elf Male Fantasy Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehandsfantasy_1.dds", "RSV Dark Elf Male Fantasy Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\darkelfmale\\malehandsfantasy_1_s.dds", "RSV Dark Elf Male Fantasy Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Dark Elf Male Fantasy Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Dark Elf Male Fantasy Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Dark Elf Male Fantasy Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\darkelfmale\\maleheadfantasy_msn.dds", "RSV Dark Elf Male Fantasy Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\highelfmale\\malehead.dds", "RSV High Elf Male", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\highelfmale\\malehead_s.dds", "RSV High Elf Male", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\highelfmale\\malebody_1.dds", "RSV High Elf Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\highelfmale\\malebody_1_s.dds", "RSV High Elf Male", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\highelfmale\\malehands_1.dds", "RSV High Elf Male", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\highelfmale\\malehands_1_s.dds", "RSV High Elf Male", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV High Elf Male", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV High Elf Male", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV High Elf Male", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\highelfmale\\malehead.dds", "RSV High Elf Male Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malehead_s.dds", "RSV High Elf Male Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\highelfmale\\malebody_1.dds", "RSV High Elf Male Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malebody_1_s.dds", "RSV High Elf Male Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\highelfmale\\malehands_1.dds", "RSV High Elf Male Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malehands_1_s.dds", "RSV High Elf Male Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV High Elf Male Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV High Elf Male Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV High Elf Male Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\highelfmale\\malehead_msn.dds", "RSV High Elf Male Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\highelfmale\\malehead.dds", "RSV High Elf Male Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malehead_s.dds", "RSV High Elf Male Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\highelfmale\\malebody_1.dds", "RSV High Elf Male Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malebody_1_s.dds", "RSV High Elf Male Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\highelfmale\\malehands_1.dds", "RSV High Elf Male Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malehands_1_s.dds", "RSV High Elf Male Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV High Elf Male Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV High Elf Male Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV High Elf Male Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\highelfmale\\malehead_msn.dds", "RSV High Elf Male Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\highelfmale\\maleheadvampire.dds", "RSV High Elf Male Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\highelfmale\\malehead_s.dds", "RSV High Elf Male Vampire", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\highelfmale\\malebody_1.dds", "RSV High Elf Male Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malebody_1_s.dds", "RSV High Elf Male Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\highelfmale\\malehands_1.dds", "RSV High Elf Male Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malehands_1_s.dds", "RSV High Elf Male Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV High Elf Male Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV High Elf Male Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV High Elf Male Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\highelfmale\\maleheadvampire.dds", "RSV High Elf Male Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malehead_s.dds", "RSV High Elf Male Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\highelfmale\\malebody_1.dds", "RSV High Elf Male Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malebody_1_s.dds", "RSV High Elf Male Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\highelfmale\\malehands_1.dds", "RSV High Elf Male Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malehands_1_s.dds", "RSV High Elf Male Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV High Elf Male Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV High Elf Male Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV High Elf Male Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\highelfmale\\maleheadvampire_msn.dds", "RSV High Elf Male Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\highelfmale\\maleheadvampire.dds", "RSV High Elf Male Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malehead_s.dds", "RSV High Elf Male Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\highelfmale\\malebody_1.dds", "RSV High Elf Male Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malebody_1_s.dds", "RSV High Elf Male Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\highelfmale\\malehands_1.dds", "RSV High Elf Male Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malehands_1_s.dds", "RSV High Elf Male Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV High Elf Male Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV High Elf Male Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV High Elf Male Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\highelfmale\\maleheadvampire_msn.dds", "RSV High Elf Male Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\highelfmale\\maleheadfantasy.dds", "RSV High Elf Male Fantasy", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\highelfmale\\maleheadfantasy_s.dds", "RSV High Elf Male Fantasy", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\highelfmale\\malebodyfantasy_1.dds", "RSV High Elf Male Fantasy", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\highelfmale\\malebodyfantasy_1_s.dds", "RSV High Elf Male Fantasy", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\highelfmale\\malehandsfantasy_1.dds", "RSV High Elf Male Fantasy", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\highelfmale\\malehandsfantasy_1_s.dds", "RSV High Elf Male Fantasy", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV High Elf Male Fantasy", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV High Elf Male Fantasy", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV High Elf Male Fantasy", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\highelfmale\\maleheadfantasy.dds", "RSV High Elf Male Fantasy Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\maleheadfantasy_s.dds", "RSV High Elf Male Fantasy Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\highelfmale\\malebodyfantasy_1.dds", "RSV High Elf Male Fantasy Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malebodyfantasy_1_s.dds", "RSV High Elf Male Fantasy Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\highelfmale\\malehandsfantasy_1.dds", "RSV High Elf Male Fantasy Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malehandsfantasy_1_s.dds", "RSV High Elf Male Fantasy Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV High Elf Male Fantasy Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV High Elf Male Fantasy Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV High Elf Male Fantasy Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\highelfmale\\maleheadfantasy_msn.dds", "RSV High Elf Male Fantasy Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\highelfmale\\maleheadfantasy.dds", "RSV High Elf Male Fantasy Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\maleheadfantasy_s.dds", "RSV High Elf Male Fantasy Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\highelfmale\\malebodyfantasy_1.dds", "RSV High Elf Male Fantasy Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malebodyfantasy_1_s.dds", "RSV High Elf Male Fantasy Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\highelfmale\\malehandsfantasy_1.dds", "RSV High Elf Male Fantasy Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\highelfmale\\malehandsfantasy_1_s.dds", "RSV High Elf Male Fantasy Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV High Elf Male Fantasy Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV High Elf Male Fantasy Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV High Elf Male Fantasy Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\highelfmale\\maleheadfantasy_msn.dds", "RSV High Elf Male Fantasy Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\imperialmale\\malehead.dds", "RSV Imperial Male", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\imperialmale\\malehead_s.dds", "RSV Imperial Male", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\imperialmale\\malebody_1.dds", "RSV Imperial Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\imperialmale\\malebody_1_s.dds", "RSV Imperial Male", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\imperialmale\\malehands_1.dds", "RSV Imperial Male", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\imperialmale\\malehands_1_s.dds", "RSV Imperial Male", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Imperial Male", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Imperial Male", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Imperial Male", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\imperialmale\\malehead.dds", "RSV Imperial Male Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialmale\\malehead_s.dds", "RSV Imperial Male Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialmale\\malebody_1.dds", "RSV Imperial Male Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialmale\\malebody_1_s.dds", "RSV Imperial Male Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialmale\\malehands_1.dds", "RSV Imperial Male Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialmale\\malehands_1_s.dds", "RSV Imperial Male Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Imperial Male Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Imperial Male Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Imperial Male Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\imperialmale\\malehead_msn.dds", "RSV Imperial Male Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\imperialmale\\malehead.dds", "RSV Imperial Male Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialmale\\malehead_s.dds", "RSV Imperial Male Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialmale\\malebody_1.dds", "RSV Imperial Male Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialmale\\malebody_1_s.dds", "RSV Imperial Male Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialmale\\malehands_1.dds", "RSV Imperial Male Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialmale\\malehands_1_s.dds", "RSV Imperial Male Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Imperial Male Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Imperial Male Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Imperial Male Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\imperialmale\\malehead_msn.dds", "RSV Imperial Male Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\imperialmale\\maleheadvampire.dds", "RSV Imperial Male Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\imperialmale\\malehead_s.dds", "RSV Imperial Male Vampire", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialmale\\malebody_1.dds", "RSV Imperial Male Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialmale\\malebody_1_s.dds", "RSV Imperial Male Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialmale\\malehands_1.dds", "RSV Imperial Male Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialmale\\malehands_1_s.dds", "RSV Imperial Male Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Imperial Male Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Imperial Male Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Imperial Male Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\imperialmale\\maleheadvampire.dds", "RSV Imperial Male Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialmale\\malehead_s.dds", "RSV Imperial Male Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialmale\\malebody_1.dds", "RSV Imperial Male Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialmale\\malebody_1_s.dds", "RSV Imperial Male Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialmale\\malehands_1.dds", "RSV Imperial Male Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialmale\\malehands_1_s.dds", "RSV Imperial Male Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Imperial Male Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Imperial Male Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Imperial Male Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\imperialmale\\maleheadvampire_msn.dds", "RSV Imperial Male Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\imperialmale\\maleheadvampire.dds", "RSV Imperial Male Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialmale\\malehead_s.dds", "RSV Imperial Male Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialmale\\malebody_1.dds", "RSV Imperial Male Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialmale\\malebody_1_s.dds", "RSV Imperial Male Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\imperialmale\\malehands_1.dds", "RSV Imperial Male Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\imperialmale\\malehands_1_s.dds", "RSV Imperial Male Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Imperial Male Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Imperial Male Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Imperial Male Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\imperialmale\\maleheadvampire_msn.dds", "RSV Imperial Male Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\redguardmale\\malehead.dds", "RSV Redguard Male", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\redguardmale\\malehead_s.dds", "RSV Redguard Male", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\redguardmale\\malebody_1.dds", "RSV Redguard Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\redguardmale\\malebody_1_s.dds", "RSV Redguard Male", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\redguardmale\\malehands_1.dds", "RSV Redguard Male", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\redguardmale\\malehands_1_s.dds", "RSV Redguard Male", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Redguard Male", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Redguard Male", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Redguard Male", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\redguardmale\\malehead.dds", "RSV Redguard Male Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardmale\\malehead_s.dds", "RSV Redguard Male Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardmale\\malebody_1.dds", "RSV Redguard Male Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardmale\\malebody_1_s.dds", "RSV Redguard Male Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardmale\\malehands_1.dds", "RSV Redguard Male Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardmale\\malehands_1_s.dds", "RSV Redguard Male Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Redguard Male Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Redguard Male Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Redguard Male Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\redguardmale\\malehead_msn.dds", "RSV Redguard Male Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\redguardmale\\malehead.dds", "RSV Redguard Male Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardmale\\malehead_s.dds", "RSV Redguard Male Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardmale\\malebody_1.dds", "RSV Redguard Male Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardmale\\malebody_1_s.dds", "RSV Redguard Male Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardmale\\malehands_1.dds", "RSV Redguard Male Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardmale\\malehands_1_s.dds", "RSV Redguard Male Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Redguard Male Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Redguard Male Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Redguard Male Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\redguardmale\\malehead_msn.dds", "RSV Redguard Male Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\redguardmale\\maleheadvampire.dds", "RSV Redguard Male Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\redguardmale\\malehead_s.dds", "RSV Redguard Male Vampire", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardmale\\malebody_1.dds", "RSV Redguard Male Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardmale\\malebody_1_s.dds", "RSV Redguard Male Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardmale\\malehands_1.dds", "RSV Redguard Male Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardmale\\malehands_1_s.dds", "RSV Redguard Male Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Redguard Male Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Redguard Male Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Redguard Male Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\redguardmale\\maleheadvampire.dds", "RSV Redguard Male Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardmale\\malehead_s.dds", "RSV Redguard Male Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardmale\\malebody_1.dds", "RSV Redguard Male Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardmale\\malebody_1_s.dds", "RSV Redguard Male Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardmale\\malehands_1.dds", "RSV Redguard Male Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardmale\\malehands_1_s.dds", "RSV Redguard Male Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Redguard Male Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Redguard Male Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Redguard Male Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\redguardmale\\maleheadvampire_msn.dds", "RSV Redguard Male Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\redguardmale\\maleheadvampire.dds", "RSV Redguard Male Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardmale\\malehead_s.dds", "RSV Redguard Male Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardmale\\malebody_1.dds", "RSV Redguard Male Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardmale\\malebody_1_s.dds", "RSV Redguard Male Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\redguardmale\\malehands_1.dds", "RSV Redguard Male Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\redguardmale\\malehands_1_s.dds", "RSV Redguard Male Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Redguard Male Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Redguard Male Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Redguard Male Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\redguardmale\\maleheadvampire_msn.dds", "RSV Redguard Male Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\woodelfmale\\malehead.dds", "RSV Wood Elf Male", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\woodelfmale\\malehead_s.dds", "RSV Wood Elf Male", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\woodelfmale\\malebody_1.dds", "RSV Wood Elf Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\woodelfmale\\malebody_1_s.dds", "RSV Wood Elf Male", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\woodelfmale\\malehands_1.dds", "RSV Wood Elf Male", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\woodelfmale\\malehands_1_s.dds", "RSV Wood Elf Male", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Wood Elf Male", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Wood Elf Male", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Wood Elf Male", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehead.dds", "RSV Wood Elf Male Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehead_s.dds", "RSV Wood Elf Male Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelfmale\\malebody_1.dds", "RSV Wood Elf Male Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malebody_1_s.dds", "RSV Wood Elf Male Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehands_1.dds", "RSV Wood Elf Male Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehands_1_s.dds", "RSV Wood Elf Male Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Wood Elf Male Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Wood Elf Male Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Wood Elf Male Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\woodelfmale\\malehead_msn.dds", "RSV Wood Elf Male Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\woodelfmale\\malehead.dds", "RSV Wood Elf Male Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehead_s.dds", "RSV Wood Elf Male Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelfmale\\malebody_1.dds", "RSV Wood Elf Male Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malebody_1_s.dds", "RSV Wood Elf Male Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehands_1.dds", "RSV Wood Elf Male Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehands_1_s.dds", "RSV Wood Elf Male Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Wood Elf Male Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Wood Elf Male Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Wood Elf Male Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\woodelfmale\\malehead_msn.dds", "RSV Wood Elf Male Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\woodelfmale\\maleheadvampire.dds", "RSV Wood Elf Male Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\woodelfmale\\malehead_s.dds", "RSV Wood Elf Male Vampire", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelfmale\\malebody_1.dds", "RSV Wood Elf Male Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malebody_1_s.dds", "RSV Wood Elf Male Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehands_1.dds", "RSV Wood Elf Male Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehands_1_s.dds", "RSV Wood Elf Male Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Wood Elf Male Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Wood Elf Male Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Wood Elf Male Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\woodelfmale\\maleheadvampire.dds", "RSV Wood Elf Male Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehead_s.dds", "RSV Wood Elf Male Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelfmale\\malebody_1.dds", "RSV Wood Elf Male Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malebody_1_s.dds", "RSV Wood Elf Male Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehands_1.dds", "RSV Wood Elf Male Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehands_1_s.dds", "RSV Wood Elf Male Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Wood Elf Male Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Wood Elf Male Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Wood Elf Male Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\woodelfmale\\maleheadvampire_msn.dds", "RSV Wood Elf Male Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\woodelfmale\\maleheadvampire.dds", "RSV Wood Elf Male Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehead_s.dds", "RSV Wood Elf Male Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelfmale\\malebody_1.dds", "RSV Wood Elf Male Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malebody_1_s.dds", "RSV Wood Elf Male Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehands_1.dds", "RSV Wood Elf Male Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehands_1_s.dds", "RSV Wood Elf Male Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Wood Elf Male Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Wood Elf Male Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Wood Elf Male Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\woodelfmale\\maleheadvampire_msn.dds", "RSV Wood Elf Male Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\woodelfmale\\maleheadfantasy.dds", "RSV Wood Elf Male Fantasy", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\woodelfmale\\maleheadfantasy_s.dds", "RSV Wood Elf Male Fantasy", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\woodelfmale\\malebodyfantasy_1.dds", "RSV Wood Elf Male Fantasy", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\woodelfmale\\malebodyfantasy_1_s.dds", "RSV Wood Elf Male Fantasy", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\woodelfmale\\malehandsfantasy_1.dds", "RSV Wood Elf Male Fantasy", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\woodelfmale\\malehandsfantasy_1_s.dds", "RSV Wood Elf Male Fantasy", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Wood Elf Male Fantasy", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Wood Elf Male Fantasy", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Wood Elf Male Fantasy", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\woodelfmale\\maleheadfantasy.dds", "RSV Wood Elf Male Fantasy Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\maleheadfantasy_s.dds", "RSV Wood Elf Male Fantasy Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelfmale\\malebodyfantasy_1.dds", "RSV Wood Elf Male Fantasy Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malebodyfantasy_1_s.dds", "RSV Wood Elf Male Fantasy Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehandsfantasy_1.dds", "RSV Wood Elf Male Fantasy Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehandsfantasy_1_s.dds", "RSV Wood Elf Male Fantasy Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Wood Elf Male Fantasy Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Wood Elf Male Fantasy Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Wood Elf Male Fantasy Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\woodelfmale\\maleheadfantasy_msn.dds", "RSV Wood Elf Male Fantasy Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\woodelfmale\\maleheadfantasy.dds", "RSV Wood Elf Male Fantasy Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\maleheadfantasy_s.dds", "RSV Wood Elf Male Fantasy Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelfmale\\malebodyfantasy_1.dds", "RSV Wood Elf Male Fantasy Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malebodyfantasy_1_s.dds", "RSV Wood Elf Male Fantasy Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehandsfantasy_1.dds", "RSV Wood Elf Male Fantasy Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\woodelfmale\\malehandsfantasy_1_s.dds", "RSV Wood Elf Male Fantasy Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Wood Elf Male Fantasy Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Wood Elf Male Fantasy Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Wood Elf Male Fantasy Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\woodelfmale\\maleheadfantasy_msn.dds", "RSV Wood Elf Male Fantasy Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\asianmale\\malehead.dds", "RSV Asian Male", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\asianmale\\malehead_s.dds", "RSV Asian Male", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\asianmale\\malebody_1.dds", "RSV Asian Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\asianmale\\malebody_1_s.dds", "RSV Asian Male", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\asianmale\\malehands_1.dds", "RSV Asian Male", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\asianmale\\malehands_1_s.dds", "RSV Asian Male", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Asian Male", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Asian Male", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Asian Male", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\asianmale\\malehead.dds", "RSV Asian Male Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianmale\\malehead_s.dds", "RSV Asian Male Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\asianmale\\malebody_1.dds", "RSV Asian Male Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianmale\\malebody_1_s.dds", "RSV Asian Male Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\asianmale\\malehands_1.dds", "RSV Asian Male Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianmale\\malehands_1_s.dds", "RSV Asian Male Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Asian Male Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Asian Male Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Asian Male Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\asianmale\\malehead_msn.dds", "RSV Asian Male Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\asianmale\\malehead.dds", "RSV Asian Male Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianmale\\malehead_s.dds", "RSV Asian Male Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\asianmale\\malebody_1.dds", "RSV Asian Male Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianmale\\malebody_1_s.dds", "RSV Asian Male Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\asianmale\\malehands_1.dds", "RSV Asian Male Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianmale\\malehands_1_s.dds", "RSV Asian Male Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Asian Male Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Asian Male Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Asian Male Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\asianmale\\malehead_msn.dds", "RSV Asian Male Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\asianmale\\maleheadvampire.dds", "RSV Asian Male Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\asianmale\\malehead_s.dds", "RSV Asian Male Vampire", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\asianmale\\malebody_1.dds", "RSV Asian Male Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianmale\\malebody_1_s.dds", "RSV Asian Male Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\asianmale\\malehands_1.dds", "RSV Asian Male Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianmale\\malehands_1_s.dds", "RSV Asian Male Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Asian Male Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Asian Male Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Asian Male Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\asianmale\\maleheadvampire.dds", "RSV Asian Male Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianmale\\malehead_s.dds", "RSV Asian Male Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\asianmale\\malebody_1.dds", "RSV Asian Male Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianmale\\malebody_1_s.dds", "RSV Asian Male Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\asianmale\\malehands_1.dds", "RSV Asian Male Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianmale\\malehands_1_s.dds", "RSV Asian Male Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Asian Male Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Asian Male Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Asian Male Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\asianmale\\maleheadvampire_msn.dds", "RSV Asian Male Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\asianmale\\maleheadvampire.dds", "RSV Asian Male Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianmale\\malehead_s.dds", "RSV Asian Male Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\asianmale\\malebody_1.dds", "RSV Asian Male Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianmale\\malebody_1_s.dds", "RSV Asian Male Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\asianmale\\malehands_1.dds", "RSV Asian Male Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\asianmale\\malehands_1_s.dds", "RSV Asian Male Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Asian Male Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Asian Male Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Asian Male Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\asianmale\\maleheadvampire_msn.dds", "RSV Asian Male Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\dremoramale\\malehead.dds", "RSV Dremora Male", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\dremoramale\\malehead_s.dds", "RSV Dremora Male", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\dremoramale\\malebody_1.dds", "RSV Dremora Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\dremoramale\\malebody_1_s.dds", "RSV Dremora Male", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\dremoramale\\malehands_1.dds", "RSV Dremora Male", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\dremoramale\\malehands_1_s.dds", "RSV Dremora Male", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Dremora Male", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Dremora Male", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Dremora Male", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\snowmale\\malehead.dds", "RSV Snow Male", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\snowmale\\malehead_s.dds", "RSV Snow Male", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\snowmale\\malebody_1.dds", "RSV Snow Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\snowmale\\malebody_1_s.dds", "RSV Snow Male", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\snowmale\\malehands_1.dds", "RSV Snow Male", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\snowmale\\malehands_1_s.dds", "RSV Snow Male", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Snow Male", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Snow Male", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Snow Male", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\snowmale\\maleheadvampire.dds", "RSV Snow Male Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\snowmale\\maleheadvampire_s.dds", "RSV Snow Male Vampire", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\snowmale\\malebody_1.dds", "RSV Snow Male Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\snowmale\\malebody_1_s.dds", "RSV Snow Male Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\snowmale\\malehands_1.dds", "RSV Snow Male Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\snowmale\\malehands_1_s.dds", "RSV Snow Male Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Snow Male Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Snow Male Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Snow Male Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\orcmale\\malehead.dds", "RSV Orc Male", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\orcmale\\malehead_s.dds", "RSV Orc Male", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\orcmale\\malebody_1.dds", "RSV Orc Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\orcmale\\malebody_1_s.dds", "RSV Orc Male", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\orcmale\\malehands_1.dds", "RSV Orc Male", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\orcmale\\malehands_1_s.dds", "RSV Orc Male", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Orc Male", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Orc Male", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Orc Male", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\orcmale\\malehead.dds", "RSV Orc Male Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malehead_s.dds", "RSV Orc Male Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\orcmale\\malebody_1.dds", "RSV Orc Male Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malebody_1_s.dds", "RSV Orc Male Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\orcmale\\malehands_1.dds", "RSV Orc Male Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malehands_1_s.dds", "RSV Orc Male Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Orc Male Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Orc Male Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Orc Male Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\orcmale\\maleheadorc_msn.dds", "RSV Orc Male Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\orcmale\\malehead.dds", "RSV Orc Male Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malehead_s.dds", "RSV Orc Male Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\orcmale\\malebody_1.dds", "RSV Orc Male Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malebody_1_s.dds", "RSV Orc Male Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\orcmale\\malehands_1.dds", "RSV Orc Male Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malehands_1_s.dds", "RSV Orc Male Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Orc Male Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Orc Male Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Orc Male Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\orcmale\\maleheadorc_msn.dds", "RSV Orc Male Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\orcmale\\maleheadvampire.dds", "RSV Orc Male Vampire", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\orcmale\\malehead_s.dds", "RSV Orc Male Vampire", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\orcmale\\malebody_1.dds", "RSV Orc Male Vampire", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malebody_1_s.dds", "RSV Orc Male Vampire", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\orcmale\\malehands_1.dds", "RSV Orc Male Vampire", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malehands_1_s.dds", "RSV Orc Male Vampire", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Orc Male Vampire", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Orc Male Vampire", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Orc Male Vampire", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\orcmale\\maleheadvampire.dds", "RSV Orc Male Vampire Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malehead_s.dds", "RSV Orc Male Vampire Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\orcmale\\malebody_1.dds", "RSV Orc Male Vampire Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malebody_1_s.dds", "RSV Orc Male Vampire Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\orcmale\\malehands_1.dds", "RSV Orc Male Vampire Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malehands_1_s.dds", "RSV Orc Male Vampire Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Orc Male Vampire Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Orc Male Vampire Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Orc Male Vampire Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\orcmale\\maleheadvampire_msn.dds", "RSV Orc Male Vampire Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\orcmale\\maleheadvampire.dds", "RSV Orc Male Vampire Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malehead_s.dds", "RSV Orc Male Vampire Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\orcmale\\malebody_1.dds", "RSV Orc Male Vampire Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malebody_1_s.dds", "RSV Orc Male Vampire Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\orcmale\\malehands_1.dds", "RSV Orc Male Vampire Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malehands_1_s.dds", "RSV Orc Male Vampire Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Orc Male Vampire Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Orc Male Vampire Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Orc Male Vampire Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\orcmale\\maleheadvampire_msn.dds", "RSV Orc Male Vampire Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\orcmale\\maleheadfantasy.dds", "RSV Orc Male Fantasy", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\orcmale\\maleheadfantasy_s.dds", "RSV Orc Male Fantasy", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\orcmale\\malebodyfantasy_1.dds", "RSV Orc Male Fantasy", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\orcmale\\malebodyfantasy_1_s.dds", "RSV Orc Male Fantasy", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\orcmale\\malehandsfantasy_1.dds", "RSV Orc Male Fantasy", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\orcmale\\malehandsfantasy_1_s.dds", "RSV Orc Male Fantasy", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Orc Male Fantasy", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Orc Male Fantasy", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Orc Male Fantasy", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\orcmale\\maleheadfantasy.dds", "RSV Orc Male Fantasy Old", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\maleheadfantasy_s.dds", "RSV Orc Male Fantasy Old", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\orcmale\\malebodyfantasy_1.dds", "RSV Orc Male Fantasy Old", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malebodyfantasy_1_s.dds", "RSV Orc Male Fantasy Old", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\orcmale\\malehandsfantasy_1.dds", "RSV Orc Male Fantasy Old", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malehandsfantasy_1_s.dds", "RSV Orc Male Fantasy Old", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Orc Male Fantasy Old", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Orc Male Fantasy Old", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Orc Male Fantasy Old", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\old\\orcmale\\maleheadfantasy_msn.dds", "RSV Orc Male Fantasy Old", { kHead }, kNormal },
		{ "actors\\character\\rsv\\orcmale\\maleheadfantasy.dds", "RSV Orc Male Fantasy Young", { kHead }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\maleheadfantasy_s.dds", "RSV Orc Male Fantasy Young", { kHead }, kSpecular, false },
		{ "actors\\character\\rsv\\orcmale\\malebodyfantasy_1.dds", "RSV Orc Male Fantasy Young", { kBody, kFeet }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malebodyfantasy_1_s.dds", "RSV Orc Male Fantasy Young", { kBody, kFeet }, kSpecular, false },
		{ "actors\\character\\rsv\\orcmale\\malehandsfantasy_1.dds", "RSV Orc Male Fantasy Young", { kHands }, kDiffuse, false },
		{ "actors\\character\\rsv\\orcmale\\malehandsfantasy_1_s.dds", "RSV Orc Male Fantasy Young", { kHands }, kSpecular, false },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Orc Male Fantasy Young", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Orc Male Fantasy Young", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Orc Male Fantasy Young", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\young\\orcmale\\maleheadfantasy_msn.dds", "RSV Orc Male Fantasy Young", { kHead }, kNormal },
		{ "actors\\character\\rsv\\afflictedmale\\maleheadafflicted.dds", "RSV Afflicted Male", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\afflictedmale\\maleheadafflicted_s.dds", "RSV Afflicted Male", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\afflictedmale\\malebodyafflicted.dds", "RSV Afflicted Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\afflictedmale\\malebodyafflicted_s.dds", "RSV Afflicted Male", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\afflictedmale\\malehandsafflicted.dds", "RSV Afflicted Male", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\afflictedmale\\malehandsafflicted_s.dds", "RSV Afflicted Male", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Afflicted Male", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Afflicted Male", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Afflicted Male", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\maleold\\malehead.dds", "RSV Old Male", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\maleold\\malehead_s.dds", "RSV Old Male", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\maleold\\malebody_1.dds", "RSV Old Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\maleold\\malebody_1_s.dds", "RSV Old Male", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\maleold\\malehands_1.dds", "RSV Old Male", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\maleold\\malehands_1_s.dds", "RSV Old Male", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\malehead_sk.dds", "RSV Old Male", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Old Male", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Old Male", { kHands }, kSubsurface, false },
		{ "actors\\character\\rsv\\vampirebeastmale\\maleheadvampire.dds", "RSV Vampire Beast Male", { kHead }, kDiffuse },
		{ "actors\\character\\rsv\\vampirebeastmale\\maleheadvampire_s.dds", "RSV Vampire Beast Male", { kHead }, kSpecular },
		{ "actors\\character\\rsv\\vampirebeastmale\\malebody_1.dds", "RSV Vampire Beast Male", { kBody, kFeet }, kDiffuse },
		{ "actors\\character\\rsv\\vampirebeastmale\\malebody_1_s.dds", "RSV Vampire Beast Male", { kBody, kFeet }, kSpecular },
		{ "actors\\character\\rsv\\vampirebeastmale\\malehands_1.dds", "RSV Vampire Beast Male", { kHands }, kDiffuse },
		{ "actors\\character\\rsv\\vampirebeastmale\\malehands_1_s.dds", "RSV Vampire Beast Male", { kHands }, kSpecular },
		{ "actors\\character\\rsv\\male\\maleheadvampire_sk.dds", "RSV Vampire Beast Male", { kHead }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malebody_1_sk.dds", "RSV Vampire Beast Male", { kBody, kFeet }, kSubsurface, false },
		{ "actors\\character\\rsv\\male\\malehands_1_sk.dds", "RSV Vampire Beast Male", { kHands }, kSubsurface, false },
		};
		return paths;
	}

	// Each kind: whether it is a race's variant of the base skin, and its skeleton and meshes under Meshes for the preview
	struct SkinKind
	{
		std::string_view kind;
		bool bRace;
		std::string_view skeleton;
		std::array<std::string_view, kParts.size()> meshes;
		bool bRsv = false;  // RSV's, which SPID hands out
		bool bNpc = false;  // one NPC's or a special race's own skin
		bool bNewRace = false;  // a race a mod adds
	};

	const std::vector<SkinKind>& SkinKinds()
	{
		constexpr std::string_view female = "actors\\character\\character assets female\\skeleton_female.nif";
		constexpr std::string_view male = "actors\\character\\character assets\\skeleton.nif";
		constexpr std::string_view beastFemale = "actors\\character\\character assets female\\skeletonbeast_female.nif";
		constexpr std::string_view beastMale = "actors\\character\\character assets\\skeletonbeast.nif";
		constexpr std::array<std::string_view, kParts.size()> humanFemale{ "actors\\character\\character assets\\femalehead.nif", "actors\\character\\character assets\\femalebody_1.nif",
			"actors\\character\\character assets\\femalehands_1.nif", "actors\\character\\character assets\\femalefeet_1.nif" };
		constexpr std::array<std::string_view, kParts.size()> humanMale{ "actors\\character\\character assets\\malehead.nif", "actors\\character\\character assets\\malebody_1.nif",
			"actors\\character\\character assets\\malehands_1.nif", "actors\\character\\character assets\\malefeet_1.nif" };
		constexpr std::array<std::string_view, kParts.size()> femaleHead{ humanFemale[kHead] };
		constexpr std::array<std::string_view, kParts.size()> maleHead{ humanMale[kHead] };
		static const std::vector<SkinKind> kinds{
			{ "Female", false, female, humanFemale },
			{ "Male", false, male, humanMale },
			{ "UBE", false, female, { "!ube\\head\\femalehead_tangent.nif", "!ube\\body\\femalebody_tangent_1.nif", "!ube\\hands\\femalehands_tangent_1.nif", "!ube\\feet\\femalefeet_tangent_1.nif",
										"!ube\\sos_addon\\ube_penis_1.nif" } },
			{ "Old Female", true, female, humanFemale },
			{ "Old Male", true, male, humanMale },
			{ "Orc Female", true, female, femaleHead },
			{ "Orc Male", true, male, maleHead },
			{ "Breton Female", true, female, femaleHead },
			{ "Breton Male", true, male, maleHead },
			{ "Dark Elf Female", true, female, femaleHead },
			{ "Dark Elf Male", true, male, maleHead },
			{ "High Elf Female", true, female, femaleHead },
			{ "High Elf Male", true, male, maleHead },
			{ "Imperial Female", true, female, femaleHead },
			{ "Imperial Male", true, male, maleHead },
			{ "Redguard Female", true, female, femaleHead },
			{ "Redguard Male", true, male, maleHead },
			{ "Wood Elf Male", true, male, maleHead },
			{ "Argonian Female", true, beastFemale,
				{ "actors\\character\\character assets\\femaleheadargonian.nif", "actors\\character\\character assets\\femalebody_1.nif", "actors\\character\\character assets\\femalehandsargonian_1.nif",
					"actors\\character\\character assets\\femalefeet_1.nif", "", "", "actors\\character\\character assets\\femaletailargonian.nif" } },
			{ "Argonian Male", true, beastMale,
				{ "actors\\character\\character assets\\maleheadargonian.nif", "actors\\character\\character assets\\malebody_1.nif", "actors\\character\\character assets\\malehandsargonian_1.nif",
					"actors\\character\\character assets\\malefeet_1.nif", "", "", "actors\\character\\character assets\\maletailargonian.nif" } },
			{ "Khajiit Female", true, beastFemale,
				{ "actors\\character\\character assets\\femaleheadkhajiit.nif", "actors\\character\\character assets\\femalebody_1.nif", "actors\\character\\character assets\\femalehandsargonian_1.nif",
					"actors\\character\\character assets\\femalefeet_1.nif", "", "", "actors\\character\\character assets\\femaletailkhajiit.nif" } },
			{ "Khajiit Male", true, beastMale,
				{ "actors\\character\\character assets\\maleheadkhajiit.nif", "actors\\character\\character assets\\malebody_1.nif", "actors\\character\\character assets\\malehandsargonian_1.nif",
					"actors\\character\\character assets\\malefeet_1.nif", "", "", "actors\\character\\character assets\\maletailkhajiit.nif" } },
			{ "Astrid", false, female, { humanFemale[kHead], "actors\\character\\character assets\\femalebodyastrid_1.nif", humanFemale[kHands], humanFemale[kFeet] }, false, true },
			{ "Afflicted Female", false, female, humanFemale, false, true },
			{ "Afflicted Male", false, male, humanMale, false, true },
			{ "Snow Elf Male", false, male, humanMale, false, true },
			{ "RSV Nord Female", false, female, humanFemale, true },
			{ "RSV Nord Female Old", false, female, humanFemale, true },
			{ "RSV Nord Female Young", false, female, humanFemale, true },
			{ "RSV Nord Female Vampire", false, female, humanFemale, true },
			{ "RSV Nord Female Vampire Old", false, female, humanFemale, true },
			{ "RSV Nord Female Vampire Young", false, female, humanFemale, true },
			{ "RSV Breton Female", false, female, humanFemale, true },
			{ "RSV Breton Female Old", false, female, humanFemale, true },
			{ "RSV Breton Female Young", false, female, humanFemale, true },
			{ "RSV Breton Female Vampire", false, female, humanFemale, true },
			{ "RSV Breton Female Vampire Old", false, female, humanFemale, true },
			{ "RSV Breton Female Vampire Young", false, female, humanFemale, true },
			{ "RSV Dark Elf Female", false, female, humanFemale, true },
			{ "RSV Dark Elf Female Old", false, female, humanFemale, true },
			{ "RSV Dark Elf Female Young", false, female, humanFemale, true },
			{ "RSV Dark Elf Female Vampire", false, female, humanFemale, true },
			{ "RSV Dark Elf Female Vampire Old", false, female, humanFemale, true },
			{ "RSV Dark Elf Female Vampire Young", false, female, humanFemale, true },
			{ "RSV Dark Elf Female Fantasy", false, female, humanFemale, true },
			{ "RSV Dark Elf Female Fantasy Old", false, female, humanFemale, true },
			{ "RSV Dark Elf Female Fantasy Young", false, female, humanFemale, true },
			{ "RSV High Elf Female", false, female, humanFemale, true },
			{ "RSV High Elf Female Old", false, female, humanFemale, true },
			{ "RSV High Elf Female Young", false, female, humanFemale, true },
			{ "RSV High Elf Female Vampire", false, female, humanFemale, true },
			{ "RSV High Elf Female Vampire Old", false, female, humanFemale, true },
			{ "RSV High Elf Female Vampire Young", false, female, humanFemale, true },
			{ "RSV High Elf Female Fantasy", false, female, humanFemale, true },
			{ "RSV High Elf Female Fantasy Old", false, female, humanFemale, true },
			{ "RSV High Elf Female Fantasy Young", false, female, humanFemale, true },
			{ "RSV Imperial Female", false, female, humanFemale, true },
			{ "RSV Imperial Female Old", false, female, humanFemale, true },
			{ "RSV Imperial Female Young", false, female, humanFemale, true },
			{ "RSV Imperial Female Vampire", false, female, humanFemale, true },
			{ "RSV Imperial Female Vampire Old", false, female, humanFemale, true },
			{ "RSV Imperial Female Vampire Young", false, female, humanFemale, true },
			{ "RSV Redguard Female", false, female, humanFemale, true },
			{ "RSV Redguard Female Old", false, female, humanFemale, true },
			{ "RSV Redguard Female Young", false, female, humanFemale, true },
			{ "RSV Redguard Female Vampire", false, female, humanFemale, true },
			{ "RSV Redguard Female Vampire Old", false, female, humanFemale, true },
			{ "RSV Redguard Female Vampire Young", false, female, humanFemale, true },
			{ "RSV Wood Elf Female", false, female, humanFemale, true },
			{ "RSV Wood Elf Female Old", false, female, humanFemale, true },
			{ "RSV Wood Elf Female Young", false, female, humanFemale, true },
			{ "RSV Wood Elf Female Vampire", false, female, humanFemale, true },
			{ "RSV Wood Elf Female Vampire Old", false, female, humanFemale, true },
			{ "RSV Wood Elf Female Vampire Young", false, female, humanFemale, true },
			{ "RSV Wood Elf Female Fantasy", false, female, humanFemale, true },
			{ "RSV Wood Elf Female Fantasy Old", false, female, humanFemale, true },
			{ "RSV Wood Elf Female Fantasy Young", false, female, humanFemale, true },
			{ "RSV Asian Female", false, female, humanFemale, true },
			{ "RSV Asian Female Old", false, female, humanFemale, true },
			{ "RSV Asian Female Young", false, female, humanFemale, true },
			{ "RSV Asian Female Vampire", false, female, humanFemale, true },
			{ "RSV Asian Female Vampire Old", false, female, humanFemale, true },
			{ "RSV Asian Female Vampire Young", false, female, humanFemale, true },
			{ "RSV Dremora Female", false, female, humanFemale, true },
			{ "RSV Orc Female", false, female, humanFemale, true },
			{ "RSV Orc Female Old", false, female, humanFemale, true },
			{ "RSV Orc Female Young", false, female, humanFemale, true },
			{ "RSV Orc Female Vampire", false, female, humanFemale, true },
			{ "RSV Orc Female Vampire Old", false, female, humanFemale, true },
			{ "RSV Orc Female Vampire Young", false, female, humanFemale, true },
			{ "RSV Orc Female Fantasy", false, female, humanFemale, true },
			{ "RSV Orc Female Fantasy Old", false, female, humanFemale, true },
			{ "RSV Orc Female Fantasy Young", false, female, humanFemale, true },
			{ "RSV Afflicted Female", false, female, humanFemale, true },
			{ "RSV Old Female", false, female, humanFemale, true },
			{ "RSV Vampire Beast Female", false, female, humanFemale, true },
			{ "RSV Nord Male", false, male, humanMale, true },
			{ "RSV Nord Male Old", false, male, humanMale, true },
			{ "RSV Nord Male Young", false, male, humanMale, true },
			{ "RSV Nord Male Vampire", false, male, humanMale, true },
			{ "RSV Nord Male Vampire Old", false, male, humanMale, true },
			{ "RSV Nord Male Vampire Young", false, male, humanMale, true },
			{ "RSV Breton Male", false, male, humanMale, true },
			{ "RSV Breton Male Old", false, male, humanMale, true },
			{ "RSV Breton Male Young", false, male, humanMale, true },
			{ "RSV Breton Male Vampire", false, male, humanMale, true },
			{ "RSV Breton Male Vampire Old", false, male, humanMale, true },
			{ "RSV Breton Male Vampire Young", false, male, humanMale, true },
			{ "RSV Dark Elf Male", false, male, humanMale, true },
			{ "RSV Dark Elf Male Old", false, male, humanMale, true },
			{ "RSV Dark Elf Male Young", false, male, humanMale, true },
			{ "RSV Dark Elf Male Vampire", false, male, humanMale, true },
			{ "RSV Dark Elf Male Vampire Old", false, male, humanMale, true },
			{ "RSV Dark Elf Male Vampire Young", false, male, humanMale, true },
			{ "RSV Dark Elf Male Fantasy", false, male, humanMale, true },
			{ "RSV Dark Elf Male Fantasy Old", false, male, humanMale, true },
			{ "RSV Dark Elf Male Fantasy Young", false, male, humanMale, true },
			{ "RSV High Elf Male", false, male, humanMale, true },
			{ "RSV High Elf Male Old", false, male, humanMale, true },
			{ "RSV High Elf Male Young", false, male, humanMale, true },
			{ "RSV High Elf Male Vampire", false, male, humanMale, true },
			{ "RSV High Elf Male Vampire Old", false, male, humanMale, true },
			{ "RSV High Elf Male Vampire Young", false, male, humanMale, true },
			{ "RSV High Elf Male Fantasy", false, male, humanMale, true },
			{ "RSV High Elf Male Fantasy Old", false, male, humanMale, true },
			{ "RSV High Elf Male Fantasy Young", false, male, humanMale, true },
			{ "RSV Imperial Male", false, male, humanMale, true },
			{ "RSV Imperial Male Old", false, male, humanMale, true },
			{ "RSV Imperial Male Young", false, male, humanMale, true },
			{ "RSV Imperial Male Vampire", false, male, humanMale, true },
			{ "RSV Imperial Male Vampire Old", false, male, humanMale, true },
			{ "RSV Imperial Male Vampire Young", false, male, humanMale, true },
			{ "RSV Redguard Male", false, male, humanMale, true },
			{ "RSV Redguard Male Old", false, male, humanMale, true },
			{ "RSV Redguard Male Young", false, male, humanMale, true },
			{ "RSV Redguard Male Vampire", false, male, humanMale, true },
			{ "RSV Redguard Male Vampire Old", false, male, humanMale, true },
			{ "RSV Redguard Male Vampire Young", false, male, humanMale, true },
			{ "RSV Wood Elf Male", false, male, humanMale, true },
			{ "RSV Wood Elf Male Old", false, male, humanMale, true },
			{ "RSV Wood Elf Male Young", false, male, humanMale, true },
			{ "RSV Wood Elf Male Vampire", false, male, humanMale, true },
			{ "RSV Wood Elf Male Vampire Old", false, male, humanMale, true },
			{ "RSV Wood Elf Male Vampire Young", false, male, humanMale, true },
			{ "RSV Wood Elf Male Fantasy", false, male, humanMale, true },
			{ "RSV Wood Elf Male Fantasy Old", false, male, humanMale, true },
			{ "RSV Wood Elf Male Fantasy Young", false, male, humanMale, true },
			{ "RSV Asian Male", false, male, humanMale, true },
			{ "RSV Asian Male Old", false, male, humanMale, true },
			{ "RSV Asian Male Young", false, male, humanMale, true },
			{ "RSV Asian Male Vampire", false, male, humanMale, true },
			{ "RSV Asian Male Vampire Old", false, male, humanMale, true },
			{ "RSV Asian Male Vampire Young", false, male, humanMale, true },
			{ "RSV Dremora Male", false, male, humanMale, true },
			{ "RSV Snow Male", false, male, humanMale, true },
			{ "RSV Snow Male Vampire", false, male, humanMale, true },
			{ "RSV Orc Male", false, male, humanMale, true },
			{ "RSV Orc Male Old", false, male, humanMale, true },
			{ "RSV Orc Male Young", false, male, humanMale, true },
			{ "RSV Orc Male Vampire", false, male, humanMale, true },
			{ "RSV Orc Male Vampire Old", false, male, humanMale, true },
			{ "RSV Orc Male Vampire Young", false, male, humanMale, true },
			{ "RSV Orc Male Fantasy", false, male, humanMale, true },
			{ "RSV Orc Male Fantasy Old", false, male, humanMale, true },
			{ "RSV Orc Male Fantasy Young", false, male, humanMale, true },
			{ "RSV Afflicted Male", false, male, humanMale, true },
			{ "RSV Old Male", false, male, humanMale, true },
			{ "RSV Vampire Beast Male", false, male, humanMale, true },
		};
		return kinds;
	}

	const SkinKind& KindOf(std::string_view a_kind)
	{
		return *std::ranges::find(SkinKinds(), a_kind, &SkinKind::kind);
	}

	// The paths by themselves, lowercase, for a file's lookup: each with every kind it is in
	const std::unordered_map<std::string, std::vector<const SkinPath*>>& SkinTable()
	{
		static const std::unordered_map<std::string, std::vector<const SkinPath*>> table = [] {
			std::unordered_map<std::string, std::vector<const SkinPath*>> out;
			for (const auto& path : SkinPaths()) {
				out[std::string(path.path)].push_back(&path);
			}
			return out;
		}();
		return table;
	}

	// Mod-added playable races' own skin files as kinds of their own, for one scan; the strings the paths and kinds view are kept with them
	struct NewRaces
	{
		std::deque<std::string> strings;
		std::vector<SkinPath> paths;
		std::vector<SkinKind> kinds;
	};

	// Each race defined outside the base game, playable or on the playable body mesh: its skin's addons by slot (32 body, 33 hands, 37 feet, 40 tail) and its face head part, a sex at a
	// time, each texture set's TX00 diffuse, TX01 normal, TX03 subsurface and TX07 specular, else its mesh's; paths the table has already are not its own
	// With a_bPenis, also SOS's schlongs as its addon quests register them and every armor with TNG's addon keywords: each sex's slot 52 addons,
	// those with the same files as one kind
	NewRaces ReadNewRaces(const std::vector<std::string>& a_plugins, Vfs& a_vfs, bool a_bRaces, bool a_bPenis)
	{
		Records records;
		for (const auto& plugin : a_plugins) {
			if (std::ranges::any_of(kBaseGame, [&](const char* a_base) { return Lower(a_base) == plugin; })) {
				continue;
			}
			const auto path = a_vfs.Loose(plugin);
			const auto bytes = path ? ReadFile(*path) : std::nullopt;
			// shortcut: an unreadable plugin is skipped unreported, report it if races go missing
			if (bytes) {
				ReadPlugin(*bytes, plugin, records);
			}
		}

		NewRaces out;
		const auto view = [&](std::string a_text) { return std::string_view(out.strings.emplace_back(std::move(a_text))); };
		const auto& table = SkinTable();
		using Found = std::map<std::pair<std::string, int>, std::vector<int>>;  // path and map, its parts
		const auto texture = [&](Found& a_found, const std::string& a_path, int a_part, int a_map) {
			if (const auto path = Normalize(a_path, "textures\\"); !path.empty() && !table.contains(path)) {
				if (auto& parts = a_found[{ path, a_map }]; std::ranges::find(parts, a_part) == parts.end()) {
					parts.push_back(a_part);
				}
			}
		};
		const auto textureSet = [&](Found& a_found, FormKey a_set, int a_part) {
			const auto it = records.textureSets.find(a_set);
			if (it == records.textureSets.end()) {
				return false;
			}
			for (const auto [slot, map] : { std::pair{ 0, kDiffuse }, std::pair{ 1, kNormal }, std::pair{ 3, kSubsurface }, std::pair{ 7, kSpecular } }) {
				texture(a_found, it->second[static_cast<std::size_t>(slot)], a_part, map);
			}
			return true;
		};
		const auto mesh = [&](Found& a_found, const std::string& a_model, int a_part, std::uint32_t a_shader) {
			const auto bytes = a_vfs.Read("meshes\\" + Normalize(a_model, "meshes\\"));
			for (const auto& textures : bytes ? NifTextures(*bytes, { a_shader }) : std::vector<std::vector<std::string>>{}) {
				for (const auto [slot, map] : { std::pair{ 0, kDiffuse }, std::pair{ 1, kNormal }, std::pair{ 2, kSubsurface }, std::pair{ 7, kSpecular } }) {
					if (static_cast<std::size_t>(slot) < textures.size()) {
						texture(a_found, textures[static_cast<std::size_t>(slot)], a_part, map);
					}
				}
			}
		};
		// A kind's name, its plugin's after it where another kind has it already
		const auto uniqueName = [&](std::string a_name, const std::string& a_plugin) {
			if (std::ranges::find(out.kinds, std::string_view(a_name), &SkinKind::kind) != out.kinds.end() || std::ranges::find(SkinKinds(), std::string_view(a_name), &SkinKind::kind) != SkinKinds().end()) {
				a_name += " (" + a_plugin + ")";
			}
			return a_name;
		};

		for (const auto& [form, race] : records.races) {
			const auto plugin = records.plugins[form >> 32];
			if (!a_bRaces || std::ranges::any_of(kBaseGame, [&](const char* a_base) { return Lower(a_base) == plugin; })) {
				continue;
			}
			for (std::size_t sex = 0; sex < 2; ++sex) {
				Found found;
				std::array<std::string, kParts.size()> meshes;

				if (const auto armor = records.armors.find(race.skin); armor != records.armors.end()) {
					for (const auto addonKey : armor->second) {
						const auto addon = records.addons.find(addonKey);
						if (addon == records.addons.end() || (addon->second.race != form && std::ranges::find(addon->second.races, form) == addon->second.races.end())) {
							continue;
						}
						const auto& model = addon->second.models[sex];
						for (const auto [bit, part] : { std::pair{ 2, kBody }, std::pair{ 3, kHands }, std::pair{ 7, kFeet }, std::pair{ 10, kTail } }) {
							if (!(addon->second.slots & (1u << bit))) {
								continue;
							}
							if (!model.empty() && meshes[static_cast<std::size_t>(part)].empty()) {
								meshes[static_cast<std::size_t>(part)] = Normalize(model, "meshes\\");
							}
							if (!textureSet(found, addon->second.skins[sex], part) && !model.empty()) {
								mesh(found, model, part, 5);
							}
						}
					}
				}
				// An NPC race only when its body is the playable races' body mesh
				if (!race.bPlayable && meshes[kBody] != "actors\\character\\character assets\\femalebody_1.nif" && meshes[kBody] != "actors\\character\\character assets\\malebody_1.nif") {
					continue;
				}
				for (const auto partKey : race.headParts[sex]) {
					const auto part = records.headParts.find(partKey);
					if (part == records.headParts.end() || part->second.type != 1) {  // 1 is the face
						continue;
					}
					if (!part->second.model.empty() && meshes[kHead].empty()) {
						meshes[kHead] = Normalize(part->second.model, "meshes\\");
					}
					if (!textureSet(found, part->second.textures, kHead) && !part->second.model.empty()) {
						mesh(found, part->second.model, kHead, 4);
					}
				}
				if (found.empty()) {
					continue;
				}

				SkinKind kind{ .kind = view(uniqueName(race.name + (sex ? " Female" : " Male"), plugin)), .bRace = false, .skeleton = view(Normalize(race.skeletons[sex], "meshes\\")), .meshes = {}, .bNewRace = true };
				for (std::size_t part = 0; part < kParts.size(); ++part) {
					kind.meshes[part] = meshes[part].empty() ? std::string_view() : view(meshes[part]);
				}
				out.kinds.push_back(kind);
				for (const auto& [key, parts] : found) {
					out.paths.push_back(SkinPath{ .path = view(key.first), .kind = kind.kind, .parts = parts, .map = key.second });
				}
			}
		}

		if (!a_bPenis) {
			return out;
		}
		std::set<FormKey> schlongs(records.schlongs.begin(), records.schlongs.end());
		for (const auto& [form, keywords] : records.armorKeywords) {
			if (std::ranges::any_of(keywords, [&](FormKey a_keyword) {
					const auto it = records.keywords.find(a_keyword);
					return it != records.keywords.end() && (it->second == "TNG_AddonMale" || it->second == "TNG_AddonFemale");
				})) {
				schlongs.insert(form);
			}
		}
		for (const auto form : schlongs) {
			const auto armor = records.armors.find(form);
			if (armor == records.armors.end()) {
				continue;
			}
			for (std::size_t sex = 0; sex < 2; ++sex) {
				std::map<Found, std::pair<FormKey, std::string>> groups;  // the files, the first addon with them and its mesh
				for (const auto addonKey : armor->second) {
					const auto addon = records.addons.find(addonKey);
					if (addon == records.addons.end() || !(addon->second.slots & (1u << 22)) || addon->second.models[sex].empty()) {
						continue;
					}
					Found found;
					if (!textureSet(found, addon->second.skins[sex], kPenis)) {
						mesh(found, addon->second.models[sex], kPenis, 5);
					}
					if (!found.empty()) {
						groups.try_emplace(std::move(found), addonKey, Normalize(addon->second.models[sex], "meshes\\"));
					}
				}
				for (const auto& [found, first] : groups) {
					const auto name = records.names[form] + (groups.size() > 1 ? " - " + records.names[first.first] : "") + (sex ? " Female" : " Male");
					SkinKind kind{ .kind = view(uniqueName(name, records.plugins[form >> 32])), .bRace = false,
						.skeleton = sex ? "actors\\character\\character assets female\\skeleton_female.nif" : "actors\\character\\character assets\\skeleton.nif", .meshes = {} };
					kind.meshes[kPenis] = view(first.second);
					out.kinds.push_back(kind);
					for (const auto& [key, parts] : found) {
						out.paths.push_back(SkinPath{ .path = view(key.first), .kind = kind.kind, .parts = parts, .map = key.second });
					}
				}
			}
		}
		return out;
	}

	// What a scan found, and the archives its rows read from
	struct ScanResult
	{
		std::vector<Replacer> rows;
		std::vector<std::unique_ptr<Bsa>> archives;
		std::unique_ptr<Vfs> vfs;  // the game's files as the scan saw them, for the preview
		KnownTextures textures;
		std::map<std::string, std::string> skeletons;  // each mesh's skeleton, both under Data
		std::string error;
	};

	// How far a scan has got, from 0 to 1, and what it is doing
	using Progress = std::function<void(float, const char*)>;

	// The files a Generate moved out of their mods, one "<path under the mods folder>\t<path under Data>" a line
	fs::path MovedPath(const fs::path& a_data)
	{
		return a_data / "SKSE" / "Plugins" / "DCMF" / kDcmfMod / "moved.txt";
	}

	std::vector<std::pair<std::string, std::string>> ReadMoved(const fs::path& a_data)
	{
		std::vector<std::pair<std::string, std::string>> out;
		std::ifstream file(MovedPath(a_data), std::ios::binary);
		for (std::string line; std::getline(file, line);) {
			if (const auto tab = line.find('\t'); tab != std::string::npos) {
				out.emplace_back(line.substr(0, tab), line.substr(tab + 1));
			}
		}
		return out;
	}

	// A rename, or a copy and a delete across drives
	bool MoveTo(const fs::path& a_from, const fs::path& a_to, std::error_code& a_ec)
	{
		fs::rename(a_from, a_to, a_ec);
		if (a_ec && fs::copy_file(a_from, a_to, fs::copy_options::overwrite_existing, a_ec)) {
			fs::remove(a_from, a_ec);
		}
		return !a_ec;
	}

	// Every mod's files at the table's paths, loose or in its archives, a row per kind; the game folder's own archives when a_bVanilla
	ScanResult Scan(const fs::path& a_mods, bool a_bDisabled, bool a_bVanilla, bool a_bNewRaces, bool a_bPenis, const Progress& a_progress)
	{
		ScanResult result;
		auto instance = ReadInstance(a_mods);
		if (const auto* error = std::get_if<std::string>(&instance)) {
			result.error = *error;
			return result;
		}
		const auto& mo2 = std::get<Instance>(instance);
		std::set<std::string> enabled(mo2.enabled.begin(), mo2.enabled.end());
		std::error_code ec;
		result.vfs = std::make_unique<Vfs>(mo2, std::vector<fs::path>{});
		auto& vfs = *result.vfs;
		const auto plugins = LoadOrder(mo2, vfs);
		vfs.OpenArchives(plugins);
		if (a_bNewRaces || a_bPenis) {
			a_progress(0.0f, "Reading plugins");
		}
		// With disabled mods, their plugins after the load order and their files after the game's, in a view of the files of their own
		std::vector<fs::path> disabled;
		auto racePlugins = plugins;
		if ((a_bNewRaces || a_bPenis) && a_bDisabled) {
			for (const auto& entry : fs::directory_iterator(a_mods, ec)) {
				if (!entry.is_directory(ec) || enabled.contains(Utf8(entry.path().filename()))) {
					continue;
				}
				disabled.push_back(entry.path());
				for (const auto& file : fs::directory_iterator(entry.path(), ec)) {
					const auto name = Lower(Utf8(file.path().filename()));
					if ((name.ends_with(".esp") || name.ends_with(".esm") || name.ends_with(".esl")) && std::ranges::find(racePlugins, name) == racePlugins.end()) {
						racePlugins.push_back(name);
					}
				}
			}
			ec.clear();
		}
		std::unique_ptr<Vfs> raceVfs;
		if (!disabled.empty()) {
			raceVfs = std::make_unique<Vfs>(mo2, disabled);
			raceVfs->OpenArchives(racePlugins);
		}
		const auto races = a_bNewRaces || a_bPenis ? ReadNewRaces(racePlugins, raceVfs ? *raceVfs : vfs, a_bNewRaces, a_bPenis) : NewRaces{};
		auto table = SkinTable();
		for (const auto& path : races.paths) {
			table[std::string(path.path)].push_back(&path);
		}
		const auto kindOf = [&](std::string_view a_kind) -> const SkinKind& {
			const auto it = std::ranges::find(races.kinds, a_kind, &SkinKind::kind);
			return it != races.kinds.end() ? *it : KindOf(a_kind);
		};
		const std::array allPaths{ &SkinPaths(), &races.paths };
		const auto mesh = [](std::string_view a_name) { return "meshes\\" + std::string(a_name); };
		// The folders the paths are in: a mod's other folders are not listed
		std::set<std::string> folders;
		for (const auto* paths : allPaths) {
			for (const auto& path : *paths) {
				folders.insert(std::string(path.path.substr(0, path.path.rfind('\\'))));
			}
		}

		// A mod's files into its rows, one per kind it has a file of
		std::vector<Replacer> found;
		const auto addRows = [&](const std::string& a_mod, const std::string& a_id, const std::string& a_title, const std::vector<Source>& a_files) {
			std::map<std::string, Replacer> rows;
			std::set<std::string> keyed;  // the kinds the mod has a key file of
			for (const auto& file : a_files) {
				for (const auto* path : table.at(Normalize(file.entry, "textures\\"))) {
					const auto& kind = kindOf(path->kind);
					auto [it, bNew] = rows.try_emplace(std::string(path->kind));
					auto& row = it->second;
					if (bNew) {
						row = Replacer{ .mod = a_mod, .id = a_id, .kind = std::string(kind.kind), .folder = a_id + "\\" + FolderName(std::string(kind.kind)), .title = a_title, .bRace = kind.bRace, .bRsv = kind.bRsv, .bNpc = kind.bNpc, .bNewRace = kind.bNewRace };
						for (std::size_t part = 0; part < kParts.size(); ++part) {
							row.meshes[part] = kind.meshes[part].empty() ? std::string() : mesh(kind.meshes[part]);
						}
					}
					for (const int part : path->parts) {
						if (auto& slot = row.files[static_cast<std::size_t>(part)][static_cast<std::size_t>(path->map)]; slot.Empty()) {
							slot = file;
						}
					}
					if (path->bKey) {
						keyed.insert(std::string(path->kind));
					}
				}
			}
			std::erase_if(rows, [&](const auto& a_row) { return !keyed.contains(a_row.first); });
			for (auto& [folder, row] : rows) {
				found.push_back(std::move(row));
			}
		};
		const auto archiveFiles = [&](const Bsa& a_archive, std::vector<Source>& a_out) {
			for (const auto& key : a_archive.Keys()) {
				if (key.starts_with("textures\\") && table.contains(key.substr(9))) {
					a_out.push_back(Source{ .archive = &a_archive, .entry = key });
				}
			}
		};

		const auto moved = ReadMoved(mo2.game / "Data");
		const std::vector<fs::directory_entry> modFolders(fs::directory_iterator(a_mods, ec), fs::directory_iterator());
		for (const auto& entry : modFolders) {
			a_progress(0.8f * static_cast<float>(&entry - modFolders.data()) / static_cast<float>(modFolders.size()), "Reading mods");
			const auto mod = Utf8(entry.path().filename());
			if (!entry.is_directory(ec) || (!a_bDisabled && !enabled.contains(mod))) {
				continue;
			}
			std::vector<Source> files;
			for (const auto& folder : folders) {
				const auto dir = entry.path() / "textures" / FromUtf8(folder);
				for (const auto& file : fs::directory_iterator(dir, ec)) {
					const auto inData = std::format("textures\\{}\\{}", folder, Utf8(file.path().filename()));
					if (table.contains(Normalize(inData, "textures\\"))) {
						files.push_back(Source{ .loose = file.path(), .entry = inData });
					}
				}
				ec.clear();
			}
			// Its files a Generate moved into the pack, as if still in the mod
			for (const auto& [original, packed] : moved) {
				if (const auto sep = original.find('\\'); original.substr(0, sep) == mod && table.contains(Normalize(original.substr(sep + 1), "textures\\"))) {
					files.push_back(Source{ .loose = mo2.game / "Data" / FromUtf8(packed), .entry = original.substr(sep + 1) });
				}
			}
			for (const auto& file : fs::directory_iterator(entry.path(), ec)) {
				if (Lower(Utf8(file.path().extension())) == ".bsa") {
					if (auto archive = Bsa::Open(file.path())) {
						archiveFiles(*archive, files);
						result.archives.push_back(std::move(archive));
					}
				}
			}
			ec.clear();
			// A loose file wins over the mod's archived one
			std::ranges::stable_partition(files, [](const Source& a_file) { return !a_file.loose.empty(); });
			std::string title;
			const auto id = IdOf(entry.path(), &title);
			addRows(mod, id, title, files);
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
			addRows("Vanilla (game archives)", "Vanilla", "Vanilla", files);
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
		std::ranges::stable_sort(found, [](const Replacer& a_lhs, const Replacer& a_rhs) { return std::tie(a_lhs.mod, a_lhs.bRace, a_lhs.bRsv, a_lhs.bNpc, a_lhs.bNewRace, a_lhs.kind) < std::tie(a_rhs.mod, a_rhs.bRace, a_rhs.bRsv, a_rhs.bNpc, a_rhs.bNewRace, a_rhs.kind); });
		result.rows = std::move(found);

		// For the preview: every path's parts and meshes, and each mesh's skeleton
		for (const auto* paths : allPaths) {
			for (const auto& path : *paths) {
				auto& known = result.textures[std::string(path.path)];
				for (const int part : path.parts) {
					if (std::ranges::find(known.slots, std::pair{ part, path.map }) == known.slots.end()) {
						known.slots.emplace_back(part, path.map);
					}
					if (const auto& name = kindOf(path.kind).meshes[static_cast<std::size_t>(part)]; !name.empty()) {
						known.meshes.try_emplace(part, mesh(name));
					}
				}
			}
		}
		for (const auto* kinds : { &SkinKinds(), &races.kinds }) {
			for (const auto& kind : *kinds) {
				for (const auto& name : kind.meshes) {
					if (!name.empty()) {
						result.skeletons.try_emplace(mesh(name), mesh(kind.skeleton));
					}
				}
			}
		}
		// The preview draws a disabled mod's race on that mod's meshes
		if (raceVfs) {
			result.vfs = std::move(raceVfs);
		}
		return result;
	}

	std::string ConfigPath(const Replacer& a_replacer, const Source& a_file)
	{
		if (a_file.bInPlace) {
			return a_file.entry;
		}
		return "textures\\DCMF\\Skins\\" + a_replacer.folder + "\\" + a_file.FileName();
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
	std::string Generate(const fs::path& a_mods, const std::vector<Replacer>& a_replacers, bool a_bMove, bool& a_bPacked)
	{
		const auto instance = ReadInstance(a_mods);
		if (const auto* error = std::get_if<std::string>(&instance)) {
			return *error;
		}
		const auto out = std::get<Instance>(instance).game / "Data";
		std::error_code ec;
		std::vector<std::pair<std::string, std::string>> records;  // what is moved into the pack now
		const auto saveMoved = [&] {
			fs::create_directories(MovedPath(out).parent_path(), ec);
			std::ofstream file(MovedPath(out), std::ios::binary);
			for (const auto& [original, packed] : records) {
				file << original << '\t' << packed << '\n';
			}
		};
		// The files the last Generate moved go back to their mods first, so clearing the pack loses none
		std::map<fs::path, fs::path> returned;  // a moved file's pack path, as a scan names it, and its mod path
		std::vector<std::string> lost;
		for (const auto& [original, packed] : ReadMoved(out)) {
			const auto from = out / FromUtf8(packed);
			const auto to = a_mods / FromUtf8(original);
			if (!fs::exists(from, ec)) {
				lost.push_back(original);
				continue;
			}
			fs::create_directories(to.parent_path(), ec);
			if (!MoveTo(from, to, ec)) {
				records.emplace_back(original, packed);
				continue;
			}
			returned.emplace(from, to);
		}
		if (!records.empty()) {
			saveMoved();
			return std::format("Could not move {} files back to their mods, first {}: {}", records.size(), records.front().first, ec.message());
		}
		saveMoved();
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
		std::map<fs::path, fs::path> movedNow;  // a mod file moved by an earlier row, and where to: later rows copy it from there
		for (const auto& replacer : a_replacers) {
			if (!replacer.bChecked) {
				continue;
			}
			const auto folder = out / "textures" / "DCMF" / "Skins" / FromUtf8(replacer.folder);
			std::set<std::string> done;
			for (const auto& part : replacer.files) {
				for (const auto& file : part) {
					if (file.Empty() || file.bInPlace || !done.insert(file.FileName()).second) {
						continue;
					}
					const auto target = folder / FromUtf8(file.FileName());
					fs::create_directories(target.parent_path(), ec);
					if (!file.loose.empty()) {
						auto source = file.loose;
						if (const auto it = returned.find(source); it != returned.end()) {
							source = it->second;
						}
						if (const auto it = movedNow.find(source); it != movedNow.end()) {
							source = it->second;
						} else if (a_bMove) {
							if (!MoveTo(source, target, ec)) {
								saveMoved();
								return std::format("Could not move {}: {}", Utf8(source), ec.message());
							}
							movedNow.emplace(source, target);
							records.emplace_back(Utf8(fs::relative(source, a_mods)), Utf8(fs::relative(target, out)));
							++copied;
							continue;
						}
						if (!fs::copy_file(source, target, fs::copy_options::overwrite_existing, ec)) {
							saveMoved();
							return std::format("Could not copy {}: {}", Utf8(source), ec.message());
						}
					} else {
						const auto bytes = file.archive->Read(file.entry);
						std::ofstream written(target, std::ios::binary);
						if (!bytes || !written.write(bytes->data(), static_cast<std::streamsize>(bytes->size()))) {
							saveMoved();
							return std::format("Could not extract {} from {}", file.entry, Utf8(file.archive->GetPath()));
						}
					}
					++copied;
				}
			}
			sets.PushBack(MakeSet(replacer, SetName(replacer), alloc), alloc);
			++packed;
		}
		saveMoved();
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
		auto message = std::format("Packed {} replacers ({} textures, {} moved) into {}.", packed, copied, records.size(), Utf8(out));
		if (!lost.empty()) {
			message += std::format(" {} moved files were missing from the pack and are lost, first {}.", lost.size(), lost.front());
		}
		return message;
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
		// Same size: the last 64 KB, a DDS's smallest mips, tell most apart; only files whose tails match too are read whole
		constexpr std::size_t kSample = 64 * 1024;
		std::size_t done = 0;
		const auto progress = [&] { a_progress(0.8f + 0.2f * static_cast<float>(done++) / static_cast<float>(files.size()), "Comparing textures"); };
		for (const auto& [size, keys] : bySize) {
			if (keys.size() == 1) {
				progress();
				out[keys.front()] = { size, 0 };
				continue;
			}
			std::map<std::uint64_t, std::vector<FileKey>> byTail;
			for (const auto& key : keys) {
				progress();
				const auto* file = files.at(key);
				const auto tail = file->loose.empty() ? file->archive->ReadTail(file->entry, kSample) : ReadTail(file->loose, kSample);
				byTail[tail ? Fnv(*tail) : std::hash<std::string>{}(key.second)].push_back(key);
			}
			for (const auto& [tailHash, same] : byTail) {
				for (const auto& key : same) {
					std::optional<std::vector<char>> bytes;
					if (same.size() > 1) {
						const auto* file = files.at(key);
						bytes = file->loose.empty() ? file->archive->Read(file->entry) : ReadFile(file->loose);
					}
					out[key] = { size, same.size() == 1 ? tailHash : bytes ? Fnv(*bytes) : std::hash<std::string>{}(key.second) };
				}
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
		assert(FolderName("A: b/c") == "A_b_c");
		assert(SkinTable().at("actors\\character\\female\\femalebody_1_msn.dds").front()->map == kNormal);
		assert((SkinTable().at("actors\\character\\female\\femalebody_1.dds").front()->parts == std::vector<int>{ kBody, kFeet }));
		assert(SkinTable().at("actors\\character\\bretonfemale\\femalehead_msn.dds").front()->kind == "Breton Female");
		// Every path's kind is in the kind table
		assert(std::ranges::all_of(SkinPaths(), [](const SkinPath& a_path) { return std::ranges::find(SkinKinds(), a_path.kind, &SkinKind::kind) != SkinKinds().end(); }));
	}

	enum : int
	{
		kIdFolder = 100,
		kIdBrowse,
		kIdScan,
		kIdDisabled,
		kIdVanilla,
		kIdWinning,
		kIdRaces,
		kIdRsv,
		kIdNpc,
		kIdNewRaces,
		kIdPenis,
		kIdList,
		kIdMove,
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
		HWND winning = nullptr;
		HWND races = nullptr;
		HWND rsv = nullptr;
		HWND npc = nullptr;
		HWND newRaces = nullptr;
		HWND penis = nullptr;
		HWND list = nullptr;
		HWND move = nullptr;
		HWND generate = nullptr;
		HWND progress = nullptr;
		HWND status = nullptr;
		HWND tip = nullptr;  // the shared files of the row under the mouse
		HICON warning = nullptr;
		std::map<FileKey, Content> contents;  // the rows' files by their bytes, from the last scan
		std::vector<std::wstring> shared;  // each row's files other rows use too, as the tip says them; empty when none
		int tipRow = -1;
		HFONT font = nullptr;
		HFONT bold = nullptr;  // the tip's file names
		std::vector<Replacer> replacers;
		std::vector<std::size_t> shown;  // the replacer each list row is
		std::vector<std::unique_ptr<Bsa>> archives;  // what the rows' archived files are read from
		std::unique_ptr<Vfs> vfs;
		KnownTextures textures;
		std::map<std::string, std::string> skeletons;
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
		if (g_ui.bold) {
			DeleteObject(g_ui.bold);
		}
		auto bold = metrics.lfMessageFont;
		bold.lfWeight = FW_BOLD;
		g_ui.bold = CreateFontIndirectW(&bold);
		// The tip measures its lines in bold, the widest it draws them
		SendMessageW(g_ui.tip, WM_SETFONT, reinterpret_cast<WPARAM>(g_ui.bold), TRUE);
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
		// The options in columns, as many a line as fit, the rest on the lines below; the extra kinds start a line of their own
		const int column = Scale(210);
		const int perLine = std::max(1, (width - margin - editX + Scale(10)) / column);
		for (const auto& options : { std::vector{ g_ui.disabled, g_ui.vanilla, g_ui.winning }, std::vector{ g_ui.races, g_ui.rsv, g_ui.npc, g_ui.newRaces, g_ui.penis } }) {
			for (std::size_t i = 0; i < options.size(); ++i) {
				MoveWindow(options[i], editX + static_cast<int>(i % perLine) * column, y + static_cast<int>(i / perLine) * (height + gap), Scale(200), height, TRUE);
			}
			y += static_cast<int>((options.size() + perLine - 1) / perLine) * (height + gap);
		}
		const int bottom = client.bottom - (statusRect.bottom - statusRect.top) - margin - height - gap;
		const int preview = width / 3;
		MoveWindow(g_ui.list, margin, y, std::max(0, width - 2 * margin - preview - gap), std::max(0, bottom - y), TRUE);
		MoveWindow(g_ui.preview, width - margin - preview, y, preview, std::max(0, bottom - y), TRUE);
		const int move = Scale(240);
		MoveWindow(g_ui.generate, width - margin - button, bottom + gap, button, height, TRUE);
		MoveWindow(g_ui.move, width - margin - button - gap - move, bottom + gap, move, height, TRUE);
		MoveWindow(g_ui.progress, margin, bottom + gap + Scale(4), std::max(0, width - 2 * margin - button - move - 2 * gap), height - Scale(8), TRUE);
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

	// The packer's own settings, beside its exe: "<name>.ini"
	fs::path SettingsPath()
	{
		wchar_t exe[MAX_PATH];
		GetModuleFileNameW(nullptr, exe, MAX_PATH);
		return fs::path(exe).replace_extension(".ini");
	}

	void SaveSettings()
	{
		std::ofstream(SettingsPath()) << "move=" << (Button_GetCheck(g_ui.move) == BST_CHECKED ? 1 : 0) << "\n";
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
			const auto& shown = mesh;
			auto bytes = g_ui.vfs->Read(shown);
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
				std::string text = name + ", also in:";
				std::size_t listed = 0;
				for (const auto other : rows) {
					if (other != r && listed++ < 4) {
						text += "\r\n- " + g_ui.replacers[other].mod + " (" + g_ui.replacers[other].kind + ")";
					}
				}
				if (listed > 4) {
					text += std::format("\r\n- and {} more", listed - 4);
				}
				g_ui.shared[r] += (g_ui.shared[r].empty() ? L"" : L"\r\n") + Wide(text);
			}
		}
		g_ui.shown.clear();
		for (std::size_t r = 0; r < g_ui.replacers.size(); ++r) {
			g_ui.shown.push_back(r);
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
			for (std::size_t p = 0; p < kParts.size(); ++p) {
				auto maps = Wide(MapsText(replacer, p));
				ListView_SetItemText(g_ui.list, i, static_cast<int>(p) + 3, maps.data());
			}
			ListView_SetCheckState(g_ui.list, i, replacer.bChecked);
		}
		SyncHeaderCheck();
		EnableWindow(g_ui.generate, !g_ui.replacers.empty());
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
						bNoWinning = Button_GetCheck(g_ui.winning) == BST_CHECKED, bRaces = Button_GetCheck(g_ui.races) == BST_CHECKED,
						bRsv = Button_GetCheck(g_ui.rsv) == BST_CHECKED, bNpc = Button_GetCheck(g_ui.npc) == BST_CHECKED,
						bNewRaces = Button_GetCheck(g_ui.newRaces) == BST_CHECKED, bPenis = Button_GetCheck(g_ui.penis) == BST_CHECKED] {
			int last = -1;
			const Progress progress = [&](float a_done, const char* a_what) {
				if (const int at = static_cast<int>(a_done * 1000.f); at != last) {
					last = at;
					PostMessageW(window, kScanProgress, static_cast<WPARAM>(at), reinterpret_cast<LPARAM>(a_what));
				}
			};
			auto scanned = std::make_unique<Scanned>();
			scanned->result = Scan(mods, bDisabled, bVanilla, bNewRaces, bPenis, progress);
			// The options' rows left out of the scan, so no other row counts them
			std::erase_if(scanned->result.rows, [&](const Replacer& a_row) {
				// Every file the one the game already shows
				const bool bWinning = std::ranges::all_of(a_row.files, [](const auto& a_part) { return std::ranges::all_of(a_part, [](const Source& a_file) { return a_file.Empty() || a_file.bInPlace; }); });
				return (bNoWinning && bWinning && !a_row.bRsv) || (!bRaces && a_row.bRace) || (!bRsv && a_row.bRsv) || (!bNpc && a_row.bNpc);
			});
			scanned->contents = Contents(scanned->result.rows, progress);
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
		if (!result.error.empty()) {
			SetStatus(result.error);
		} else {
			const auto ticked = LoadTicked();
			for (auto& replacer : g_ui.replacers) {
				replacer.bChecked = !ticked || ticked->contains(KeyOf(replacer));
			}
			SetStatus(std::format("{} skin replacers found.", g_ui.replacers.size()));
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
		SetStatus(Generate(FolderPath(), rows, Button_GetCheck(g_ui.move) == BST_CHECKED, bPacked));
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

	constexpr int kSharedColumn = 2;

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
		// The tip's lines drawn here: a file's name in bold, the rows that use it after it as they are
		if (a_msg == WM_NOTIFY && reinterpret_cast<NMHDR*>(a_lParam)->hwndFrom == g_ui.tip && reinterpret_cast<NMHDR*>(a_lParam)->code == NM_CUSTOMDRAW) {
			auto* draw = reinterpret_cast<NMTTCUSTOMDRAW*>(a_lParam);
			if (draw->nmcd.dwDrawStage != CDDS_PREPAINT) {
				return CDRF_DODEFAULT;
			}
			wchar_t text[4096]{};
			TTTOOLINFOW tool{ sizeof(tool) };
			tool.hwnd = g_ui.list;
			tool.uId = 1;
			tool.lpszText = text;
			SendMessageW(g_ui.tip, TTM_GETTEXTW, std::size(text), reinterpret_cast<LPARAM>(&tool));
			const auto hdc = draw->nmcd.hdc;
			// The whole tip painted again, so no line of the last text is left under this one
			RECT client;
			GetClientRect(g_ui.tip, &client);
			if (const auto theme = OpenThemeData(g_ui.tip, L"TOOLTIP")) {
				DrawThemeBackground(theme, hdc, TTP_STANDARD, TTSS_NORMAL, &client, nullptr);
				CloseThemeData(theme);
			} else {
				FillRect(hdc, &client, GetSysColorBrush(COLOR_INFOBK));
			}
			SetBkMode(hdc, TRANSPARENT);
			SetTextColor(hdc, GetSysColor(COLOR_INFOTEXT));
			const auto old = SelectObject(hdc, g_ui.bold);
			RECT line = draw->nmcd.rc;
			for (std::wstring_view rest = text; !rest.empty();) {
				const auto end = rest.find(L"\r\n");
				const auto shown = rest.substr(0, end);
				SelectObject(hdc, shown.starts_with(L"- ") ? g_ui.font : g_ui.bold);
				RECT measured = line;
				DrawTextW(hdc, shown.data(), static_cast<int>(shown.size()), &measured, DT_SINGLELINE | DT_NOPREFIX | DT_CALCRECT);
				DrawTextW(hdc, shown.data(), static_cast<int>(shown.size()), &line, DT_SINGLELINE | DT_NOPREFIX);
				line.top += measured.bottom - measured.top;
				rest = end == std::wstring_view::npos ? std::wstring_view() : rest.substr(end + 2);
			}
			SelectObject(hdc, old);
			return CDRF_SKIPDEFAULT;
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
		g_ui.disabled = MakeControl(WC_BUTTONW, L"Include disabled mods", WS_TABSTOP | BS_AUTOCHECKBOX, kIdDisabled);
		Button_SetCheck(g_ui.disabled, BST_CHECKED);
		g_ui.vanilla = MakeControl(WC_BUTTONW, L"Exclude vanilla archives", WS_TABSTOP | BS_AUTOCHECKBOX, kIdVanilla);
		Button_SetCheck(g_ui.vanilla, BST_CHECKED);
		g_ui.winning = MakeControl(WC_BUTTONW, L"Exclude winning conflict", WS_TABSTOP | BS_AUTOCHECKBOX, kIdWinning);
		Button_SetCheck(g_ui.winning, BST_CHECKED);
		g_ui.races = MakeControl(WC_BUTTONW, L"Race variants", WS_TABSTOP | BS_AUTOCHECKBOX, kIdRaces);
		g_ui.rsv = MakeControl(WC_BUTTONW, L"RSV", WS_TABSTOP | BS_AUTOCHECKBOX, kIdRsv);
		Button_SetCheck(g_ui.rsv, BST_CHECKED);
		g_ui.npc = MakeControl(WC_BUTTONW, L"NPC", WS_TABSTOP | BS_AUTOCHECKBOX, kIdNpc);
		g_ui.newRaces = MakeControl(WC_BUTTONW, L"New races", WS_TABSTOP | BS_AUTOCHECKBOX, kIdNewRaces);
		g_ui.penis = MakeControl(WC_BUTTONW, L"Penis", WS_TABSTOP | BS_AUTOCHECKBOX, kIdPenis);
		g_ui.list = MakeControl(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_SHOWSELALWAYS, kIdList, WS_EX_CLIENTEDGE);
		g_ui.move = MakeControl(WC_BUTTONW, L"Move losing conflicts instead of copy", WS_TABSTOP | BS_AUTOCHECKBOX, kIdMove);
		Button_SetCheck(g_ui.move, IniValue(SettingsPath(), "move") != "0" ? BST_CHECKED : BST_UNCHECKED);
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
		const std::array<std::pair<const wchar_t*, int>, 10> columns{ { { L"Mod", 300 }, { L"Kind", 140 }, { L"", 32 }, { L"Head", 80 }, { L"Body", 80 }, { L"Hands", 80 }, { L"Feet", 80 }, { L"Penis", 80 }, { L"Mouth", 80 }, { L"Tail", 80 } } };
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
			// The checkboxes draw no background of their own: what they left behind is painted over
			RedrawWindow(a_hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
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
					if (const auto* changed = reinterpret_cast<NMLISTVIEW*>(a_lParam); changed->iItem >= 0 && (changed->uNewState & LVIS_SELECTED) && !(changed->uOldState & LVIS_SELECTED) && ListView_GetSelectedCount(g_ui.list) == 1) {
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
			case kIdMove:
				SaveSettings();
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
			if (g_ui.bold) {
				DeleteObject(g_ui.bold);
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
		auto result = Scan(FromUtf8(GuessModsFolder()), true, false, true, true, [](float, const char*) {});
		std::ofstream out(fs::path(command.substr(7)));
		out << "error: " << result.error << "\nrows: " << result.rows.size() << "\n";
		for (const auto& row : result.rows) {
			out << "\n" << row.mod << " | " << row.kind << (row.bDefault ? " | default" : "") << (row.bRace ? " | race" : "") << (row.bNewRace ? " | new race" : "") << "\n";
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
	// --generate: the scan with its defaults, every row packed, no window
	if (std::wstring_view(a_command) == L"--generate") {
		const auto mods = FromUtf8(GuessModsFolder());
		auto result = Scan(mods, true, false, false, false, [](float, const char*) {});
		for (auto& row : result.rows) {
			row.bChecked = true;
		}
		bool bPacked = false;
		std::ofstream(fs::temp_directory_path() / "SkinPack.generate.txt") << Generate(mods, result.rows, false, bPacked) << "\n";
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
