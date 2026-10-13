#include "Originals.h"

#include "ActorState.h"
#include "HeadPart.h"

#include <mutex>

namespace Apply::Originals
{
	namespace
	{
		constexpr std::uint32_t kUniqueID = 'DCMF';
		constexpr std::uint32_t kRecord = 'ORIG';
		constexpr std::uint32_t kVersion = 3;  // 1 had no skin tone, 2 no body colour under it

		std::mutex g_lock;
		Kept g_kept;

		// What the player's appliers hold now, or the load's kept ones when they have not taken them yet
		Kept Current()
		{
			auto kept = Get();
			auto* player = RE::PlayerCharacter::GetSingleton();
			const auto state = player ? ActorState::Get(player->GetHandle()) : nullptr;
			if (!state) {
				return kept;
			}
			state->headPart.With([&](HeadPartData& a_data) {
				if (a_data.keptGeneration != kept.generation) {
					return;
				}
				kept.headParts = a_data.unresolved;
				for (const auto& [index, held] : a_data.held) {
					if (const auto type = HeadPart::TypeOf(index); type && held.bHeld) {
						kept.headParts.push_back({ static_cast<std::uint32_t>(*type), held.original, held.applied });
					}
				}
			});
			state->actorProperty.With([&](ActorPropertyData& a_data) {
				if (a_data.keptGeneration != kept.generation) {
					return;
				}
				kept.weight = a_data.bWeightHeld ? std::optional(Weight{ a_data.originalWeight, a_data.appliedWeight }) : std::nullopt;
			});
			state->material.With([&](MaterialData& a_data) {
				if (a_data.keptGeneration != kept.generation) {
					return;
				}
				kept.skinTone = a_data.ownSkinTone && a_data.appliedSkinTone ? std::optional(SkinTone{ *a_data.ownSkinTone, *a_data.appliedSkinTone, a_data.ownBodyTint.value_or(*a_data.ownSkinTone) }) : std::nullopt;
			});
			return kept;
		}

		void Save(SKSE::SerializationInterface* a_interface)
		{
			const auto kept = Current();
			if (!a_interface->OpenRecord(kRecord, kVersion)) {
				logger::error("originals: the save record could not be opened; the player's own parts and weight are not kept");
				return;
			}
			a_interface->WriteRecordData(static_cast<std::uint32_t>(kept.headParts.size()));
			for (const auto& part : kept.headParts) {
				a_interface->WriteRecordData(part.type);
				a_interface->WriteRecordData(part.original);
				a_interface->WriteRecordData(part.applied);
			}
			a_interface->WriteRecordData(static_cast<std::uint8_t>(kept.weight ? 1 : 0));
			if (kept.weight) {
				a_interface->WriteRecordData(kept.weight->original);
				a_interface->WriteRecordData(kept.weight->applied);
			}
			a_interface->WriteRecordData(static_cast<std::uint8_t>(kept.skinTone ? 1 : 0));
			if (kept.skinTone) {
				a_interface->WriteRecordData(kept.skinTone->original);
				a_interface->WriteRecordData(kept.skinTone->applied);
				a_interface->WriteRecordData(kept.skinTone->bodyOriginal);
			}
			logger::info("originals: saved {} head part slot(s){}{} held on the player", kept.headParts.size(), kept.weight ? ", the weight" : "", kept.skinTone ? ", the skin tone" : "");
		}

		void Load(SKSE::SerializationInterface* a_interface)
		{
			std::uint32_t type = 0;
			std::uint32_t version = 0;
			std::uint32_t length = 0;
			while (a_interface->GetNextRecordInfo(type, version, length)) {
				if (type != kRecord) {
					continue;
				}
				if (version > kVersion || version < 1) {
					logger::error("originals: record version {} is not {}; the player's own parts and weight are not read", version, kVersion);
					continue;
				}
				// A form 0 is none: the player had no part of the type
				const auto resolve = [&](RE::FormID& a_formID) { return a_formID == 0 || a_interface->ResolveFormID(a_formID, a_formID); };
				std::vector<KeptPart> parts;
				std::uint32_t count = 0;
				a_interface->ReadRecordData(count);
				for (std::uint32_t i = 0; i < count; ++i) {
					KeptPart part;
					a_interface->ReadRecordData(part.type);
					a_interface->ReadRecordData(part.original);
					a_interface->ReadRecordData(part.applied);
					if (!resolve(part.original) || !resolve(part.applied)) {
						logger::warn("originals: head part type {}: a part's plugin is gone; the slot is left as the save has it", part.type);
						continue;
					}
					parts.push_back(part);
				}
				std::uint8_t bWeight = 0;
				std::optional<Weight> weight;
				a_interface->ReadRecordData(bWeight);
				if (bWeight) {
					Weight read;
					a_interface->ReadRecordData(read.original);
					a_interface->ReadRecordData(read.applied);
					weight = read;
				}
				std::optional<SkinTone> skinTone;
				if (version >= 2) {
					std::uint8_t bSkinTone = 0;
					a_interface->ReadRecordData(bSkinTone);
					if (bSkinTone) {
						SkinTone read;
						a_interface->ReadRecordData(read.original);
						a_interface->ReadRecordData(read.applied);
						read.bodyOriginal = read.original;
						if (version >= 3) {
							a_interface->ReadRecordData(read.bodyOriginal);
						}
						skinTone = read;
					}
				}
				logger::info("originals: loaded {} head part slot(s){}{} held on the player", parts.size(), weight ? ", the weight" : "", skinTone ? ", the skin tone" : "");
				std::scoped_lock lock(g_lock);
				g_kept.headParts = std::move(parts);
				g_kept.weight = weight;
				g_kept.skinTone = skinTone;
			}
		}

		void Revert(SKSE::SerializationInterface*)
		{
			std::scoped_lock lock(g_lock);
			g_kept.headParts.clear();
			g_kept.weight.reset();
			g_kept.skinTone.reset();
			++g_kept.generation;
		}
	}

	void Install()
	{
		auto* serialization = SKSE::GetSerializationInterface();
		if (!serialization) {
			logger::error("originals: no serialization interface; the player's own parts and weight are not kept in saves");
			return;
		}
		serialization->SetUniqueID(kUniqueID);
		serialization->SetSaveCallback(Save);
		serialization->SetLoadCallback(Load);
		serialization->SetRevertCallback(Revert);
	}

	std::uint32_t Generation()
	{
		std::scoped_lock lock(g_lock);
		return g_kept.generation;
	}

	Kept Get()
	{
		std::scoped_lock lock(g_lock);
		return g_kept;
	}
}
