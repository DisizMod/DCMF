#include "Material.h"

#include "ActorState.h"
#include "Entries.h"
#include "HeadPart.h"
#include "Originals.h"
#include "Skin.h"

namespace Apply
{
	namespace
	{
		RE::BSLightingShaderProperty* ShaderOf(RE::BSGeometry* a_geometry)
		{
			auto& runtime = a_geometry->GetGeometryRuntimeData();
			return runtime.shaderProperty ? netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.shaderProperty.get()) : nullptr;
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

		// Every tintable, glowing or skinned shape under the actor, sorted by the head part it hangs under
		void Bind(MaterialData& a_data, RE::Actor* a_actor, RE::NiAVObject* a_root, RE::BSFaceGenNiNode* a_face)
		{
			a_data.targets.clear();
			auto* base = a_actor->GetActorBase();
			if (!base) {
				return;
			}

			using Type = RE::BGSHeadPart::HeadPartType;
			struct Owner
			{
				MaterialTarget::Kind kind;
				std::uint32_t slot;
				std::vector<RE::NiAVObject*> objects;
			};
			std::vector<std::tuple<Type, MaterialTarget::Kind, std::uint32_t>> tinted{ { Type::kHair, MaterialTarget::Kind::kHair, 0 }, { Type::kEyebrows, MaterialTarget::Kind::kBrows, 0 }, { Type::kFacialHair, MaterialTarget::Kind::kBeard, 0 } };
			// A type no slot names, tinted by its own row, "headpart_<type>.tint"
			std::vector<std::pair<std::uint32_t, std::string>> rows;
			Entries::GetSingleton().ForEach(Kind::kMaterial, [&](ChannelId a_id, const Entry& a_entry) {
				if (a_entry.name.starts_with("headpart_") && a_entry.name.ends_with(".tint")) {
					rows.emplace_back(a_id.GetIndex(), a_entry.name.substr(0, a_entry.name.size() - 5));
				}
			});
			for (const auto& [slot, name] : rows) {
				const auto headPart = Entries::GetSingleton().Find(Kind::kHeadPart, name);
				if (const auto type = headPart.IsValid() ? HeadPart::TypeOf(headPart.GetIndex()) : std::nullopt) {
					tinted.emplace_back(*type, MaterialTarget::Kind::kPart, slot);
				}
			}
			// No face yet while a load builds the actor: its parts have nothing to hang under
			std::vector<Owner> owners;
			for (const auto& [type, kind, slot] : a_face ? tinted : decltype(tinted){}) {
				auto* part = base->GetCurrentHeadPartByType(type);
				if (!part) {
					continue;
				}
				Owner owner{ kind, slot, {} };
				const auto add = [&](const RE::BGSHeadPart* a_part) {
					if (auto* object = a_part ? a_face->GetObjectByName(a_part->formEditorID) : nullptr) {
						owner.objects.push_back(object);
					}
				};
				add(part);
				for (const auto* extra : part->extraParts) {
					add(extra);
				}
				if (!owner.objects.empty()) {
					owners.push_back(std::move(owner));
				}
			}

			RE::BSVisit::TraverseScenegraphGeometries(a_root, [&](RE::BSGeometry* a_geometry) {
				auto* shader = ShaderOf(a_geometry);
				auto* material = shader ? shader->material : nullptr;
				if (!material) {
					return RE::BSVisit::BSVisitControl::kContinue;
				}

				using Feature = RE::BSShaderMaterial::Feature;
				MaterialTarget target;
				target.geometry = RE::NiPointer(a_geometry);
				auto* lighting = static_cast<RE::BSLightingShaderMaterialBase*>(material);
				target.specularPower = lighting->specularPower;
				target.specularColorScale = lighting->specularColorScale;
				target.subSurfaceLightRolloff = lighting->subSurfaceLightRolloff;
				target.rimLightPower = lighting->rimLightPower;
				target.bSpecular = shader->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kSpecular);
				target.bRim = shader->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kRimLighting);
				switch (material->GetFeature()) {
				case Feature::kFaceGenRGBTint:
					target.kind = MaterialTarget::Kind::kSkin;
					target.tint = static_cast<RE::BSLightingShaderMaterialFacegenTint*>(material)->tintColor;
					break;
				case Feature::kFaceGen:
					// A skin shape a tint map drew with the face's material is still skin, its tone the one it had
					if (const auto tone = Skin::TintMappedTone(a_geometry)) {
						target.kind = MaterialTarget::Kind::kSkin;
						target.tint = *tone;
						break;
					}
					target.kind = MaterialTarget::Kind::kFace;
					break;
				case Feature::kHairTint:
					// Hair, brows, beard and any part made to take the hair colour use the hair tint material; the part above says which
					if (!Under(a_geometry, a_face)) {
						return RE::BSVisit::BSVisitControl::kContinue;
					}
					for (const auto& owner : owners) {
						if (std::ranges::any_of(owner.objects, [&](const RE::NiAVObject* a_object) { return Under(a_geometry, a_object); })) {
							target.kind = owner.kind;
							target.slot = owner.slot;
							break;
						}
					}
					if (target.kind == MaterialTarget::Kind::kNone) {
						return RE::BSVisit::BSVisitControl::kContinue;
					}
					target.tint = static_cast<RE::BSLightingShaderMaterialHairTint*>(material)->tintColor;
					break;
				case Feature::kEye:
					if (!Under(a_geometry, a_face)) {
						return RE::BSVisit::BSVisitControl::kContinue;
					}
					target.kind = MaterialTarget::Kind::kEyes;
					if (shader->emissiveColor) {
						target.emissive = *shader->emissiveColor;
					}
					target.emissiveMult = shader->emissiveMult;
					break;
				default:
					return RE::BSVisit::BSVisitControl::kContinue;
				}
				a_data.targets.push_back(std::move(target));
				return RE::BSVisit::BSVisitControl::kContinue;
			});
		}

		// The colour or number held for a slot, or nothing
		const ColourSample* ColourFor(const std::vector<ColourSample>& a_samples, Material::Slot a_slot)
		{
			const auto it = std::ranges::find(a_samples, static_cast<std::uint32_t>(a_slot), &ColourSample::index);
			return it != a_samples.end() ? &*it : nullptr;
		}

		const NumberSample* NumberFor(const std::vector<NumberSample>& a_samples, Material::Slot a_slot)
		{
			const auto it = std::ranges::find(a_samples, static_cast<std::uint32_t>(a_slot), &NumberSample::index);
			return it != a_samples.end() ? &*it : nullptr;
		}

		// The player's skin tone layer, the one the game paints the face's skin from
		RE::TintMask* SkinToneMask()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!player) {
				return nullptr;
			}
			// The overlay list in its place when the game keeps one, as SKSE reads it
			// VR keeps the player's data at its own offsets
			RE::BSTArray<RE::TintMask*>* list = nullptr;
			if (REL::Module::IsVR()) {
				auto* vr = player->GetVRPlayerRuntimeData();
				if (!vr) {
					return nullptr;
				}
				list = vr->overlayTintMasks ? vr->overlayTintMasks : &vr->tintMasks;
			} else {
				auto& data = player->GetPlayerRuntimeData();
				list = data.overlayTintMasks ? data.overlayTintMasks : &data.tintMasks;
			}
			// Marked as the skin tone
			for (auto* mask : *list) {
				if (mask && mask->type == RE::TintMask::Type::kSkinTone) {
					return mask;
				}
			}
			// A race that marks none, UBE's: the race's own skin tone mask, by its texture, else the mask whose file says so
			auto* base = player->GetActorBase();
			auto* race = player->GetRace();
			auto* faceData = race && base ? race->faceRelatedData[base->GetSex() == RE::SEX::kFemale ? 1 : 0] : nullptr;
			const auto pathOf = [](const RE::TintMask* a_mask) { return a_mask && a_mask->texture && a_mask->texture->textureName.c_str() ? std::string_view(a_mask->texture->textureName.c_str()) : std::string_view{}; };
			if (faceData && faceData->tintMasks) {
				for (const auto* asset : *faceData->tintMasks) {
					if (!asset || asset->texture.skinTone != RE::TESRace::FaceRelatedData::TintAsset::TintLayer::SkinTone::kSkinTone) {
						continue;
					}
					const std::string_view wanted = asset->texture.file.textureName.c_str() ? asset->texture.file.textureName.c_str() : "";
					for (auto* mask : *list) {
						if (mask && (mask->texture == &asset->texture.file || (!wanted.empty() && pathOf(mask) == wanted))) {
							return mask;
						}
					}
				}
			}
			for (auto* mask : *list) {
				if (const auto path = pathOf(mask); !path.empty()) {
					std::string lower(path);
					std::ranges::transform(lower, lower.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
					if (lower.find("skintone") != std::string::npos) {
						return mask;
					}
				}
			}
			static bool bSaid = false;
			if (!bSaid) {
				bSaid = true;
				logger::warn("material: the player has no skin tone layer among {} tint layer(s); the skin tone is left as it is", list->size());
			}
			return nullptr;
		}

		bool SameColour(const RE::Color& a_left, const RE::Color& a_right)
		{
			return a_left.red == a_right.red && a_left.green == a_right.green && a_left.blue == a_right.blue;
		}

		// The game paints the face's tint again from its layers, and the body takes the tone, as RaceMenu has it done: the
		// player's 3D queued for an update, or on a mount, where that would throw her off, SKSE's tint call. True when the 3D
		// was rebuilt, so nothing read of it before is still there
		bool RepaintPlayerTint()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (player && !player->IsOnMount()) {
				player->DoReset3D(false);
				return true;
			}
			auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
			RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> callback;
			if (!vm || !vm->DispatchStaticCall("Game", "UpdateTintMaskColors", RE::MakeFunctionArguments(), callback)) {
				static bool bSaid = false;
				if (!bSaid) {
					bSaid = true;
					logger::error("material: Game.UpdateTintMaskColors could not be called; is SKSE's Game script installed?");
				}
			}
			return false;
		}

		// The player's skin tone: ours on the tone layer while held, its own back once not, where nothing else changed it; true
		// when the layer changed and the tint is to be painted again
		bool SkinTone(MaterialData& a_data, const ColourSample* a_held, std::optional<RE::Color>& a_outSkinBack)
		{
			auto* mask = SkinToneMask();
			if (!mask) {
				return false;
			}
			// The save's kept tone, once per load, where the layer still has ours; what was held before is the old game's
			if (const auto generation = Originals::Generation(); generation != a_data.keptGeneration) {
				a_data.keptGeneration = generation;
				a_data.ownSkinTone.reset();
				a_data.appliedSkinTone.reset();
				a_data.ownBodyTint.reset();
				if (const auto kept = Originals::Get().skinTone; kept && SameColour(mask->color, kept->applied)) {
					a_data.ownSkinTone = kept->original;
					a_data.appliedSkinTone = kept->applied;
					a_data.ownBodyTint = kept->bodyOriginal;
					// What the save holds of the record's body colour is what the game made of our tone
					if (auto* base = RE::PlayerCharacter::GetSingleton()->GetActorBase()) {
						a_data.appliedBodyTint = base->bodyTintColor;
					}
				} else if (kept) {
					// The layer came back her own but the record's body colour ours: the body alone put back, the skin with it
					if (auto* base = RE::PlayerCharacter::GetSingleton()->GetActorBase(); base && SameColour(base->bodyTintColor, kept->applied)) {
						base->bodyTintColor = kept->bodyOriginal;
						a_outSkinBack = kept->bodyOriginal;
						return true;
					}
				}
			}
			if (a_held) {
				const auto byte = [](float a_value) { return static_cast<std::uint8_t>(std::clamp(std::lround(a_value * 255.f), 0l, 255l)); };
				const RE::Color wanted(byte(a_held->red), byte(a_held->green), byte(a_held->blue), mask->color.alpha);
				if (!a_data.ownSkinTone) {
					a_data.ownSkinTone = mask->color;
				}
				// The record's body colour too, so the body the rebuild makes already has it: worked out from the tone by the
				// game, as RaceMenu has it done
				auto* base = RE::PlayerCharacter::GetSingleton()->GetActorBase();
				if (base && !a_data.ownBodyTint) {
					a_data.ownBodyTint = base->bodyTintColor;
				}
				if (base && (!a_data.appliedSkinTone || !SameColour(*a_data.appliedSkinTone, wanted))) {
					RE::TintMask tone = *mask;
					tone.color = wanted;
					tone.type = RE::TintMask::Type::kSkinTone;
					RE::NiColorA result;
					base->SetSkinFromTint(&result, &tone, true);
					a_data.appliedBodyTint = base->bodyTintColor;
				}
				const bool bLayerChanges = !SameColour(mask->color, wanted);
				a_data.appliedSkinTone = wanted;
				if (bLayerChanges) {
					mask->color = wanted;
					return true;
				}
				return false;
			}
			bool bChanged = false;
			if (a_data.appliedSkinTone && a_data.ownSkinTone && SameColour(mask->color, *a_data.appliedSkinTone)) {
				mask->color = *a_data.ownSkinTone;
				bChanged = true;
				auto* base = RE::PlayerCharacter::GetSingleton()->GetActorBase();
				if (base && a_data.ownBodyTint && a_data.appliedBodyTint && SameColour(base->bodyTintColor, *a_data.appliedBodyTint)) {
					base->bodyTintColor = *a_data.ownBodyTint;
					a_outSkinBack = *a_data.ownBodyTint;
				}
			}
			a_data.ownSkinTone.reset();
			a_data.appliedSkinTone.reset();
			a_data.ownBodyTint.reset();
			a_data.appliedBodyTint.reset();
			return bChanged;
		}

		// Writes what is held onto one target, or its original back
		void Write(MaterialTarget& a_target, const std::vector<ColourSample>& a_colours, const std::vector<NumberSample>& a_numbers, bool a_bLetGo, const ColourSample* a_skinTone = nullptr)
		{
			auto* shader = ShaderOf(a_target.geometry.get());
			auto* material = shader ? shader->material : nullptr;
			if (!material) {
				return;
			}

			const auto tintSlot = a_target.kind == MaterialTarget::Kind::kHair ? Material::Slot::kHairTint :
			                      a_target.kind == MaterialTarget::Kind::kBrows ? Material::Slot::kBrowsTint :
			                                                                      Material::Slot::kBeardTint;

			switch (a_target.kind) {
			case MaterialTarget::Kind::kHair:
			case MaterialTarget::Kind::kBrows:
			case MaterialTarget::Kind::kBeard:
				if (material->GetFeature() == RE::BSShaderMaterial::Feature::kHairTint) {
					const auto* colour = a_bLetGo ? nullptr : ColourFor(a_colours, tintSlot);
					static_cast<RE::BSLightingShaderMaterialHairTint*>(material)->tintColor = colour ? RE::NiColor(colour->red, colour->green, colour->blue) : a_target.tint;
				}
				break;
			case MaterialTarget::Kind::kPart:
				if (material->GetFeature() == RE::BSShaderMaterial::Feature::kHairTint) {
					const auto* colour = a_bLetGo ? nullptr : ColourFor(a_colours, static_cast<Material::Slot>(a_target.slot));
					static_cast<RE::BSLightingShaderMaterialHairTint*>(material)->tintColor = colour ? RE::NiColor(colour->red, colour->green, colour->blue) : a_target.tint;
				}
				break;
			case MaterialTarget::Kind::kEyes: {
				const auto* glow = a_bLetGo ? nullptr : ColourFor(a_colours, Material::Slot::kEyesGlow);
				const auto* mult = a_bLetGo ? nullptr : NumberFor(a_numbers, Material::Slot::kEyesGlowMult);
				if (shader->emissiveColor) {
					*shader->emissiveColor = glow ? RE::NiColor(glow->red, glow->green, glow->blue) : a_target.emissive;
				}
				shader->emissiveMult = mult ? mult->value : a_target.emissiveMult;
				break;
			}
			case MaterialTarget::Kind::kSkin:
			case MaterialTarget::Kind::kFace: {
				const auto* gloss = a_bLetGo ? nullptr : NumberFor(a_numbers, Material::Slot::kGlossiness);
				const auto* specular = a_bLetGo ? nullptr : NumberFor(a_numbers, Material::Slot::kSpecular);
				const auto* soft = a_bLetGo ? nullptr : NumberFor(a_numbers, Material::Slot::kSoftLighting);
				const auto* rim = a_bLetGo ? nullptr : NumberFor(a_numbers, Material::Slot::kRimLighting);
				auto* lighting = static_cast<RE::BSLightingShaderMaterialBase*>(material);
				lighting->specularPower = gloss ? gloss->value : a_target.specularPower;
				lighting->specularColorScale = specular ? specular->value : a_target.specularColorScale;
				lighting->subSurfaceLightRolloff = soft ? soft->value : a_target.subSurfaceLightRolloff;
				lighting->rimLightPower = rim ? rim->value : a_target.rimLightPower;
				// The gloss only shows with the specular flag on; a skin shipped without it gets it while driven
				shader->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kSpecular, (gloss || specular) ? true : a_target.bSpecular);
				// The rim the same: a skin shipped without it gets it while driven
				shader->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kRimLighting, rim ? true : a_target.bRim);
				// The skin's colour with the face's tone: the body's, hands' and feet's tint, the player's own back without one
				if (a_target.kind == MaterialTarget::Kind::kSkin && material->GetFeature() == RE::BSShaderMaterial::Feature::kFaceGenRGBTint) {
					const auto* tone = a_bLetGo ? nullptr : a_skinTone;
					static_cast<RE::BSLightingShaderMaterialFacegenTint*>(material)->tintColor = tone ? RE::NiColor(tone->red, tone->green, tone->blue) : a_target.tint;
				}
				break;
			}
			default:
				break;
			}
		}
	}

	std::optional<RE::NiColor> Material::OwnColour(RE::Actor* a_actor, Slot a_slot)
	{
		if (!a_actor) {
			return std::nullopt;
		}
		// What was there before we wrote, or, nothing written, what is there now
		MaterialData data;
		if (const auto state = ActorState::Get(a_actor->GetHandle())) {
			state->material.With([&](const MaterialData& a_data) {
				if (a_data.bWritten) {
					data.targets = a_data.targets;
				}
			});
		}
		if (data.targets.empty()) {
			auto* root = a_actor->Get3D(false);
			if (!root) {
				return std::nullopt;
			}
			Bind(data, a_actor, root, a_actor->GetFaceNodeSkinned());
		}
		// The skin tone the player's own: what was under ours, or the layer as it is
		if (a_slot == Slot::kSkinTone) {
			if (!a_actor->IsPlayerRef()) {
				return std::nullopt;
			}
			std::optional<RE::Color> own;
			if (const auto state = ActorState::Get(a_actor->GetHandle())) {
				state->material.With([&](const MaterialData& a_data) { own = a_data.ownSkinTone; });
			}
			if (!own) {
				if (const auto* mask = SkinToneMask()) {
					own = mask->color;
				}
			}
			return own ? std::optional(RE::NiColor{ own->red / 255.f, own->green / 255.f, own->blue / 255.f }) : std::nullopt;
		}
		const auto kind = a_slot == Slot::kHairTint ? MaterialTarget::Kind::kHair :
		                  a_slot == Slot::kBrowsTint ? MaterialTarget::Kind::kBrows :
		                  a_slot == Slot::kBeardTint ? MaterialTarget::Kind::kBeard :
		                  a_slot == Slot::kEyesGlow  ? MaterialTarget::Kind::kEyes :
		                  a_slot >= Slot::kTotal     ? MaterialTarget::Kind::kPart :
		                                               MaterialTarget::Kind::kNone;
		for (const auto& target : data.targets) {
			if (target.kind == kind && (kind != MaterialTarget::Kind::kPart || target.slot == static_cast<std::uint32_t>(a_slot))) {
				return kind == MaterialTarget::Kind::kEyes ? target.emissive : target.tint;
			}
		}
		return std::nullopt;
	}

	void Material::Apply(Pass a_pass, ActorState::State& a_state)
	{
		// After animation, only when the 3D changed since the frame began: the rebuilt shapes written before they are drawn;
		// the body morph pass may have read the parts already this frame
		const bool bLate = a_pass == Pass::kFadeNode;
		if (bLate) {
			ActorState::RefreshParts(a_state);
		}
		const auto refr = a_state.handle.get();
		auto* actor = refr ? refr->As<RE::Actor>() : nullptr;
		auto* face = actor ? actor->GetFaceNodeSkinned() : nullptr;
		auto* root = actor ? actor->Get3D(false) : nullptr;
		const auto parts = a_state.parts.With([](const auto& a_parts) { return a_parts; });
		const auto sampled = a_state.sampled.With([](const auto& a_sampled) { return a_sampled; });
		const bool bRetired = a_state.bRetired.load();

		// The tint painted again once the material is let go: the rebuild it asks runs the late pass at once, which takes the
		// material too
		bool bRepaint = false;
		a_state.material.With([&](MaterialData& a_data) {
			const auto& colours = sampled ? sampled->colours[static_cast<std::size_t>(Kind::kMaterial)] : std::vector<ColourSample>{};
			const auto& numbers = sampled ? sampled->numbers[static_cast<std::size_t>(Kind::kMaterial)] : std::vector<NumberSample>{};
			const bool bLetGo = bRetired || !root || !parts || !parts->bLoaded || (colours.empty() && numbers.empty());
			// Late, only new shapes with something to write on them; no skin tone change there, which would rebuild again
			if (bLate && (bLetGo || a_data.boundGeneration == parts->generation)) {
				return;
			}

			// The player's skin tone apart from the shapes: a layer the game paints from, not a material
			// Her 3D to be rebuilt for it: nothing written on what is about to go, the next pass binds the new shapes. Let go, the
			// skin's materials, which the rebuild keeps, take the record's own body colour back at once: what they held when
			// bound was ours
			const auto* heldTone = bRetired ? nullptr : ColourFor(colours, Material::Slot::kSkinTone);
			std::optional<RE::Color> skinBack;
			if (!bLate && actor && actor->IsPlayerRef() && SkinTone(a_data, heldTone, skinBack)) {
				if (skinBack) {
					// Not bound yet, as on the first pass after a load: the skin found now, to be given its colour
					if (a_data.targets.empty() && root) {
						Bind(a_data, actor, root, face);
					}
					const RE::NiColor own{ skinBack->red / 255.f, skinBack->green / 255.f, skinBack->blue / 255.f };
					for (auto& target : a_data.targets) {
						auto* shader = target.kind == MaterialTarget::Kind::kSkin ? ShaderOf(target.geometry.get()) : nullptr;
						if (shader && shader->material && shader->material->GetFeature() == RE::BSShaderMaterial::Feature::kFaceGenRGBTint) {
							target.tint = own;
							static_cast<RE::BSLightingShaderMaterialFacegenTint*>(shader->material)->tintColor = own;
						}
					}
				}
				bRepaint = true;
				return;
			}

			if (bLetGo) {
				if (a_data.bWritten) {
					for (auto& target : a_data.targets) {
						if (Under(target.geometry.get(), root)) {
							Write(target, {}, {}, true);
						}
					}
				}
				// What the shapes had goes; the skin tone's hold stays with it
				const auto ownSkinTone = a_data.ownSkinTone;
				const auto appliedSkinTone = a_data.appliedSkinTone;
				const auto ownBodyTint = a_data.ownBodyTint;
				const auto appliedBodyTint = a_data.appliedBodyTint;
				const auto keptGeneration = a_data.keptGeneration;
				a_data = {};
				a_data.ownSkinTone = ownSkinTone;
				a_data.appliedSkinTone = appliedSkinTone;
				a_data.ownBodyTint = ownBodyTint;
				a_data.appliedBodyTint = appliedBodyTint;
				a_data.keptGeneration = keptGeneration;
				return;
			}

			const bool bRebind = a_data.boundGeneration != parts->generation;
			if (bRebind) {
				Bind(a_data, actor, root, face);
				a_data.boundGeneration = parts->generation;
				a_data.appliedColours.clear();
				a_data.appliedNumbers.clear();
			}

			const auto sameColours = a_data.appliedColours.size() == colours.size() &&
			                         std::equal(a_data.appliedColours.begin(), a_data.appliedColours.end(), colours.begin(), [](const ColourSample& a, const ColourSample& b) {
										 return a.index == b.index && a.red == b.red && a.green == b.green && a.blue == b.blue;
									 });
			const auto sameNumbers = a_data.appliedNumbers.size() == numbers.size() &&
			                         std::equal(a_data.appliedNumbers.begin(), a_data.appliedNumbers.end(), numbers.begin(), [](const NumberSample& a, const NumberSample& b) { return a.index == b.index && a.value == b.value; });
			if (!bRebind && sameColours && sameNumbers) {
				return;
			}

			// The skin tone on the skin's own tint too, the player's alone, as the face takes it from its layer
			const auto* skinTone = actor && actor->IsPlayerRef() ? ColourFor(colours, Material::Slot::kSkinTone) : nullptr;
			for (auto& target : a_data.targets) {
				Write(target, colours, numbers, false, skinTone);
			}
			// Late, written again by the next update too: a rebuild still setting the new shapes up puts their own colour back
			// after this pass
			if (bLate) {
				a_data.appliedColours.clear();
				a_data.appliedNumbers.clear();
			} else {
				a_data.appliedColours = colours;
				a_data.appliedNumbers = numbers;
			}
			a_data.bWritten = true;
		});
		if (bRepaint) {
			RepaintPlayerTint();
		}
	}
}
