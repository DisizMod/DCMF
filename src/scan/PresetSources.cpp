#include "Cache.h"
#include "Scan.h"
#include "Xml.h"

#include <charconv>

namespace Scan
{
	namespace
	{
		// BodySlide's CalienteTools/BodySlide/SliderPresets/*.xml: a preset is a value per slider at each weight
		class BodySlidePresets : public ISource
		{
		public:
			std::string_view GetName() const override { return "BodySlide presets"sv; }
			Target GetTarget() const override { return Target::kBodyPresets; }

			void Run(Context& a_context) override
			{
				const auto files = Files::List("CalienteTools/BodySlide/SliderPresets"sv, ".xml"sv, true);
				a_context.progress.total = static_cast<uint32_t>(files.size());

				for (const auto& file : files) {
					++a_context.progress.done;

					const auto origin = Files::Normalize(file.generic_string());
					std::vector<BodyPreset> presets;
					Cache::Stamp stamp;
					const bool bStamped = Cache::StampOf(file, stamp);
					if (const auto* cached = bStamped ? Cache::Find("presets"sv, origin, stamp) : nullptr) {
						presets = FromCache(*cached);
					} else {
						Xml::Node root;
						std::string error;
						if (!Xml::Parse(Files::ReadText(file), root, error)) {
							a_context.Report(origin, error);
							continue;
						}
						presets = Read(root);
						if (bStamped) {
							rapidjson::Document doc;
							Cache::Put("presets"sv, origin, stamp, ToCache(presets, doc.GetAllocator()));
						}
					}

					const Provenance provenance{ std::string(GetName()), origin };
					for (auto& out : presets) {
						out.origin = origin;
						out.foundBy.push_back(provenance);
						a_context.out.bodyPresets.push_back(std::move(out));
					}
				}
			}

		private:
			// Each preset a file holds: its name, its set, its groups and its sliders at both weights
			static std::vector<BodyPreset> Read(const Xml::Node& a_root)
			{
				std::vector<BodyPreset> presets;
				for (const auto& preset : a_root.children) {
					if (preset.name != "Preset") {
						continue;
					}
					auto& out = presets.emplace_back();
					out.name = preset.Attribute("name");
					out.set = preset.Attribute("set");
					for (const auto& child : preset.children) {
						if (child.name == "Group") {
							out.groups.emplace_back(child.Attribute("name"));
						} else if (child.name == "SetSlider") {
							const auto name = child.Attribute("name");
							const auto text = child.Attribute("value");
							float value = 0.f;
							std::from_chars(text.data(), text.data() + text.size(), value);
							auto slider = std::ranges::find(out.sliders, name, &BodyPreset::Slider::name);
							if (slider == out.sliders.end()) {
								slider = out.sliders.insert(out.sliders.end(), { std::string(name), 0.f, 0.f });
							}
							(child.Attribute("size") == "small" ? slider->atZero : slider->atHundred) = value;
						}
					}
				}
				return presets;
			}

			// The presets as the cache keeps them
			static std::vector<BodyPreset> FromCache(const rapidjson::Value& a_data)
			{
				std::vector<BodyPreset> presets;
				if (!a_data.IsArray()) {
					return presets;
				}
				for (const auto& preset : a_data.GetArray()) {
					auto& out = presets.emplace_back();
					out.name = Cache::String(preset, "name");
					out.set = Cache::String(preset, "set");
					out.groups = Cache::Strings(preset, "groups");
					if (const auto sliders = preset.FindMember("sliders"); sliders != preset.MemberEnd() && sliders->value.IsArray()) {
						for (const auto& slider : sliders->value.GetArray()) {
							const auto low = slider.FindMember("small");
							const auto high = slider.FindMember("big");
							out.sliders.push_back({ Cache::String(slider, "name"), low != slider.MemberEnd() && low->value.IsNumber() ? low->value.GetFloat() : 0.f, high != slider.MemberEnd() && high->value.IsNumber() ? high->value.GetFloat() : 0.f });
						}
					}
				}
				return presets;
			}

			static rapidjson::Value ToCache(const std::vector<BodyPreset>& a_presets, rapidjson::Document::AllocatorType& a_allocator)
			{
				rapidjson::Value out(rapidjson::kArrayType);
				for (const auto& preset : a_presets) {
					rapidjson::Value row(rapidjson::kObjectType);
					row.AddMember("name", Cache::String(preset.name, a_allocator), a_allocator);
					row.AddMember("set", Cache::String(preset.set, a_allocator), a_allocator);
					row.AddMember("groups", Cache::Strings(preset.groups, a_allocator), a_allocator);
					rapidjson::Value sliders(rapidjson::kArrayType);
					for (const auto& slider : preset.sliders) {
						rapidjson::Value item(rapidjson::kObjectType);
						item.AddMember("name", Cache::String(slider.name, a_allocator), a_allocator);
						item.AddMember("small", slider.atZero, a_allocator);
						item.AddMember("big", slider.atHundred, a_allocator);
						sliders.PushBack(item, a_allocator);
					}
					row.AddMember("sliders", sliders, a_allocator);
					out.PushBack(row, a_allocator);
				}
				return out;
			}
		};
	}

	void AddPresetSources(Scanner& a_scanner)
	{
		a_scanner.AddSource(std::make_unique<BodySlidePresets>());
	}
}
