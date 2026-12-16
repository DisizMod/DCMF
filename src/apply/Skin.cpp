#include "Skin.h"

#include "ActorState.h"
#include "BodyTypes.h"
#include "Overlay.h"
#include "Resources.h"
#include "SkinSets.h"

namespace Apply
{
	namespace
	{
		constexpr std::size_t kMaps = static_cast<std::size_t>(Skins::Map::kTotal);

		RE::BSLightingShaderMaterialBase* MaterialOf(RE::BSGeometry* a_geometry)
		{
			auto& runtime = a_geometry->GetGeometryRuntimeData();
			auto* shader = runtime.shaderProperty ? netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.shaderProperty.get()) : nullptr;
			return shader ? static_cast<RE::BSLightingShaderMaterialBase*>(shader->material) : nullptr;
		}

		bool Under(const RE::NiAVObject* a_object, const RE::NiAVObject* a_ancestor)
		{
			for (const auto* at = a_object; at; at = at->parent) {
				if (at == a_ancestor) {
					return true;
				}
			}
			return false;
		}

		bool IsOverlayName(const RE::NiAVObject* a_object)
		{
			const std::string_view name = a_object && a_object->name.c_str() ? a_object->name.c_str() : "";
			return name.find("[Ovl") != std::string_view::npos || name.find("[SOvl") != std::string_view::npos || name.starts_with(Overlay::kNodePrefix);
		}

		// The material's slot for a map: the skin's four on the base, the face material's subsurface and tint on its own; a skin's tone has no slot
		RE::NiPointer<RE::NiSourceTexture>* SlotOf(RE::BSLightingShaderMaterialBase* a_material, Skins::Map a_map)
		{
			const bool bFace = a_material->GetFeature() == RE::BSShaderMaterial::Feature::kFaceGen;
			switch (a_map) {
			case Skins::Map::kDiffuse:
				return &a_material->diffuseTexture;
			case Skins::Map::kNormal:
				return &a_material->normalTexture;
			case Skins::Map::kSpecular:
				return &a_material->specularBackLightingTexture;
			case Skins::Map::kSubsurface:
				return bFace ? &static_cast<RE::BSLightingShaderMaterialFacegen*>(a_material)->subsurfaceTexture : &a_material->rimSoftLightingTexture;
			case Skins::Map::kTint:
				return bFace ? &static_cast<RE::BSLightingShaderMaterialFacegen*>(a_material)->tintTexture : nullptr;
			default:
				return nullptr;
			}
		}

		std::string Lower(std::string_view a_text)
		{
			std::string out(a_text);
			for (auto& c : out) {
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			}
			return out;
		}

		// The face's shapes are named after their head parts by editor ID: the actor's own parts, the race's for its sex, and
		// their extra parts
		std::unordered_map<std::string, const RE::BGSHeadPart*> HeadPartsOf(RE::Actor* a_actor)
		{
			std::unordered_map<std::string, const RE::BGSHeadPart*> out;
			const std::function<void(const RE::BGSHeadPart*)> add = [&](const RE::BGSHeadPart* a_part) {
				if (!a_part || a_part->formEditorID.empty() || !out.emplace(Lower(a_part->formEditorID.c_str()), a_part).second) {
					return;
				}
				for (const auto* extra : a_part->extraParts) {
					add(extra);
				}
			};
			auto* base = a_actor->GetActorBase();
			for (std::int8_t i = 0; base && base->headParts && i < base->numHeadParts; ++i) {
				add(base->headParts[i]);
			}
			auto* race = a_actor->GetRace();
			const auto sex = base && base->GetSex() == RE::SEX::kFemale ? 1 : 0;
			if (const auto* face = race ? race->faceRelatedData[sex] : nullptr; face && face->headParts) {
				for (const auto* part : *face->headParts) {
					add(part);
				}
			}
			return out;
		}

		// Every skin shape by the biped slot it hangs under, and the FaceGen shape under the face node, with what each holds
		void Bind(SkinData& a_data, RE::Actor* a_actor)
		{
			a_data.targets.clear();
			auto* faceNode = a_actor->GetFaceNodeSkinned();

			const auto hold = [&](SkinTarget& a_target) {
				auto* material = MaterialOf(a_target.geometry.get());
				for (std::size_t m = 0; m < kMaps; ++m) {
					if (auto* slot = material ? SlotOf(material, static_cast<Skins::Map>(m)) : nullptr) {
						a_target.own[m] = *slot;
					}
				}
			};

			const auto visit = [&](auto& a_self, RE::NiAVObject* a_object, Scan::SkinPart a_part) -> void {
				if (!a_object || a_object == faceNode) {
					return;
				}
				if (auto* geometry = a_object->AsGeometry()) {
					// The slot's skin: shapes whose shader takes the actor's skin tone; 3BA's genitals, with their own texture, do not
					auto* material = MaterialOf(geometry);
					auto* shader = netimmerse_cast<RE::BSLightingShaderProperty*>(geometry->GetGeometryRuntimeData().shaderProperty.get());
					if (!material || !shader || IsOverlayName(a_object) || !(shader->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kFaceGenRGBTint) || Skin::TintMappedTone(geometry))) {
						return;
					}
					SkinTarget target;
					target.geometry = RE::NiPointer(geometry);
					target.part = a_part;
					hold(target);
					a_data.targets.push_back(std::move(target));
					return;
				}
				if (auto* node = a_object->AsNode()) {
					for (const auto& child : node->GetChildren()) {
						a_self(a_self, child.get(), a_part);
					}
				}
			};
			if (const auto& biped = a_actor->GetCurrentBiped()) {
				for (const auto [slot, part] : { std::pair{ RE::BIPED_OBJECT::kBody, Scan::SkinPart::kBody }, std::pair{ RE::BIPED_OBJECT::kHands, Scan::SkinPart::kHands }, std::pair{ RE::BIPED_OBJECT::kFeet, Scan::SkinPart::kFeet },
					     std::pair{ RE::BIPED_OBJECT::kModPelvisSecondary, Scan::SkinPart::kPenis }, std::pair{ RE::BIPED_OBJECT::kTail, Scan::SkinPart::kTail } }) {
					visit(visit, biped->objects[slot].partClone.get(), part);
				}
			}

			if (faceNode) {
				// The mouth by the head type's row: the game has no mouth type
				const auto headParts = HeadPartsOf(a_actor);
				std::unordered_set<std::string> mouths;
				for (const auto& id : BodyTypes::MouthsOf(BodyTypes::HeadPathOf(a_actor))) {
					mouths.insert(Lower(id));
				}
				for (const auto& child : faceNode->GetChildren()) {
					auto* geometry = child ? child->AsGeometry() : nullptr;
					auto* material = geometry ? MaterialOf(geometry) : nullptr;
					if (!material || IsOverlayName(child.get())) {
						continue;
					}
					const auto name = Lower(child->name.c_str() ? child->name.c_str() : "");
					const auto part = headParts.find(name);
					if (part == headParts.end()) {
						continue;
					}
					SkinTarget target;
					target.geometry = RE::NiPointer(geometry);
					target.bFace = material->GetFeature() == RE::BSShaderMaterial::Feature::kFaceGen;
					if (mouths.contains(name)) {
						target.part = Scan::SkinPart::kMouth;
					} else if (part->second->type == RE::BGSHeadPart::HeadPartType::kFace) {
						target.part = Scan::SkinPart::kHead;
					} else {
						continue;
					}
					hold(target);
					a_data.targets.push_back(std::move(target));
				}
			}
		}

		// A map loaded the way the engine loads a set's; null when it would not, and the slot is left alone
		RE::NiPointer<RE::NiSourceTexture> Load(const std::string& a_path)
		{
			RE::NiPointer<RE::NiSourceTexture> loaded;
			std::string full = a_path;
			std::ranges::replace(full, '/', '\\');
			if (full.size() <= 9 || _strnicmp(full.c_str(), "textures\\", 9) != 0) {
				full = "textures\\" + full;
			}
			auto set = RE::NiPointer<RE::BSTextureSet>{ RE::BSShaderTextureSet::Create() };
			set->SetTexturePath(RE::BSTextureSet::Texture::kDiffuse, full.c_str());
			set->SetTexture(RE::BSTextureSet::Texture::kDiffuse, loaded);
			return loaded;
		}

		// Marks a skin shape drawn with the face's material for a tint map; its value the tone it had, packed 0xRRGGBB
		constexpr auto kTintMapped = "DCMF Tint Map"sv;
		// The detail map vanilla heads wear, which leaves the colour as it is
		constexpr auto kBlankDetail = "actors\\character\\female\\blankdetailmap.dds"sv;

		RE::BSLightingShaderProperty* ShaderOf(RE::BSGeometry* a_geometry)
		{
			auto& runtime = a_geometry->GetGeometryRuntimeData();
			return runtime.shaderProperty ? netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.shaderProperty.get()) : nullptr;
		}

		// A material of a_feature with a_from's base members given to the shader, which copies it, and its passes rebuilt; a_from is gone after
		RE::BSLightingShaderMaterialBase* Give(RE::BSLightingShaderProperty* a_shader, RE::BSShaderMaterial::Feature a_feature, RE::BSLightingShaderMaterialBase* a_from)
		{
			auto* material = RE::BSLightingShaderMaterialBase::CreateMaterial(a_feature);
			if (!material) {
				return nullptr;
			}
			material->CopyBaseMembers(a_from);
			a_shader->SetMaterial(material, true);
			// CreateMaterial takes it from the thread's scrap heap, so it goes back there
			material->~BSLightingShaderMaterialBase();
			RE::MemoryManager::GetSingleton()->GetThreadScrapHeap()->Deallocate(material);
			a_shader->lastRenderPassState = (std::numeric_limits<std::int32_t>::max)();
			return static_cast<RE::BSLightingShaderMaterialBase*>(a_shader->material);
		}

		// A skin shape handed to a tint map: drawn with the face's material, which reads its tint by texel; the tone kept to go back to
		void MapTint(RE::BSGeometry* a_geometry)
		{
			using Feature = RE::BSShaderMaterial::Feature;
			auto* shader = ShaderOf(a_geometry);
			auto* material = shader ? static_cast<RE::BSLightingShaderMaterialBase*>(shader->material) : nullptr;
			if (!material || material->GetFeature() != Feature::kFaceGenRGBTint) {
				return;
			}
			auto detail = Load(std::string(kBlankDetail));
			if (!detail) {
				logger::error("skin: '{}' would not load, so no tint map is worn", kBlankDetail);
				return;
			}
			const auto tone = static_cast<RE::BSLightingShaderMaterialFacegenTint*>(material)->tintColor;
			const auto subsurface = material->rimSoftLightingTexture;
			auto* face = static_cast<RE::BSLightingShaderMaterialFacegen*>(Give(shader, Feature::kFaceGen, material));
			if (!face) {
				logger::error("skin: no face material could be made for '{}'", a_geometry->name.c_str());
				return;
			}
			face->subsurfaceTexture = subsurface;
			face->detailTexture = detail;
			// The technique follows the flags, so they say face as a head's do
			shader->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kFaceGenRGBTint, false);
			shader->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kFace, true);
			const auto byte = [](float a_value) { return static_cast<std::int32_t>(std::lround(std::clamp(a_value, 0.f, 1.f) * 255.f)); };
			a_geometry->AddExtraData(RE::NiIntegerExtraData::Create(kTintMapped, (byte(tone.red) << 16) | (byte(tone.green) << 8) | byte(tone.blue)));
		}

		// The skin's own material back, with the tone it had
		void UnmapTint(RE::BSGeometry* a_geometry)
		{
			using Feature = RE::BSShaderMaterial::Feature;
			const auto tone = Skin::TintMappedTone(a_geometry);
			auto* shader = ShaderOf(a_geometry);
			auto* material = shader ? static_cast<RE::BSLightingShaderMaterialBase*>(shader->material) : nullptr;
			if (!tone || !material || material->GetFeature() != Feature::kFaceGen) {
				return;
			}
			const auto subsurface = static_cast<RE::BSLightingShaderMaterialFacegen*>(material)->subsurfaceTexture;
			if (auto* skin = static_cast<RE::BSLightingShaderMaterialFacegenTint*>(Give(shader, Feature::kFaceGenRGBTint, material))) {
				skin->tintColor = *tone;
				skin->rimSoftLightingTexture = subsurface;
				shader->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kFace, false);
				shader->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kFaceGenRGBTint, true);
			} else {
				logger::error("skin: no skin material could be made for '{}' to take back its tint map", a_geometry->name.c_str());
			}
			a_geometry->RemoveExtraData(kTintMapped);
		}

		// A set as a row wears it, with the parts and maps the row takes
		struct Worn
		{
			const Skins::Set* set;
			SkinLayer layer;

			[[nodiscard]] bool States(Scan::SkinPart a_part, std::size_t a_map) const
			{
				const auto& [bEnabled, path] = set->GetTextures(a_part).maps[a_map];
				return bEnabled && !path.empty() && layer.Takes(static_cast<std::size_t>(a_part), a_map);
			}
		};

		// A "provider:<name>" map asked of that plugin, for the part in the actor's layout
		RE::NiPointer<RE::NiSourceTexture> Provide(SkinData& a_data, std::string_view a_provider, RE::Actor* a_actor, Scan::SkinPart a_part, Skins::Map a_map, RE::NiSourceTexture* a_under, std::uint64_t a_underVersion)
		{
			auto* base = a_actor->GetActorBase();
			const bool bFemale = base && base->GetSex() == RE::SEX::kFemale;
			const bool bHead = a_part == Scan::SkinPart::kHead || a_part == Scan::SkinPart::kMouth;
			const auto uv = a_part == Scan::SkinPart::kTail ? BodyTypes::UvOf(Scan::SkinPart::kTail, BodyTypes::TailPathOf(a_actor), bFemale) :
			                                                  BodyTypes::UvOf(bHead ? Scan::SkinPart::kHead : Scan::SkinPart::kBody, bHead ? BodyTypes::HeadPathOf(a_actor) : BodyTypes::BodyPathOf(a_actor), bFemale);
			a_data.providers.emplace_back(a_provider, Resources::TextureGeneration(a_provider, a_actor->GetFormID()));
			std::string error;
			auto texture = Resources::ProvidedTexture(a_provider, a_actor, Scan::SkinPartName(a_part), uv, nullptr, a_under, a_underVersion, error);
			if (texture) {
				a_data.given.push_back({ std::string(a_provider), std::format("{} {}", Scan::SkinPartName(a_part), Skins::MapName(a_map)), a_part, std::string(uv), texture });
			}
			if (!texture) {
				a_data.bWaiting = true;
				if (error != a_data.lastWait) {
					a_data.lastWait = error;
					logger::info("skin: {:08X} {} {}: {}; asked again each frame", a_actor->GetFormID(), Scan::SkinPartName(a_part), Skins::MapName(a_map), error);
				}
			}
			return texture;
		}

		// The part's map from the first a_count sets, the highest stating one, a provider handed what the sets below it give; the part's own where none states one
		RE::NiPointer<RE::NiSourceTexture> Resolve(SkinData& a_data, const std::vector<Worn>& a_sets, std::size_t a_count, RE::Actor* a_actor, Scan::SkinPart a_part, std::size_t a_map, std::uint64_t& a_outVersion)
		{
			a_outVersion = 0;
			for (std::size_t i = a_count; i-- > 0;) {
				if (!a_sets[i].States(a_part, a_map)) {
					continue;
				}
				const auto& path = a_sets[i].set->GetTextures(a_part).maps[a_map].path;
				if (const auto provider = Resources::ProviderOf(path); !provider.empty()) {
					// The version below folded with this provider's count, so a change anywhere down the stack moves it
					std::uint64_t underVersion = 0;
					const auto under = Resolve(a_data, a_sets, i, a_actor, a_part, a_map, underVersion);
					a_outVersion = underVersion * 1000003 + Resources::TextureGeneration(provider, a_actor->GetFormID()) + 1;
					return Provide(a_data, provider, a_actor, a_part, static_cast<Skins::Map>(a_map), under.get(), underVersion);
				}
				auto loaded = Load(path);
				if (!loaded) {
					logger::warn("skin: {:08X} '{}': {} {} '{}' would not load; the slot is left as it is", a_actor->GetFormID(), a_sets[i].set->GetName(), Scan::SkinPartName(a_part), Skins::MapName(static_cast<Skins::Map>(a_map)), path);
				}
				return loaded;
			}
			const auto own = std::ranges::find_if(a_data.targets, [&](const auto& a_target) { return a_target.part == a_part && a_target.own[a_map]; });
			return own != a_data.targets.end() ? own->own[a_map] : nullptr;
		}

		// The sets' stated maps loaded and put on every target of the part, a later set's over an earlier's; a map none
		// states gets the original back
		void Wear(SkinData& a_data, const std::vector<Worn>& a_sets, RE::Actor* a_actor)
		{
			a_data.providers.clear();
			a_data.given.clear();
			a_data.bWaiting = false;
			std::array<std::array<RE::NiPointer<RE::NiSourceTexture>, kMaps>, static_cast<std::size_t>(Scan::SkinPart::kTotal)> loaded;
			for (std::uint8_t p = 0; p < static_cast<std::uint8_t>(Scan::SkinPart::kTotal); ++p) {
				// A part the actor has no shape of is not asked for
				if (std::ranges::none_of(a_data.targets, [&](const auto& a_target) { return static_cast<std::uint8_t>(a_target.part) == p; })) {
					continue;
				}
				for (std::size_t m = 0; m < kMaps; ++m) {
					// The part's own is only the slot's original; a map no set states is left to it
					const bool bStated = std::ranges::any_of(a_sets, [&](const Worn& a_set) { return a_set.States(static_cast<Scan::SkinPart>(p), m); });
					if (bStated) {
						std::uint64_t version = 0;
						loaded[p][m] = Resolve(a_data, a_sets, a_sets.size(), a_actor, static_cast<Scan::SkinPart>(p), m, version);
					}
				}
			}
			for (auto& target : a_data.targets) {
				// A skin shape given a tint map takes the face's material, which has the slot; given none, its own back
				if (!target.bFace) {
					if (loaded[static_cast<std::size_t>(target.part)][static_cast<std::size_t>(Skins::Map::kTint)]) {
						MapTint(target.geometry.get());
					} else {
						UnmapTint(target.geometry.get());
					}
				}
				auto* material = MaterialOf(target.geometry.get());
				if (!material) {
					continue;
				}
				for (std::size_t m = 0; m < kMaps; ++m) {
					auto* slot = SlotOf(material, static_cast<Skins::Map>(m));
					if (!slot) {
						continue;
					}
					const auto previous = std::exchange(target.ours[m], loaded[static_cast<std::size_t>(target.part)][m]);
					// The original back only over ours: a slot the engine filled since, as the player's FaceGen tint, is left to it
					if (target.ours[m]) {
						*slot = target.ours[m];
					} else if (previous && slot->get() == previous.get()) {
						*slot = target.own[m];
					}
				}
			}
		}

		// A normal Mu Dynamic NormalMap baked from ours is ours: it is named after its source, and putting the raw
		// one back would only have it bake again
		bool DerivedFromOurs(const RE::NiPointer<RE::NiSourceTexture>& a_found, const RE::NiPointer<RE::NiSourceTexture>& a_ours)
		{
			if (!a_found || !a_ours || !a_found->name.c_str() || !a_ours->name.c_str()) {
				return false;
			}
			const auto lower = [](std::string a_text) {
				for (auto& c : a_text) {
					c = c == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
				}
				return a_text;
			};
			const auto found = lower(a_found->name.c_str());
			const auto ours = lower(a_ours->name.c_str());
			return !ours.empty() && found != ours && found.find(ours) != std::string::npos;
		}

		// Ours put on again where the material no longer has them: the FaceGen refresh puts the face's own back between frames
		void Reassert(SkinData& a_data)
		{
			for (auto& target : a_data.targets) {
				auto* material = MaterialOf(target.geometry.get());
				if (!material) {
					continue;
				}
				for (std::size_t m = 0; m < kMaps; ++m) {
					auto* slot = target.ours[m] ? SlotOf(material, static_cast<Skins::Map>(m)) : nullptr;
					if (slot && slot->get() != target.ours[m].get() && !DerivedFromOurs(*slot, target.ours[m])) {
						*slot = target.ours[m];
					}
				}
			}
		}

		// The meshes' own maps back where ours were, by the pointers held; the set's paths are never written, since
		// the engine would stream ours into a rebuilt material and draw the unloaded original purple
		void Restore(SkinData& a_data, const RE::NiAVObject* a_root)
		{
			for (auto& target : a_data.targets) {
				auto* material = Under(target.geometry.get(), a_root) ? MaterialOf(target.geometry.get()) : nullptr;
				for (std::size_t m = 0; m < kMaps; ++m) {
					if (auto* slot = material && target.ours[m] ? SlotOf(material, static_cast<Skins::Map>(m)) : nullptr) {
						*slot = target.own[m];
					}
					target.ours[m].reset();
				}
				if (material && !target.bFace) {
					UnmapTint(target.geometry.get());
				}
			}
		}
	}

	namespace
	{
		// The providers the worn set draws from told who started or stopped wearing them, and updated for an actor wearing them
		void TellProviders(SkinData& a_data, RE::Actor* a_actor)
		{
			std::vector<std::string> using_;
			if (a_actor) {
				for (const auto& [provider, generation] : a_data.providers) {
					if (!std::ranges::contains(using_, provider)) {
						using_.push_back(provider);
					}
				}
			}
			const auto id = a_actor ? a_actor->GetFormID() : a_data.toldActor;
			for (const auto& provider : a_data.told) {
				if (!std::ranges::contains(using_, provider) || id != a_data.toldActor) {
					Resources::ProviderUsing(provider, a_data.toldActor, false);
				}
			}
			const auto now = std::chrono::steady_clock::now();
			for (const auto& provider : using_) {
				const bool bNew = !std::ranges::contains(a_data.told, provider) || id != a_data.toldActor;
				if (bNew) {
					Resources::ProviderUsing(provider, id, true);
				}
				Resources::ProviderUpdate(provider, a_actor, bNew ? 0.f : std::chrono::duration<float>(now - a_data.lastUpdate).count());
			}
			a_data.told = std::move(using_);
			a_data.toldActor = id;
			a_data.lastUpdate = now;
		}

		// The 3D rebuilt after the frame's update, as on an equip: the maps worn put on the new shapes before they are drawn
		void Late(ActorState::State& a_state)
		{
			ActorState::RefreshParts(a_state);
			const auto refr = a_state.handle.get();
			auto* actor = refr ? refr->As<RE::Actor>() : nullptr;
			auto* root = actor ? actor->Get3D(false) : nullptr;
			const auto parts = a_state.parts.With([](const auto& a_parts) { return a_parts; });
			if (!root || !parts || !parts->bLoaded || a_state.bRetired.load()) {
				return;
			}
			a_state.skin.With([&](SkinData& a_data) {
				if (!a_data.bWritten || a_data.boundGeneration == parts->generation) {
					return;
				}
				// No provider asked off the main thread: each part keeps what it wore, and the next update wears the set again in full
				std::array<std::array<RE::NiPointer<RE::NiSourceTexture>, kMaps>, static_cast<std::size_t>(Scan::SkinPart::kTotal)> worn;
				for (const auto& target : a_data.targets) {
					for (std::size_t m = 0; m < kMaps; ++m) {
						if (auto& held = worn[static_cast<std::size_t>(target.part)][m]; !held) {
							held = target.ours[m];
						}
					}
				}
				Restore(a_data, root);
				Bind(a_data, actor);
				a_data.boundGeneration = parts->generation;
				a_data.applied.clear();
				for (auto& target : a_data.targets) {
					// A part that wore a tint map takes the face's material first, which has the slot
					if (!target.bFace && worn[static_cast<std::size_t>(target.part)][static_cast<std::size_t>(Skins::Map::kTint)]) {
						MapTint(target.geometry.get());
					}
					auto* material = MaterialOf(target.geometry.get());
					for (std::size_t m = 0; material && m < kMaps; ++m) {
						auto* slot = SlotOf(material, static_cast<Skins::Map>(m));
						if (const auto& held = worn[static_cast<std::size_t>(target.part)][m]; slot && held) {
							target.ours[m] = held;
							*slot = held;
						}
					}
				}
			});
		}
	}

	std::vector<Overlay::Provided> Skin::ProvidedTextures(ActorState::State& a_state)
	{
		std::vector<Overlay::Provided> out;
		a_state.skin.With([&](SkinData& a_data) {
			for (const auto& given : a_data.given) {
				if (!std::ranges::any_of(out, [&](const Overlay::Provided& a_seen) { return a_seen.texture == given.texture; })) {
					out.push_back({ given.provider, std::format("{} (skin set)", given.label), given.texture, given.part, given.uv });
				}
			}
		});
		return out;
	}

	std::optional<RE::NiColor> Skin::TintMappedTone(const RE::NiAVObject* a_geometry)
	{
		const auto* marker = a_geometry ? a_geometry->GetExtraData<RE::NiIntegerExtraData>(kTintMapped) : nullptr;
		if (!marker) {
			return std::nullopt;
		}
		const auto channel = [&](int a_shift) { return static_cast<float>((marker->value >> a_shift) & 0xFF) / 255.f; };
		return RE::NiColor{ channel(16), channel(8), channel(0) };
	}

	void Skin::Apply(Pass a_pass, ActorState::State& a_state)
	{
		if (a_pass == Pass::kFadeNode) {
			Late(a_state);
			return;
		}
		const auto refr = a_state.handle.get();
		auto* actor = refr ? refr->As<RE::Actor>() : nullptr;
		auto* root = actor ? actor->Get3D(false) : nullptr;
		const auto parts = a_state.parts.With([](const auto& a_parts) { return a_parts; });
		const auto sampled = a_state.sampled.With([](const auto& a_sampled) { return a_sampled; });
		const bool bRetired = a_state.bRetired.load();

		a_state.skin.With([&](SkinData& a_data) {
			const auto& picks = sampled ? sampled->texts[static_cast<std::size_t>(Kind::kSkin)] : std::vector<TextSample>{};
			const auto pick = picks.empty() ? std::string{} : picks.front().value;
			const bool bLetGo = bRetired || !root || !parts || !parts->bLoaded || pick.empty();

			if (bLetGo) {
				if (a_data.bWritten) {
					Restore(a_data, root);
				}
				TellProviders(a_data, nullptr);
				a_data = {};
				return;
			}
			// Told at the end of the frame, whatever it did
			struct Tell
			{
				SkinData& data;
				RE::Actor* actor;
				~Tell() { TellProviders(data, actor); }
			} tell{ a_data, actor };

			// A rebuilt 3D: what was worn is put back on the shapes that remain, and the new ones are found
			const bool bRebind = a_data.boundGeneration != parts->generation;
			if (bRebind) {
				if (a_data.bWritten) {
					Restore(a_data, root);
				}
				Bind(a_data, actor);
				a_data.boundGeneration = parts->generation;
				a_data.applied.clear();
			}

			// A set edited since: worn again
			if (const auto edits = Skins::Edits(); edits != a_data.edits) {
				a_data.edits = edits;
				a_data.applied.clear();
			}

			// A provider still making its texture, or whose texture changed: the set is worn again
			if (a_data.bWaiting || std::ranges::any_of(a_data.providers, [&](const auto& a_provider) { return Resources::TextureGeneration(a_provider.first, actor->GetFormID()) != a_provider.second; })) {
				a_data.applied.clear();
			}

			if (a_data.applied != pick) {
				// Each set by its name, the first mod's that defines it, merged lowest first
				const auto sets = Skins::ListSets();
				std::vector<Worn> worn;
				std::string said;
				for (auto& layer : SkinLayersOf(pick)) {
					const auto set = std::ranges::find_if(sets, [&](const Skins::Listed& a_listed) { return a_listed.set->GetName() == layer.name; });
					if (set == sets.end()) {
						logger::warn("skin: {:08X} asks for '{}', which no mod defines", actor->GetFormID(), layer.name);
						continue;
					}
					said += std::format("{}'{}' from {}{}", said.empty() ? "" : " + ", layer.name, set->mod, layer.filter == kSkinFilterAll ? "" : std::format(" (filter {:08X})", layer.filter));
					worn.push_back({ set->set, std::move(layer) });
				}
				if (a_data.bWritten) {
					Restore(a_data, root);
					a_data.bWritten = false;
				}
				a_data.applied = pick;
				if (worn.empty()) {
					a_data.providers.clear();
					a_data.given.clear();
					return;
				}
				Wear(a_data, worn, actor);
				a_data.bWritten = true;
				if (!a_data.bWaiting) {
					logger::info("skin: {:08X} wears {}", actor->GetFormID(), said);
				}
				return;
			}

			Reassert(a_data);
		});
	}
}
