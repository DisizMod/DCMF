#include "Cache.h"
#include "Pex.h"
#include "Scan.h"
#include "Tri.h"
#include "Xml.h"

#include <rapidjson/document.h>

#include <filesystem>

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

		// A project file's projects as the cache keeps them
		std::vector<CachedProject> ProjectsFromCache(const rapidjson::Value& a_data)
		{
			std::vector<CachedProject> out;
			if (!a_data.IsArray()) {
				return out;
			}
			for (const auto& project : a_data.GetArray()) {
				auto& at = out.emplace_back(CachedProject{ .name = Cache::String(project, "name"), .key = Cache::String(project, "key"), .shapes = Cache::Strings(project, "shapes") });
				if (const auto sliders = project.FindMember("sliders"); sliders != project.MemberEnd() && sliders->value.IsArray()) {
					for (const auto& slider : sliders->value.GetArray()) {
						const auto zap = slider.FindMember("zap");
						at.sliders.push_back({ .name = Cache::String(slider, "name"), .bZap = zap != slider.MemberEnd() && zap->value.IsBool() && zap->value.GetBool(), .targets = Cache::Strings(slider, "targets") });
					}
				}
			}
			return out;
		}

		rapidjson::Value ProjectsToCache(const std::vector<CachedProject>& a_projects, rapidjson::Document::AllocatorType& a_allocator)
		{
			rapidjson::Value out(rapidjson::kArrayType);
			for (const auto& project : a_projects) {
				rapidjson::Value row(rapidjson::kObjectType);
				row.AddMember("name", Cache::String(project.name, a_allocator), a_allocator);
				row.AddMember("key", Cache::String(project.key, a_allocator), a_allocator);
				row.AddMember("shapes", Cache::Strings(project.shapes, a_allocator), a_allocator);
				rapidjson::Value sliders(rapidjson::kArrayType);
				for (const auto& slider : project.sliders) {
					rapidjson::Value item(rapidjson::kObjectType);
					item.AddMember("name", Cache::String(slider.name, a_allocator), a_allocator);
					item.AddMember("zap", slider.bZap, a_allocator);
					item.AddMember("targets", Cache::Strings(slider.targets, a_allocator), a_allocator);
					sliders.PushBack(item, a_allocator);
				}
				row.AddMember("sliders", sliders, a_allocator);
				out.PushBack(row, a_allocator);
			}
			return out;
		}

		// An output TRI's shapes as the cache keeps them
		std::vector<Tri::BodyTriShape> ShapesFromCache(const rapidjson::Value& a_data)
		{
			std::vector<Tri::BodyTriShape> out;
			if (a_data.IsArray()) {
				for (const auto& shape : a_data.GetArray()) {
					out.push_back({ .name = Cache::String(shape, "name"), .morphs = Cache::Strings(shape, "morphs") });
				}
			}
			return out;
		}

		rapidjson::Value ShapesToCache(const std::vector<Tri::BodyTriShape>& a_shapes, rapidjson::Document::AllocatorType& a_allocator)
		{
			rapidjson::Value out(rapidjson::kArrayType);
			for (const auto& shape : a_shapes) {
				rapidjson::Value row(rapidjson::kObjectType);
				row.AddMember("name", Cache::String(shape.name, a_allocator), a_allocator);
				row.AddMember("morphs", Cache::Strings(shape.morphs, a_allocator), a_allocator);
				out.PushBack(row, a_allocator);
			}
			return out;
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

				std::uint32_t reused = 0;
				std::uint32_t read = 0;
				for (const auto& file : files) {
					const auto origin = DataRelative(file);
					++a_context.progress.done;
					Cache::Stamp stamp;
					const bool bStamped = Cache::StampOf(file, stamp);
					std::vector<CachedProject> projects;
					if (const auto* cached = bStamped ? Cache::Find("projects"sv, origin, stamp) : nullptr) {
						projects = ProjectsFromCache(*cached);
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
						if (bStamped) {
							rapidjson::Document doc;
							Cache::Put("projects"sv, origin, stamp, ProjectsToCache(projects, doc.GetAllocator()));
						}
					}
					for (const auto& project : projects) {
						Add(a_context, project, origin);
					}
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

				std::uint32_t reused = 0;
				std::uint32_t read = 0;
				for (const auto& [key, path] : tris) {
					++a_context.progress.done;

					// BodySlide writes loose files; an archive would only be probed for nothing. A project not built has none
					Cache::Stamp stamp;
					if (!Cache::StampOf(path, false, stamp)) {
						continue;
					}

					std::vector<Tri::BodyTriShape> shapes;
					if (const auto* cached = Cache::Find("tris"sv, path, stamp)) {
						shapes = ShapesFromCache(*cached);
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
						rapidjson::Document doc;
						Cache::Put("tris"sv, path, stamp, ShapesToCache(shapes, doc.GetAllocator()));
					}

					BodyMorphSet set;
					set.key = key;
					set.tri = path;
					set.bBuilt = true;
					const Provenance provenance{ std::string(GetName()), path };
					BuiltBodyTri built{ .key = key, .tri = path };
					std::unordered_map<std::string_view, std::size_t> index;
					std::unordered_set<std::string_view> builtMorphs;
					for (const auto& shape : shapes) {
						built.shapes.push_back(shape.name);
						for (const auto& name : shape.morphs) {
							if (builtMorphs.insert(name).second) {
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
