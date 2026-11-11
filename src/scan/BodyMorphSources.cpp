#include "Pex.h"
#include "Scan.h"
#include "Tri.h"
#include "Xml.h"

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <filesystem>
#include <fstream>

namespace Scan
{
	namespace
	{
		std::string PluginOf(const RE::TESForm* a_form)
		{
			const auto* file = a_form->GetFile(0);
			return file ? std::string(file->GetFilename()) : std::string{};
		}

		std::string DataRelative(const std::filesystem::path& a_path)
		{
			return Files::Normalize(a_path.generic_string());
		}

		// Every armor addon's mesh, to be matched against what BodySlide builds
		class ArmorAddonRecords : public ISource
		{
		public:
			std::string_view GetName() const override { return "Armor addon records"sv; }
			Target GetTarget() const override { return Target::kBodyMorphs; }
			Stage GetStage() const override { return Stage::kRecords; }

			void Run(Context& a_context) override
			{
				auto* dataHandler = RE::TESDataHandler::GetSingleton();
				if (!dataHandler) {
					a_context.Report(""sv, "no data handler");
					return;
				}

				const auto& addons = dataHandler->GetFormArray<RE::TESObjectARMA>();
				a_context.progress.total = addons.size();

				for (const auto* addon : addons) {
					++a_context.progress.done;
					if (!addon) {
						continue;
					}
					ArmorAddon out;
					out.formID = addon->GetFormID();
					out.plugin = PluginOf(addon);
					for (int sex = 0; sex < 2; ++sex) {
						if (const char* model = addon->bipedModels[sex].GetModel(); model && *model) {
							out.models[sex] = Files::Normalize(model);
						}
					}
					a_context.out.armorAddons.push_back(std::move(out));
				}
			}
		};

		// What each output TRI read to, and what each BodySlide project file holds, kept in DCMF's plugin folder between
		// sessions: a file whose size and time have not changed is not opened again
		struct TriCacheEntry
		{
			std::uintmax_t size = 0;
			std::int64_t time = 0;
			std::vector<Tri::BodyTriShape> shapes;
		};
		using TriCache = std::unordered_map<std::string, TriCacheEntry>;

		// One project of a project file as the scan reads it: what it builds, its shapes, and each slider with the shapes it moves
		struct CachedSlider
		{
			std::string name;
			bool bZap = false;
			std::vector<std::string> targets;
		};
		struct CachedProject
		{
			std::string name;
			std::string key;
			std::vector<std::string> shapes;
			std::vector<CachedSlider> sliders;
		};
		struct ProjectCacheEntry
		{
			std::uintmax_t size = 0;
			std::int64_t time = 0;
			std::vector<CachedProject> projects;
		};
		using ProjectCache = std::unordered_map<std::string, ProjectCacheEntry>;

		constexpr int kCacheVersion = 2;
		constexpr auto kCachePath = "Data/SKSE/Plugins/DCMF/DCMF.scancache.json";

		// Loaded once, and written whole by each source that changed its part
		std::mutex g_cacheLock;
		bool g_bCacheLoaded = false;
		TriCache g_tris;
		ProjectCache g_projects;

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

		// A row's file stamp, false when the row has none
		bool Stamp(const rapidjson::Value& a_row, std::string& a_path, std::uintmax_t& a_size, std::int64_t& a_time)
		{
			const auto file = a_row.FindMember("path");
			const auto size = a_row.FindMember("size");
			const auto time = a_row.FindMember("time");
			if (file == a_row.MemberEnd() || !file->value.IsString() || size == a_row.MemberEnd() || !size->value.IsUint64() || time == a_row.MemberEnd() || !time->value.IsInt64()) {
				return false;
			}
			a_path = file->value.GetString();
			a_size = size->value.GetUint64();
			a_time = time->value.GetInt64();
			return true;
		}

		// Under the lock: nothing when there is none yet; a cache that cannot be read is said, and every file read again
		void LoadCache()
		{
			if (g_bCacheLoaded) {
				return;
			}
			g_bCacheLoaded = true;
			if (!std::filesystem::exists(kCachePath)) {
				return;
			}
			const auto text = Files::ReadText(kCachePath);
			rapidjson::Document doc;
			if (doc.Parse(text.data()).HasParseError() || !doc.IsObject()) {
				logger::warn("scan: the cache {} is not valid JSON; every file it keeps is read again", kCachePath);
				return;
			}
			const auto version = doc.FindMember("version");
			if (version == doc.MemberEnd() || !version->value.IsInt() || version->value.GetInt() != kCacheVersion) {
				logger::info("scan: the cache is from another version; every file it keeps is read again");
				return;
			}
			if (const auto tris = doc.FindMember("tris"); tris != doc.MemberEnd() && tris->value.IsArray()) {
				for (const auto& tri : tris->value.GetArray()) {
					std::string path;
					TriCacheEntry entry;
					const auto shapes = tri.FindMember("shapes");
					if (!Stamp(tri, path, entry.size, entry.time) || shapes == tri.MemberEnd() || !shapes->value.IsArray()) {
						logger::warn("scan: a TRI cache row is malformed and is read again");
						continue;
					}
					for (const auto& shape : shapes->value.GetArray()) {
						entry.shapes.push_back({ .name = String(shape, "name"), .morphs = Strings(shape, "morphs") });
					}
					g_tris.emplace(std::move(path), std::move(entry));
				}
			}
			if (const auto files = doc.FindMember("projects"); files != doc.MemberEnd() && files->value.IsArray()) {
				for (const auto& file : files->value.GetArray()) {
					std::string path;
					ProjectCacheEntry entry;
					const auto projects = file.FindMember("sets");
					if (!Stamp(file, path, entry.size, entry.time) || projects == file.MemberEnd() || !projects->value.IsArray()) {
						logger::warn("scan: a project cache row is malformed and is read again");
						continue;
					}
					for (const auto& project : projects->value.GetArray()) {
						auto& out = entry.projects.emplace_back(CachedProject{ .name = String(project, "name"), .key = String(project, "key"), .shapes = Strings(project, "shapes") });
						if (const auto sliders = project.FindMember("sliders"); sliders != project.MemberEnd() && sliders->value.IsArray()) {
							for (const auto& slider : sliders->value.GetArray()) {
								const auto zap = slider.FindMember("zap");
								out.sliders.push_back({ .name = String(slider, "name"), .bZap = zap != slider.MemberEnd() && zap->value.IsBool() && zap->value.GetBool(), .targets = Strings(slider, "targets") });
							}
						}
					}
					g_projects.emplace(std::move(path), std::move(entry));
				}
			}
		}

		// Under the lock
		void SaveCache()
		{
			rapidjson::StringBuffer buffer;
			rapidjson::Writer writer(buffer);
			const auto string = [&](const std::string& a_text) { writer.String(a_text.data(), static_cast<rapidjson::SizeType>(a_text.size())); };
			const auto strings = [&](const std::vector<std::string>& a_texts) {
				writer.StartArray();
				for (const auto& text : a_texts) {
					string(text);
				}
				writer.EndArray();
			};
			const auto stamp = [&](const std::string& a_path, std::uintmax_t a_size, std::int64_t a_time) {
				writer.Key("path");
				string(a_path);
				writer.Key("size");
				writer.Uint64(a_size);
				writer.Key("time");
				writer.Int64(a_time);
			};
			writer.StartObject();
			writer.Key("version");
			writer.Int(kCacheVersion);
			writer.Key("tris");
			writer.StartArray();
			for (const auto& [file, entry] : g_tris) {
				writer.StartObject();
				stamp(file, entry.size, entry.time);
				writer.Key("shapes");
				writer.StartArray();
				for (const auto& shape : entry.shapes) {
					writer.StartObject();
					writer.Key("name");
					string(shape.name);
					writer.Key("morphs");
					strings(shape.morphs);
					writer.EndObject();
				}
				writer.EndArray();
				writer.EndObject();
			}
			writer.EndArray();
			writer.Key("projects");
			writer.StartArray();
			for (const auto& [file, entry] : g_projects) {
				writer.StartObject();
				stamp(file, entry.size, entry.time);
				writer.Key("sets");
				writer.StartArray();
				for (const auto& project : entry.projects) {
					writer.StartObject();
					writer.Key("name");
					string(project.name);
					writer.Key("key");
					string(project.key);
					writer.Key("shapes");
					strings(project.shapes);
					writer.Key("sliders");
					writer.StartArray();
					for (const auto& slider : project.sliders) {
						writer.StartObject();
						writer.Key("name");
						string(slider.name);
						writer.Key("zap");
						writer.Bool(slider.bZap);
						writer.Key("targets");
						strings(slider.targets);
						writer.EndObject();
					}
					writer.EndArray();
					writer.EndObject();
				}
				writer.EndArray();
				writer.EndObject();
			}
			writer.EndArray();
			writer.EndObject();
			std::ofstream out(kCachePath, std::ios::binary | std::ios::trunc);
			if (!out || !out.write(buffer.GetString(), static_cast<std::streamsize>(buffer.GetSize()))) {
				logger::warn("scan: the cache {} could not be written", kCachePath);
			}
		}

		// A file's size and time, false when it cannot be read
		bool StampOf(const std::filesystem::path& a_file, std::uintmax_t& a_size, std::int64_t& a_time)
		{
			std::error_code ec;
			a_size = std::filesystem::file_size(a_file, ec);
			a_time = ec ? 0 : static_cast<std::int64_t>(std::filesystem::last_write_time(a_file, ec).time_since_epoch().count());
			return !ec;
		}

		// BodySlide's CalienteTools/BodySlide/SliderSets/*.osp: what each project builds, and its sliders
		class BodySlideProjects : public ISource
		{
		public:
			std::string_view GetName() const override { return "BodySlide projects"sv; }
			Target GetTarget() const override { return Target::kBodyMorphs; }

			void Run(Context& a_context) override
			{
				const auto files = Files::List("CalienteTools/BodySlide/SliderSets"sv, ".osp"sv, true);
				a_context.progress.total = static_cast<uint32_t>(files.size());

				std::scoped_lock lock(g_cacheLock);
				LoadCache();
				ProjectCache next;
				std::uint32_t reused = 0;
				std::uint32_t read = 0;
				for (const auto& file : files) {
					const auto origin = DataRelative(file);
					++a_context.progress.done;
					std::uintmax_t size = 0;
					std::int64_t time = 0;
					const bool bStamped = StampOf(file, size, time);
					std::vector<CachedProject> projects;
					if (const auto cached = g_projects.find(origin); bStamped && cached != g_projects.end() && cached->second.size == size && cached->second.time == time) {
						projects = cached->second.projects;
						++reused;
					} else {
						Xml::Node root;
						std::string error;
						if (!Xml::Parse(Files::ReadText(file), root, error)) {
							a_context.Report(origin, error);
							continue;
						}
						projects = Read(root);
						++read;
					}
					if (bStamped) {
						next.insert_or_assign(origin, ProjectCacheEntry{ size, time, projects });
					}
					for (const auto& project : projects) {
						Add(a_context, project, origin);
					}
				}
				if (read > 0 || next.size() != g_projects.size()) {
					g_projects = std::move(next);
					SaveCache();
				}
				logger::info("scan: BodySlide projects: {} file(s) from the cache, {} read from disk", reused, read);
			}

		private:
			// Each project a file holds that builds a mesh
			static std::vector<CachedProject> Read(const Xml::Node& a_root)
			{
				std::vector<CachedProject> projects;
				for (const auto& project : a_root.children) {
					if (project.name != "SliderSet") {
						continue;
					}
					const auto* outputPath = project.Child("OutputPath");
					const auto* outputFile = project.Child("OutputFile");
					if (!outputPath || !outputFile || outputFile->text.empty()) {
						continue;
					}
					auto& out = projects.emplace_back();
					out.key = Files::Normalize(outputPath->text + "/" + outputFile->text);
					if (!out.key.starts_with("meshes/")) {
						out.key.insert(0, "meshes/");
					}
					out.name = project.Attribute("name");
					for (const auto& child : project.children) {
						if (child.name == "Shape") {
							out.shapes.push_back(child.text.empty() ? std::string(child.Attribute("target")) : child.text);
						} else if (child.name == "Slider") {
							auto& slider = out.sliders.emplace_back(CachedSlider{ .name = std::string(child.Attribute("name")), .bZap = child.Attribute("zap") == "true" });
							for (const auto& data : child.children) {
								if (const auto target = data.Attribute("target"); data.name == "Data" && !target.empty()) {
									slider.targets.emplace_back(target);
								}
							}
						}
					}
				}
				return projects;
			}

			// A project into the catalogue, as the file's own read would put it
			void Add(Context& a_context, const CachedProject& a_project, const std::string& a_origin) const
			{
				BodyMorphSet set;
				set.key = a_project.key;
				set.project = a_project.name;
				set.tri = set.key + ".tri";
				set.shapes = a_project.shapes;
				BodySlideProject own{ .name = set.project, .key = set.key, .origin = a_origin, .shapes = a_project.shapes };
				for (const auto& slider : a_project.sliders) {
					own.sliders.push_back(slider.name);
					if (slider.bZap) {
						set.zaps.push_back(slider.name);
					} else {
						set.morphs.push_back({ .name = slider.name, .shapes = slider.targets });
					}
				}
				set.foundBy.push_back({ std::string(GetName()), a_origin });
				a_context.out.bodyMorphs.push_back(std::move(set));
				a_context.out.projects.push_back(std::move(own));
			}
		};

		// The .tri BodySlide writes beside the mesh it builds: the project was built, and these are its morphs
		class BodySlideOutputTris : public ISource
		{
		public:
			std::string_view GetName() const override { return "BodySlide output TRIs"sv; }
			Target GetTarget() const override { return Target::kBodyMorphs; }
			Stage GetStage() const override { return Stage::kFollowUp; }

			void Run(Context& a_context) override
			{
				std::vector<std::pair<std::string, std::string>> tris;
				for (const auto& set : a_context.records.bodyMorphs) {
					if (!set.tri.empty()) {
						tris.emplace_back(set.key, set.tri);
					}
				}
				a_context.progress.total = static_cast<uint32_t>(tris.size());

				std::scoped_lock lock(g_cacheLock);
				LoadCache();
				const auto& cache = g_tris;
				TriCache next;
				std::uint32_t reused = 0;
				std::uint32_t read = 0;
				for (const auto& [key, path] : tris) {
					++a_context.progress.done;

					// BodySlide writes loose files; an archive would only be probed for nothing. A project not built has none
					const auto file = std::filesystem::path("Data") / Files::Normalize(path);
					std::uintmax_t size = 0;
					std::int64_t time = 0;
					if (!StampOf(file, size, time)) {
						continue;
					}

					std::vector<Tri::BodyTriShape> shapes;
					if (const auto cached = cache.find(path); cached != cache.end() && cached->second.size == size && cached->second.time == time) {
						shapes = cached->second.shapes;
						++reused;
					} else {
						const auto bytes = Files::Read(path, false);
						if (bytes.empty()) {
							continue;
						}
						std::string error;
						if (!Tri::ReadBodyTri(bytes, shapes, error)) {
							a_context.Report(path, error);
							continue;
						}
						++read;
					}
					next.insert_or_assign(path, TriCacheEntry{ size, time, shapes });

					BodyMorphSet set;
					set.key = key;
					set.tri = path;
					set.bBuilt = true;
					const Provenance provenance{ std::string(GetName()), path };
					BuiltBodyTri built{ .key = key, .tri = path };
					std::unordered_map<std::string_view, std::size_t> index;
					for (const auto& shape : shapes) {
						built.shapes.push_back(shape.name);
						for (const auto& name : shape.morphs) {
							if (std::ranges::find(built.morphs, name) == built.morphs.end()) {
								built.morphs.push_back(name);
							}
							if (const auto it = index.find(name); it != index.end()) {
								set.morphs[it->second].shapes.push_back(shape.name);
							} else {
								index.emplace(name, set.morphs.size());
								set.morphs.push_back({ .name = name, .shapes = { shape.name }, .foundBy = { provenance } });
							}
						}
					}
					set.foundBy.push_back(provenance);
					a_context.out.bodyMorphs.push_back(std::move(set));
					a_context.out.builtTris.push_back(std::move(built));
				}
				if (read > 0 || next.size() != g_tris.size()) {
					g_tris = std::move(next);
					SaveCache();
				}
				logger::info("scan: output TRIs: {} from the cache, {} read from disk", reused, read);
			}
		};

		// RaceMenu morph scripts (UBE, CBBE 3BA, BHUNP, HIMBO): the morph names they fill their slider arrays with
		class RaceMenuMorphScripts : public ISource
		{
		public:
			std::string_view GetName() const override { return "RaceMenu morph scripts"sv; }
			Target GetTarget() const override { return Target::kBodyMorphs; }

			void Run(Context& a_context) override
			{
				constexpr auto marker = "SetBodyMorph"sv;

				const auto files = Files::List("Scripts"sv, ".pex"sv, false);
				a_context.progress.total = static_cast<uint32_t>(files.size());

				for (const auto& file : files) {
					++a_context.progress.done;

					const auto origin = DataRelative(file);
					const auto bytes = Files::Read(origin, false);
					const auto* begin = reinterpret_cast<const char*>(bytes.data());
					if (std::search(begin, begin + bytes.size(), marker.begin(), marker.end()) == begin + bytes.size()) {
						continue;
					}

					Pex::Script script;
					std::string error;
					if (!Pex::Read(bytes, script, error)) {
						a_context.Report(origin, error);
						continue;
					}

					ReadScript(a_context, script, origin);
				}
			}

		private:
			struct Array
			{
				std::string_view name;
				std::vector<std::string_view> elements;
			};

			void ReadScript(Context& a_context, const Pex::Script& a_script, const std::string& a_origin) const
			{
				// Arrays filled one element at a time with string literals, directly or through a temporary
				std::vector<Array> arrays;
				for (const auto& function : a_script.functions) {
					std::unordered_map<std::string_view, std::string_view> literals;
					for (const auto& instruction : function.code) {
						const auto& args = instruction.arguments;
						if (instruction.opcode == Pex::Instruction::kAssign && args.size() == 2 && args[0].type == Pex::Value::Type::kIdentifier) {
							if (args[1].type == Pex::Value::Type::kString) {
								literals[args[0].text] = args[1].text;
							} else {
								literals.erase(args[0].text);
							}
						} else if (instruction.opcode == Pex::Instruction::kArraySetElement && args.size() == 3 && args[1].type == Pex::Value::Type::kInt && args[1].integer >= 0) {
							std::string_view value;
							if (args[2].type == Pex::Value::Type::kString) {
								value = args[2].text;
							} else if (const auto it = literals.find(args[2].text); args[2].type == Pex::Value::Type::kIdentifier && it != literals.end()) {
								value = it->second;
							} else {
								continue;
							}
							auto array = std::ranges::find(arrays, args[0].text, &Array::name);
							if (array == arrays.end()) {
								array = arrays.insert(arrays.end(), { args[0].text });
							}
							const auto index = static_cast<std::size_t>(args[1].integer);
							if (array->elements.size() <= index) {
								array->elements.resize(index + 1);
							}
							array->elements[index] = value;
						}
					}
				}

				const auto isDisplay = [](std::string_view a_name) {
					std::string lower(a_name);
					std::ranges::transform(lower, lower.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
					return lower.find("display") != std::string::npos;
				};

				BodyMorphSet set;
				set.key = "script:" + std::string(a_script.name);
				const Provenance provenance{ std::string(GetName()), a_origin };

				std::vector<const Array*> displays;
				for (const auto& array : arrays) {
					if (isDisplay(array.name)) {
						displays.push_back(&array);
					}
				}

				for (const auto& array : arrays) {
					if (isDisplay(array.name) || array.elements.size() < 3) {
						continue;
					}
					// Its display names: the first unclaimed display array of the same length
					const Array* display = nullptr;
					for (auto& candidate : displays) {
						if (candidate && candidate->elements.size() == array.elements.size()) {
							display = candidate;
							candidate = nullptr;
							break;
						}
					}
					for (std::size_t i = 0; i < array.elements.size(); ++i) {
						if (array.elements[i].empty()) {
							continue;
						}
						Morph morph;
						morph.name = array.elements[i];
						morph.category = array.name;
						if (display && !display->elements[i].empty()) {
							morph.display = display->elements[i];
						}
						morph.foundBy.push_back(provenance);
						set.morphs.push_back(std::move(morph));
					}
				}

				if (set.morphs.empty()) {
					return;
				}
				set.foundBy.push_back(provenance);
				a_context.out.bodyMorphs.push_back(std::move(set));
			}
		};
	}

	void AddBodyMorphSources(Scanner& a_scanner)
	{
		a_scanner.AddSource(std::make_unique<ArmorAddonRecords>());
		a_scanner.AddSource(std::make_unique<BodySlideProjects>());
		a_scanner.AddSource(std::make_unique<BodySlideOutputTris>());
		a_scanner.AddSource(std::make_unique<RaceMenuMorphScripts>());
	}
}
