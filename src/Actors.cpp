#include "Actors.h"

#include "Program.h"
#include "Utils.h"

#include <chrono>
#include <limits>

namespace Actors
{
	namespace
	{
		// ActorTypeNPC, Skyrim.esm. On the race of everything that counts as a
		// person and on nothing that counts as a creature.
		constexpr RE::FormID kActorTypeNPC = 0x13794;

		// Two tests, and both are wanted: ActorTypeNPC is the intent, since it
		// leaves out draugr and falmer, which have FaceGen heads and are not
		// people; the FaceGen flag is the guard, since a race without one has
		// nothing for a morph to move.
		//
		// The keyword is read off the race, not the actor base: that is where it
		// is authored, and whether TESNPC's own HasKeyword consults the race is
		// the game's business, not something to lean on.
		[[nodiscard]] bool IsPerson(RE::Actor* a_actor, const RE::BGSKeyword* a_actorTypeNPC)
		{
			const auto* race = a_actor->GetRace();
			return race && a_actorTypeNPC &&
			       race->data.flags.all(RE::RACE_DATA::Flag::kFaceGenHead) &&
			       race->HasKeyword(a_actorTypeNPC);
		}
	}

	void Capture(const Filter& a_filter, std::vector<RE::ActorHandle>& a_outHandles)
	{
		a_outHandles.clear();

		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player) {
			return;
		}

		if (player->Is3DLoaded()) {
			a_outHandles.emplace_back(player->GetHandle());
		}

		if (!a_filter.bAllActors) {
			return;
		}

		auto* lists = RE::ProcessLists::GetSingleton();
		if (!lists) {
			return;
		}

		const auto* actorTypeNPC = RE::TESForm::LookupByID<RE::BGSKeyword>(kActorTypeNPC);
		const auto playerPosition = player->GetPosition();
		const auto maxDistanceSquared = a_filter.maxDistance * a_filter.maxDistance;

		for (auto& handle : lists->highActorHandles) {
			const auto actor = handle.get();
			if (!actor || actor.get() == player || !actor->Is3DLoaded()) {
				continue;
			}

			if (a_filter.maxDistance > 0.f &&
				actor->GetPosition().GetSquaredDistance(playerPosition) > maxDistanceSquared) {
				continue;
			}

			if (!IsPerson(actor.get(), actorTypeNPC)) {
				continue;
			}

			a_outHandles.emplace_back(handle);
		}
	}

	void CaptureWorld(const Program::Compiled& a_program, Facts::WorldFacts& a_out)
	{
		a_out.values.assign(a_program.probes.size(), std::numeric_limits<float>::quiet_NaN());
		for (const auto probe : a_program.worldProbes) {
			a_out.values[probe] = a_program.probes[probe].read(nullptr);
		}
	}

	bool Gather(const RE::ActorHandle& a_handle, const Program::Compiled& a_program, Facts::ActorFacts& a_out)
	{
		const auto actor = a_handle.get();
		if (!actor || !actor->Is3DLoaded()) {
			return false;
		}

		a_out.Reset();
		a_out.formID = actor->GetFormID();

		// Each subject once, then each reading off its subject; the world's are the tick's
		static std::vector<RE::TESObjectREFRPtr> subjects;
		Program::ResolveSubjects(a_program, actor.get(), subjects);
		a_out.values.assign(a_program.probes.size(), std::numeric_limits<float>::quiet_NaN());
		a_out.sets.resize(a_program.probes.size());
		for (const auto index : a_program.actorProbes) {
			const auto& probe = a_program.probes[index];
			if (probe.group >= 0) {
				continue;
			}
			if (probe.bSet) {
				a_out.sets[index].clear();
				if (auto* subject = subjects[probe.subject].get()) {
					probe.readSet(subject, a_out.sets[index]);
				}
			} else {
				a_out.values[index] = probe.read(subjects[probe.subject].get());
			}
		}

		// Each detection block's members off whoever it is about, then each reading inside it off each member
		if (a_program.groups.empty()) {
			return true;
		}
		std::vector<RE::TESObjectREFRPtr> bases(a_program.groups.size());
		std::vector<std::vector<RE::ActorPtr>> members(a_program.groups.size());
		a_out.members.resize(a_program.groups.size());
		for (std::size_t g = 0; g < a_program.groups.size(); ++g) {
			const auto& chain = a_program.groups[g];
			RE::TESObjectREFRPtr base(actor.get());
			for (std::size_t s = 0; s + 1 < chain.size() && base; ++s) {
				base = Program::Follow(chain[s], base);
			}
			auto* baseActor = base ? base->As<RE::Actor>() : nullptr;
			if (baseActor) {
				members[g] = Detection(baseActor, chain.back().kind == Program::Step::Kind::kDetectors);
			}
			bases[g] = base;
			for (const auto& member : members[g]) {
				a_out.members[g].push_back(member->GetFormID());
			}
		}
		a_out.memberValues.resize(a_program.probes.size());
		a_out.memberSets.resize(a_program.probes.size());
		for (const auto index : a_program.actorProbes) {
			const auto& probe = a_program.probes[index];
			if (probe.group < 0) {
				continue;
			}
			const auto group = static_cast<std::size_t>(probe.group);
			const auto& chain = a_program.subjects[probe.subject];
			const auto from = a_program.groups[group].size();
			auto& values = a_out.memberValues[index];
			auto& sets = a_out.memberSets[index];
			values.assign(members[group].size(), std::numeric_limits<float>::quiet_NaN());
			sets.assign(probe.bSet ? members[group].size() : 0, {});
			for (std::size_t m = 0; m < members[group].size(); ++m) {
				RE::TESObjectREFRPtr subject(members[group][m].get());
				if (probe.readPair) {
					values[m] = probe.readPair(bases[group].get(), subject.get());
					continue;
				}
				for (std::size_t s = from; s < chain.size() && subject; ++s) {
					subject = Program::Follow(chain[s], subject);
				}
				if (probe.bSet) {
					if (subject) {
						probe.readSet(subject.get(), sets[m]);
					}
				} else {
					values[m] = probe.read(subject.get());
				}
			}
		}

		return true;
	}

	namespace
	{
		struct Knowing
		{
			RE::FormID detector = 0;
			RE::FormID target = 0;
		};

		std::vector<Knowing> g_knowing;
		std::optional<std::chrono::steady_clock::time_point> g_knowingAt;

		// One the detection conditions count: not gone, not a mannequin, and one the stealth meter heeds
		bool Counts(RE::Actor* a_actor)
		{
			if (!a_actor || a_actor->IsDeleted() || a_actor->IsDisabled() || a_actor->IsDead()) {
				return false;
			}
			if (const auto* base = a_actor->GetActorBase(); base && !base->AffectsStealthMeter()) {
				return false;
			}
			const auto* race = a_actor->GetRace();
			const char* editorID = race ? race->GetFormEditorID() : nullptr;
			return !editorID || std::string_view(editorID) != "ManakinRace"sv;
		}

		// Every processed actor's knowledge of the others it detects, read again at most five times a second
		const std::vector<Knowing>& Knowledge()
		{
			const auto now = std::chrono::steady_clock::now();
			if (g_knowingAt && now - *g_knowingAt < std::chrono::milliseconds(200)) {
				return g_knowing;
			}
			g_knowingAt = now;
			g_knowing.clear();
			auto* lists = RE::ProcessLists::GetSingleton();
			if (!lists) {
				return g_knowing;
			}
			for (const auto& handle : lists->highActorHandles) {
				const auto actor = handle.get();
				auto* process = actor ? actor->GetActorRuntimeData().currentProcess : nullptr;
				auto* high = process ? process->high : nullptr;
				if (!high || !Counts(actor.get())) {
					continue;
				}
				RE::BSReadLockGuard lock(high->knowledgeLock);
				for (const auto& entry : high->knowledgeArray) {
					const auto& knowledge = entry.second;
					auto* state = knowledge ? knowledge->detectionState.get() : nullptr;
					const auto target = knowledge ? knowledge->target.get() : nullptr;
					if (state && target && state->level > 0) {
						g_knowing.push_back({ actor->GetFormID(), target->GetFormID() });
					}
				}
			}
			return g_knowing;
		}
	}

	std::vector<RE::ActorPtr> Detection(RE::Actor* a_actor, bool a_bDetectors)
	{
		std::vector<RE::ActorPtr> out;
		if (!a_actor) {
			return out;
		}
		const auto self = a_actor->GetFormID();
		for (const auto& knowing : Knowledge()) {
			if ((a_bDetectors ? knowing.target : knowing.detector) != self) {
				continue;
			}
			auto* other = RE::TESForm::LookupByID<RE::Actor>(a_bDetectors ? knowing.detector : knowing.target);
			if (other && other != a_actor && Counts(other)) {
				out.emplace_back(other);
			}
		}

		// The player keeps no knowledge of the others: the engine is asked, as the stealth meter asks it
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player || !player->Is3DLoaded()) {
			return out;
		}
		if (a_actor != player) {
			if (a_bDetectors && player->RequestDetectionLevel(a_actor) > 0) {
				out.emplace_back(player);
			}
		} else if (!a_bDetectors) {
			if (auto* lists = RE::ProcessLists::GetSingleton()) {
				for (const auto& handle : lists->highActorHandles) {
					const auto other = handle.get();
					if (other && Counts(other.get()) && player->RequestDetectionLevel(other.get()) > 0) {
						out.push_back(other);
					}
				}
			}
		}
		return out;
	}
}
