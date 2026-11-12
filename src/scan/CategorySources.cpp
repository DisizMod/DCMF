#include "Cache.h"
#include "Scan.h"
#include "Xml.h"

namespace Scan
{
	namespace
	{
		// BodySlide's CalienteTools/BodySlide/SliderCategories/*.xml
		class BodySlideSliderCategories : public ISource
		{
		public:
			std::string_view GetName() const override { return "BodySlide slider categories"sv; }
			Target GetTarget() const override { return Target::kBodySlideCategories; }

			void Run(Context& a_context) override
			{
				const auto files = Files::List("CalienteTools/BodySlide/SliderCategories"sv, ".xml"sv, true);
				a_context.progress.total = static_cast<uint32_t>(files.size());

				for (const auto& file : files) {
					++a_context.progress.done;

					const auto origin = Files::Normalize(file.generic_string());
					rapidjson::Document doc;
					auto& allocator = doc.GetAllocator();
					rapidjson::Value read(rapidjson::kArrayType);
					Cache::Stamp stamp;
					const bool bStamped = Cache::StampOf(file, stamp);
					const auto* categories = bStamped ? Cache::Find("categories"sv, origin, stamp) : nullptr;
					if (!categories) {
						Xml::Node root;
						std::string error;
						if (!Xml::Parse(Files::ReadText(file), root, error)) {
							a_context.Report(origin, error);
							continue;
						}
						// The categories as the cache keeps them: each with its sliders' names and display names
						for (const auto& category : root.children) {
							if (category.name != "Category") {
								continue;
							}
							rapidjson::Value sliders(rapidjson::kArrayType);
							for (const auto& slider : category.children) {
								if (slider.name != "Slider") {
									continue;
								}
								rapidjson::Value item(rapidjson::kObjectType);
								item.AddMember("name", Cache::String(slider.Attribute("name"), allocator), allocator);
								item.AddMember("display", Cache::String(slider.Attribute("displayname"), allocator), allocator);
								sliders.PushBack(item, allocator);
							}
							rapidjson::Value row(rapidjson::kObjectType);
							row.AddMember("name", Cache::String(category.Attribute("name"), allocator), allocator);
							row.AddMember("sliders", sliders, allocator);
							read.PushBack(row, allocator);
						}
						if (bStamped) {
							Cache::Put("categories"sv, origin, stamp, read);
						}
						categories = &read;
					}

					if (!categories->IsArray()) {
						a_context.Report(origin, "its cache row is malformed");
						continue;
					}
					const Provenance provenance{ std::string(GetName()), origin };
					for (const auto& category : categories->GetArray()) {
						BodySlideCategory out;
						out.name = Cache::String(category, "name");
						if (const auto sliders = category.FindMember("sliders"); sliders != category.MemberEnd() && sliders->value.IsArray()) {
							for (const auto& slider : sliders->value.GetArray()) {
								Morph morph;
								morph.name = Cache::String(slider, "name");
								morph.display = Cache::String(slider, "display");
								morph.foundBy.push_back(provenance);
								out.sliders.push_back(std::move(morph));
							}
						}
						out.foundBy.push_back(provenance);
						a_context.out.categories.push_back(std::move(out));
					}
				}
			}
		};
	}

	void AddCategorySources(Scanner& a_scanner)
	{
		a_scanner.AddSource(std::make_unique<BodySlideSliderCategories>());
	}
}
