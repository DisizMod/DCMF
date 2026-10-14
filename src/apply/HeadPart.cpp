#include "HeadPart.h"

#include "ActorState.h"
#include "Entries.h"
#include "Originals.h"
#include "Settings.h"
#include "scan/Scan.h"

#include <charconv>

namespace Apply
{
	namespace
	{
		// The table's index for a type: a slot's, or its custom row's once the scan added it
		std::optional<std::uint32_t> IndexOf(std::uint32_t a_type)
		{
			const auto& slots = HeadPart::Slots();
			for (std::uint32_t i = 0; i < slots.size(); ++i) {
				if (static_cast<std::uint32_t>(slots[i].type) == a_type) {
					return i;
				}
			}
			const auto id = Entries::GetSingleton().Find(Kind::kHeadPart, HeadPart::CustomName(a_type));
			return id.IsValid() ? std::optional(id.GetIndex()) : std::nullopt;
		}

		// The face tint FaceGen bakes for an NPC: facetint/<plugin>/<id>.dds, the id without its load order
		std::string FaceTintPath(RE::TESNPC* a_base)
		{
			auto* root = a_base->GetRootFaceNPC();
			root = root ? root : a_base;
			const auto* file = root->GetFile(0);
			return file ? std::format("textures\\actors\\character\\facegendata\\facetint\\{}\\{:08X}.dds", file->GetFilename(), root->GetLocalFormID()) : std::string{};
		}

		// An NPC's head built from its parts has no face tint, the game painting one only for the player's: its baked one
		// put back on the face, and again whenever the game puts its own there
		void PutFaceTint(RE::Actor* a_actor, HeadPartData& a_data)
		{
			auto* face = a_actor->GetFaceNodeSkinned();
			auto* base = a_actor->GetActorBase();
			if (!face || !base || a_data.bNoFaceTint) {
				return;
			}
			if (!a_data.faceTint) {
				const auto path = FaceTintPath(base);
				auto set = RE::NiPointer<RE::BSTextureSet>{ RE::BSShaderTextureSet::Create() };
				set->SetTexturePath(RE::BSTextureSet::Texture::kDiffuse, path.c_str());
				set->SetTexture(RE::BSTextureSet::Texture::kDiffuse, a_data.faceTint);
				if (!a_data.faceTint) {
					a_data.bNoFaceTint = true;
					logger::warn("headpart: {:08X} has no baked face tint at '{}'; its rebuilt face is left as the game draws it", a_actor->GetFormID(), path);
					return;
				}
				logger::info("headpart: {:08X} gets its baked face tint '{}' back", a_actor->GetFormID(), path);
			}
			RE::BSVisit::TraverseScenegraphGeometries(face, [&](RE::BSGeometry* a_geometry) {
				auto& runtime = a_geometry->GetGeometryRuntimeData();
				auto* shader = runtime.shaderProperty ? netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.shaderProperty.get()) : nullptr;
				auto* material = shader ? shader->material : nullptr;
				if (material && material->GetFeature() == RE::BSShaderMaterial::Feature::kFaceGen) {
					auto* facegen = static_cast<RE::BSLightingShaderMaterialFacegen*>(material);
					if (facegen->tintTexture.get() != a_data.faceTint.get()) {
						facegen->tintTexture = a_data.faceTint;
					}
				}
				return RE::BSVisit::BSVisitControl::kContinue;
			});
		}
	}

	const std::vector<HeadPart::Slot>& HeadPart::Slots()
	{
		using Type = RE::BGSHeadPart::HeadPartType;
		static const std::vector<Slot> slots{
			{ "hair"sv, Type::kHair },
			{ "eyes"sv, Type::kEyes },
			{ "brows"sv, Type::kEyebrows },
			{ "beard"sv, Type::kFacialHair },
			{ "scars"sv, Type::kScar },
		};
		return slots;
	}

	std::string HeadPart::CustomName(std::uint32_t a_type)
	{
		return std::format("headpart_{}", a_type);
	}

	std::string HeadPart::CustomDisplay(std::uint32_t a_type, const Scan::Catalogue& a_catalogue)
	{
		const auto it = std::ranges::find(a_catalogue.headPartSliders, a_type, &Scan::HeadPartSlider::type);
		return it != a_catalogue.headPartSliders.end() ? std::format("{} ({})", CustomName(a_type), it->name) : CustomName(a_type);
	}

	bool HeadPart::Fits(const RE::BGSHeadPart* a_part, RE::Actor* a_actor)
	{
		if (!Settings::bHeadPartsFollowRaceAndSex || !a_part || !a_actor) {
			return true;
		}
		if (auto* base = a_actor->GetActorBase()) {
			const bool bFemale = base->GetSex() == RE::SEX::kFemale;
			const bool bMale = a_part->flags.any(RE::BGSHeadPart::Flag::kMale);
			const bool bFemalePart = a_part->flags.any(RE::BGSHeadPart::Flag::kFemale);
			if ((bMale || bFemalePart) && (bFemale ? !bFemalePart : !bMale)) {
				return false;
			}
		}
		auto* race = a_actor->GetRace();
		return !a_part->validRaces || !race || a_part->validRaces->HasForm(race);
	}

	std::optional<RE::BGSHeadPart::HeadPartType> HeadPart::TypeOf(std::uint32_t a_index)
	{
		if (a_index < Slots().size()) {
			return Slots()[a_index].type;
		}
		if (a_index >= Entries::GetSingleton().Count(Kind::kHeadPart)) {
			return std::nullopt;
		}
		const auto name = Entries::GetSingleton().Get({ Kind::kHeadPart, a_index }).name;
		constexpr auto prefix = "headpart_"sv;
		std::uint32_t type = 0;
		if (!name.starts_with(prefix) || std::from_chars(name.data() + prefix.size(), name.data() + name.size(), type).ec != std::errc{}) {
			return std::nullopt;
		}
		return static_cast<RE::BGSHeadPart::HeadPartType>(type);
	}

	void HeadPart::Apply(Pass, ActorState::State& a_state)
	{
		const auto refr = a_state.handle.get();
		auto* actor = refr ? refr->As<RE::Actor>() : nullptr;
		auto* base = actor ? actor->GetActorBase() : nullptr;
		if (!actor || !base) {
			return;
		}
		const auto sampled = a_state.sampled.With([](const auto& a_sampled) { return a_sampled; });
		const bool bRetired = a_state.bRetired.load();
		const auto parts = a_state.parts.With([](const auto& a_parts) { return a_parts; });
		const std::uint32_t generation = parts ? parts->generation : 0;

		a_state.headPart.With([&](HeadPartData& a_data) {
			// What is sent, less a part not made for the actor: its slot keeps the actor's own, said once per part
			std::vector<ReferenceSample> samples;
			for (const auto& sample : sampled ? sampled->references[static_cast<std::size_t>(Kind::kHeadPart)] : std::vector<ReferenceSample>{}) {
				const auto* part = RE::TESForm::LookupByID<RE::BGSHeadPart>(static_cast<RE::FormID>(sample.value));
				if (part && !Fits(part, actor)) {
					if (a_data.refused.insert(part->GetFormID()).second) {
						logger::info("headpart: {:08X} is not of '{}''s sex or races; its own part stays", actor->GetFormID(), part->formEditorID.c_str());
					}
					continue;
				}
				samples.push_back(sample);
			}

			bool bChanged = false;
			// Whether the 3D or the face was rebuilt since the last look: the only time another's change to a slot shows
			const bool bRecheck = generation != a_data.checkedGeneration;
			a_data.checkedGeneration = generation;

			// The player's slots the save kept, once per load, each where the record still has the part put over it; what
			// was held before is the old game's and goes unrestored
			if (actor->IsPlayerRef()) {
				if (const auto generation = Originals::Generation(); generation != a_data.keptGeneration) {
					a_data.keptGeneration = generation;
					a_data.held.clear();
					a_data.unresolved = Originals::Get().headParts;
				}
				const auto catalogue = a_data.unresolved.empty() ? nullptr : Scan::Scanner::GetSingleton().GetCatalogue();
				for (auto it = a_data.unresolved.begin(); it != a_data.unresolved.end();) {
					const auto index = IndexOf(it->type);
					// A custom type waits for the scan; one the finished scan has no part of is gone
					const bool bGone = catalogue && std::ranges::none_of(catalogue->headParts, [&](const Scan::HeadPart& a_part) { return static_cast<std::uint32_t>(a_part.type) == it->type; });
					if (!index && !bGone) {
						++it;
						continue;
					}
					auto* current = base->GetCurrentHeadPartByType(static_cast<RE::BGSHeadPart::HeadPartType>(it->type));
					if (index && (current ? current->GetFormID() : 0) == it->applied) {
						a_data.held[*index] = { true, it->original, it->applied };
					}
					it = a_data.unresolved.erase(it);
				}
			}

			// What is held now, swapped in where it differs from what was last put there
			for (const auto& sample : bRetired ? std::vector<ReferenceSample>{} : samples) {
				const auto type = TypeOf(sample.index);
				if (!type) {
					logger::error("headpart: sample {} names no head part slot", sample.index);
					continue;
				}
				auto* part = RE::TESForm::LookupByID<RE::BGSHeadPart>(static_cast<RE::FormID>(sample.value));
				if (!part || part->type.get() != *type) {
					continue;
				}
				auto& held = a_data.held[sample.index];
				const auto currentOf = [&] {
					auto* current = base->GetCurrentHeadPartByType(*type);
					return current ? current->GetFormID() : RE::FormID{ 0 };
				};
				if (!held.bHeld) {
					held.bHeld = true;
					held.original = currentOf();
					held.applied = held.original;
				} else if (const auto currentID = bRecheck ? currentOf() : held.applied; currentID != held.applied) {
					// Something else changed the slot under ours, a race switch putting its own part in: that is the actor's
					// own now, given back on release, and ours goes on again
					held.original = currentID;
					held.applied = currentID;
				}
				if (held.applied != part->GetFormID()) {
					base->ChangeHeadPart(part);
					held.applied = part->GetFormID();
					bChanged = true;
				}
			}

			// What was held and is not now goes back to the part the actor had, or comes off when it had none
			for (auto it = a_data.held.begin(); it != a_data.held.end();) {
				const auto index = it->first;
				const auto& held = it->second;
				const bool bStillHeld = !bRetired && std::ranges::any_of(samples, [&](const ReferenceSample& a_sample) { return a_sample.index == index; });
				if (!held.bHeld || bStillHeld) {
					++it;
					continue;
				}
				if (auto* original = RE::TESForm::LookupByID<RE::BGSHeadPart>(held.original); original && held.applied != held.original) {
					base->ChangeHeadPart(original);
					bChanged = true;
				} else if (!original && held.applied != 0 && base->headParts) {
					// The engine has no call that takes a part off: the array closes over it and over its extra parts, which
					// the engine lists beside it, the last slots left unused
					std::vector<RE::FormID> off{ held.applied };
					for (std::size_t o = 0; o < off.size() && o < 64; ++o) {
						if (const auto* part = RE::TESForm::LookupByID<RE::BGSHeadPart>(off[o])) {
							for (const auto* extra : part->extraParts) {
								if (extra) {
									off.push_back(extra->GetFormID());
								}
							}
						}
					}
					for (std::int8_t i = 0; i < base->numHeadParts;) {
						if (base->headParts[i] && std::ranges::find(off, base->headParts[i]->GetFormID()) != off.end()) {
							std::copy(base->headParts + i + 1, base->headParts + base->numHeadParts, base->headParts + i);
							base->headParts[--base->numHeadParts] = nullptr;
							bChanged = true;
						} else {
							++i;
						}
					}
				}
				it = a_data.held.erase(it);
			}

			if (bChanged && actor->Is3DLoaded()) {
				actor->DoReset3D(false);
			}

			// An NPC whose parts were swapped this session keeps its baked tint on the rebuilt face
			if (!actor->IsPlayerRef() && (!a_data.held.empty() || a_data.faceTint)) {
				PutFaceTint(actor, a_data);
			}
		});
	}
}
