#include "ActorState.h"

#include "ClipPlayer.h"
#include "Pose.h"
#include "Preview.h"
#include "Resources.h"
#include "Resolve.h"
#include "Settings.h"
#include "Timing.h"
#include "apply/Entries.h"
#include "apply/Overlay.h"
#include "apply/RaceMenuMorphs.h"
#include "scan/Scan.h"
#include "scan/Xml.h"

namespace ActorState
{
	namespace
	{
		// What the main thread keeps to decide when to read an actor again; touched only there
		struct Tracking
		{
			std::shared_ptr<State> state;
			const void* actor = nullptr;  // matched against what is marked dirty, never dereferenced
			const void* root = nullptr;
			std::size_t signature = 0;
			bool bDirty = true;
			bool bTracked = false;
			RE::FormID formID = 0;
		};

		std::shared_mutex g_lock;
		std::unordered_map<uint32_t, Tracking> g_states;

		// Tracking begun and ended since the last frame, in order, for Resources to tell its listeners on the main thread
		struct Change
		{
			RE::ObjectRefHandle handle;
			RE::FormID formID;
			bool bTracked;
		};
		std::vector<Change> g_changes;

		// A preset's sliders read at the body weight, added onto the body's morphs
		// A morph is the modifiers' value plus the preset's; an Absolute one the modifiers' alone, the preset's taken back
		// off as far as it is Absolute. The preset's values are worked out only when the preset or the weight changes,
		// and merged in sorted, both lists walked once
		void AddPreset(std::vector<Apply::NumberSample>& a_body, Guarded<PresetMemo>& a_memo, const std::shared_ptr<const PresetMix>& a_preset, float a_bodyWeight,
			const std::unordered_map<std::uint32_t, float>& a_takenOff)
		{
			a_memo.With([&](PresetMemo& a_held) {
				if (a_held.preset != a_preset || a_held.weight != a_bodyWeight) {
					a_held.preset = a_preset;
					a_held.weight = a_bodyWeight;
					a_held.values.clear();
					for (const auto& [index, ends] : MixOf(a_preset)) {
						a_held.values.push_back({ index, std::lerp(ends[0], ends[1], a_bodyWeight) });
					}
					std::ranges::sort(a_held.values, {}, &Apply::NumberSample::index);
				}
				if (a_held.values.empty()) {
					return;
				}
				std::ranges::sort(a_body, {}, &Apply::NumberSample::index);
				std::vector<Apply::NumberSample> merged;
				merged.reserve(a_body.size() + a_held.values.size());
				auto body = a_body.begin();
				for (const auto& preset : a_held.values) {
					for (; body != a_body.end() && body->index < preset.index; ++body) {
						merged.push_back(*body);
					}
					float value = preset.value;
					if (!a_takenOff.empty()) {
						if (const auto off = a_takenOff.find(preset.index); off != a_takenOff.end()) {
							value *= 1.f - off->second;
						}
					}
					if (body != a_body.end() && body->index == preset.index) {
						merged.push_back({ preset.index, body->value + value });
						++body;
					} else {
						merged.push_back({ preset.index, value });
					}
				}
				merged.insert(merged.end(), body, a_body.end());
				a_body = std::move(merged);
			});
		}
		std::mutex g_dirtyLock;
		std::unordered_set<const void*> g_dirty;
		uint32_t g_watched = 0;
		std::atomic<uint32_t> g_generation = 0;
		uint32_t g_sampleGeneration = 0;
		std::vector<std::shared_ptr<State>> g_retired;

		// For the hooks, rebuilt each frame; a retired actor lingers a few frames
		struct Lookup
		{
			std::shared_ptr<State> state;
			const void* root = nullptr;
			const void* animationData = nullptr;
			uint32_t framesRetired = 0;
		};
		std::shared_mutex g_lookupLock;
		std::vector<Lookup> g_lookups;
		constexpr uint32_t kRetiredFrames = 4;

		std::string Lower(std::string_view a_text)
		{
			std::string out(a_text);
			std::ranges::transform(out, out.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
			return out;
		}

		void Combine(std::size_t& a_seed, std::size_t a_value)
		{
			a_seed ^= a_value + 0x9e3779b97f4a7c15ull + (a_seed << 6) + (a_seed >> 2);
		}

		// Cheap enough for every frame: what hangs off the root and the face, and whether it is shown.
		// Armor attaches under the root and head parts under the face, so a swap changes this.
		std::size_t SignatureOf(RE::NiAVObject* a_root, RE::NiAVObject* a_face)
		{
			std::size_t seed = 0;
			const auto addChildren = [&](RE::NiAVObject* a_object, int a_depth, const auto& a_self) -> void {
				auto* node = a_object ? a_object->AsNode() : nullptr;
				if (!node) {
					return;
				}
				for (const auto& child : node->GetChildren()) {
					// Our own overlay clones come and go under the skin, and are not a change of the actor; nor is the empty slot one leaves
					if (!child || (child->name.c_str() && std::string_view(child->name.c_str()).starts_with(Apply::Overlay::kNodePrefix))) {
						continue;
					}
					Combine(seed, reinterpret_cast<std::size_t>(child.get()));
					Combine(seed, child->GetFlags().any(RE::NiAVObject::Flag::kHidden));
					if (a_depth > 0) {
						a_self(child.get(), a_depth - 1, a_self);
					}
				}
			};
			Combine(seed, reinterpret_cast<std::size_t>(a_root));
			addChildren(a_root, 1, addChildren);
			Combine(seed, reinterpret_cast<std::size_t>(a_face));
			addChildren(a_face, 0, addChildren);
			return seed;
		}

		// TODO: temporary, for the tan that goes missing in game: what SignatureOf hashes, as text, for the player
		std::set<std::string> DescribeOf(RE::NiAVObject* a_root, RE::NiAVObject* a_face)
		{
			std::set<std::string> out;
			const auto addChildren = [&](RE::NiAVObject* a_object, int a_depth, const auto& a_self) -> void {
				auto* node = a_object ? a_object->AsNode() : nullptr;
				if (!node) {
					return;
				}
				for (const auto& child : node->GetChildren()) {
					if (child && child->name.c_str() && std::string_view(child->name.c_str()).starts_with(Apply::Overlay::kNodePrefix)) {
						continue;
					}
					if (!child) {
						continue;
					}
					out.insert(std::format("{}/{}@{:X}{}", a_object->name.c_str(), child->name.c_str(), reinterpret_cast<std::uintptr_t>(child.get()), child->GetFlags().any(RE::NiAVObject::Flag::kHidden) ? " hidden" : ""));
					if (a_depth > 0) {
						a_self(child.get(), a_depth - 1, a_self);
					}
				}
			};
			out.insert(std::format("root@{:X} face@{:X}", reinterpret_cast<std::uintptr_t>(a_root), reinterpret_cast<std::uintptr_t>(a_face)));
			addChildren(a_root, 1, addChildren);
			addChildren(a_face, 0, addChildren);
			return out;
		}

		void LogSignatureChange(RE::TESObjectREFR* a_refr, RE::NiAVObject* a_root, RE::NiAVObject* a_face)
		{
			static std::set<std::string> last;
			if (!a_refr || !a_refr->IsPlayerRef()) {
				return;
			}
			auto now = DescribeOf(a_root, a_face);
			std::string gone, added;
			for (const auto& item : last) {
				if (!now.contains(item)) {
					gone += std::format(" [{}]", item);
				}
			}
			for (const auto& item : now) {
				if (!last.contains(item)) {
					added += std::format(" [{}]", item);
				}
			}
			logger::info("parts: player's 3D changed; gone:{} added:{}", gone, added);
			last = std::move(now);
		}

		// The shapes an SMP config collides with, by config; read once each
		const std::unordered_set<std::string>& CollisionShapes(const std::string& a_config)
		{
			static std::unordered_map<std::string, std::unordered_set<std::string>> cache;
			if (const auto it = cache.find(a_config); it != cache.end()) {
				return it->second;
			}
			auto& shapes = cache[a_config];
			const auto bytes = Scan::Files::Read(a_config);
			Scan::Xml::Node root;
			std::string error;
			if (!bytes.empty() && Scan::Xml::Parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), root, error)) {
				const std::function<void(const Scan::Xml::Node&)> visit = [&](const Scan::Xml::Node& a_node) {
					if (a_node.name == "per-vertex-shape" || a_node.name == "per-triangle-shape") {
						shapes.insert(Lower(a_node.Attribute("name")));
					}
					for (const auto& child : a_node.children) {
						visit(child);
					}
				};
				visit(root);
			}
			return shapes;
		}

		std::string ExtraString(const RE::NiAVObject* a_object, const char* a_key)
		{
			const auto* extra = a_object->GetExtraData<RE::NiStringExtraData>(a_key);
			return extra && extra->value ? std::string(extra->value) : std::string{};
		}

		// Walks the 3D; main thread
		std::shared_ptr<Parts> Read(RE::TESObjectREFR* a_refr, RE::NiAVObject* a_root, const Scan::Catalogue& a_catalogue)
		{
			auto parts = std::make_shared<Parts>();
			if (!a_root) {
				return parts;
			}
			parts->bLoaded = true;

			std::unordered_map<std::string, const Scan::HeadPart*> headParts;
			for (const auto& part : a_catalogue.headParts) {
				headParts.emplace(Lower(part.editorID), &part);
			}
			constexpr std::array kinds{ "race"sv, "expression"sv, "chargen"sv };

			struct Context
			{
				bool bFace = false;
				std::string bodyTri;
				std::string physics;
			};

			// Keeps a node only if a shape under it has a TRI
			const std::function<bool(RE::NiAVObject*, Context, Part&)> collect = [&](RE::NiAVObject* a_object, Context a_context, Part& a_out) {
				a_out.name = a_object->name.empty() ? std::string("(unnamed)") : std::string(a_object->name.c_str());
				a_out.bHidden = a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden);
				a_context.bFace = a_context.bFace || netimmerse_cast<RE::BSFaceGenNiNode*>(a_object);
				if (auto tri = ExtraString(a_object, "BODYTRI"); !tri.empty()) {
					a_context.bodyTri = "meshes/" + Scan::Files::Normalize(tri);
				}
				if (auto config = ExtraString(a_object, "HDT Skinned Mesh Physics Object"); !config.empty()) {
					a_context.physics = Scan::Files::Normalize(config);
				}

				if (a_object->AsGeometry()) {
					a_out.bGeometry = true;
					if (!a_context.physics.empty() && CollisionShapes(a_context.physics).contains(Lower(a_out.name))) {
						a_out.collision = a_context.physics;
					}
					// A face shape is named after its head part
					if (const auto it = a_context.bFace ? headParts.find(Lower(a_out.name)) : headParts.end(); it != headParts.end()) {
						const auto& part = *it->second;
						for (std::size_t i = 0; i < std::size(part.tris); ++i) {
							if (!part.tris[i].empty()) {
								a_out.tris.push_back({ part.tris[i], std::format("{} TRI of head part {}", kinds[i], part.editorID) });
							}
						}
						for (const auto& set : a_catalogue.faceMorphs) {
							if (!set.extends.empty() && std::ranges::find(set.headParts, part.formID) != set.headParts.end()) {
								a_out.tris.push_back({ set.tri, std::format("extends {}", set.extends) });
							}
						}
					}
					if (!a_context.bodyTri.empty()) {
						a_out.tris.push_back({ a_context.bodyTri, "BODYTRI stamp on the shape or a node above it" });
					}
					return !a_out.tris.empty();
				}

				if (auto* node = a_object->AsNode()) {
					for (const auto& child : node->GetChildren()) {
						if (!child) {
							continue;
						}
						Part part;
						if (collect(child.get(), a_context, part)) {
							a_out.children.push_back(std::move(part));
						}
					}
				}
				return !a_out.children.empty();
			};

			Part top;
			if (collect(a_root, {}, top)) {
				parts->roots.push_back(std::move(top));
			}

			// The morph names of every TRI found, from the sets the scan read
			std::unordered_map<std::string_view, std::pair<const std::vector<Scan::Morph>*, bool>> morphsByTri;  // and whether the body's
			for (const auto& set : a_catalogue.faceMorphs) {
				morphsByTri.emplace(set.tri, std::pair{ &set.morphs, false });
			}
			for (const auto& set : a_catalogue.bodyMorphs) {
				morphsByTri.emplace(set.tri, std::pair{ &set.morphs, true });
			}
			const std::function<void(const Part&)> gather = [&](const Part& a_part) {
				for (const auto& tri : a_part.tris) {
					if (const auto it = morphsByTri.find(tri.path); it != morphsByTri.end()) {
						auto& own = it->second.second ? parts->bodyMorphs : parts->faceMorphs;
						for (const auto& morph : *it->second.first) {
							parts->morphs.insert(morph.name);
							own.insert(morph.name);
						}
					}
				}
				for (const auto& child : a_part.children) {
					gather(child);
				}
			};
			for (const auto& root : parts->roots) {
				gather(root);
			}
			// The catalogued bones in the actor's tree, by child links alone
			std::unordered_set<std::string_view> catalogued;
			for (const auto& bone : a_catalogue.bones) {
				catalogued.emplace(bone.name);
			}
			const std::function<void(RE::NiAVObject*)> bones = [&](RE::NiAVObject* a_object) {
				auto* node = a_object->AsNode();
				if (!node) {
					return;
				}
				if (!node->name.empty() && catalogued.contains(node->name.c_str())) {
					parts->bones.emplace(node->name.c_str());
				}
				for (const auto& child : node->GetChildren()) {
					if (child) {
						bones(child.get());
					}
				}
			};
			bones(a_root);
			return parts;
		}

		Tracking& Ensure(RE::TESObjectREFR* a_refr)
		{
			const auto handle = a_refr->GetHandle();
			auto& tracking = g_states[handle.native_handle()];
			if (!tracking.state) {
				tracking.state = std::make_shared<State>(handle);
				tracking.actor = a_refr;
				tracking.formID = a_refr->GetFormID();
				g_changes.push_back({ handle, tracking.formID, true });
			}
			return tracking;
		}

		// Let go of an actor: anyone still holding it sees the flag
		void Erase(std::unordered_map<uint32_t, Tracking>::iterator a_it)
		{
			a_it->second.state->bRetired = true;
			g_retired.push_back(a_it->second.state);
			g_changes.push_back({ a_it->second.state->handle, a_it->second.formID, false });
			g_states.erase(a_it);
		}
	}

	void Update()
	{
		const auto catalogue = Scan::Scanner::GetSingleton().GetCatalogue();

		struct Pending
		{
			std::shared_ptr<State> state;
			RE::NiPointer<RE::TESObjectREFR> refr;
			RE::NiAVObject* root;
			std::size_t signature;
		};
		std::vector<Pending> pending;

		std::unordered_set<const void*> dirty;
		{
			std::scoped_lock lock(g_dirtyLock);
			dirty.swap(g_dirty);
		}

		std::vector<Lookup> lookups;
		{
			std::unique_lock lock(g_lock);
			for (auto it = g_states.begin(); it != g_states.end();) {
				auto& tracking = it->second;
				const auto refr = tracking.state->handle.get();
				if (!refr) {
					const auto next = std::next(it);
					Erase(it);
					it = next;
					continue;
				}
				if (dirty.contains(tracking.actor)) {
					tracking.bDirty = true;
				}
				auto* root = refr->Get3D(false);
				auto* actor = refr->As<RE::Actor>();
				auto* faceNode = actor ? actor->GetFaceNodeSkinned() : nullptr;
				lookups.push_back({ tracking.state, root, faceNode ? faceNode->GetRuntimeData().animationData.get() : nullptr, 0 });
				const auto signature = SignatureOf(root, faceNode);
				if (root != tracking.root || signature != tracking.signature) {
					LogSignatureChange(refr.get(), root, faceNode);
					tracking.bDirty = true;
					tracking.root = root;
					tracking.signature = signature;
				}
				if (tracking.bDirty && catalogue) {
					tracking.bDirty = false;
					pending.push_back({ tracking.state, refr, root, signature });
				}
				++it;
			}
		}

		// Tracking begun and ended, told outside the registry's lock
		std::vector<Change> changes;
		{
			std::unique_lock lock(g_lock);
			changes.swap(g_changes);
		}
		for (const auto& change : changes) {
			if (!change.bTracked) {
				Resources::OnUntracked(change.formID);
			} else if (const auto refr = change.handle.get()) {
				Resources::OnTracked(refr.get());
				Apply::RaceMenuMorphs::OnTracked(refr.get());
			}
		}

		// The retired keep their last root and face for a few frames, then go
		{
			std::unique_lock lock(g_lookupLock);
			for (auto& lookup : g_lookups) {
				if (lookup.state->bRetired.load() && ++lookup.framesRetired <= kRetiredFrames) {
					lookups.push_back(std::move(lookup));
				}
			}
			g_lookups = std::move(lookups);
		}

		// Read outside the registry's lock, so nothing waits on a walk
		for (auto& item : pending) {
			auto parts = Read(item.refr.get(), item.root, *catalogue);
			parts->generation = ++g_generation;
			item.state->parts.With([&](auto& a_parts) { a_parts = std::move(parts); });
		}
	}

	void Sample()
	{
		const auto catalogue = Scan::Scanner::GetSingleton().GetCatalogue();
		std::vector<std::shared_ptr<State>> states;
		{
			std::shared_lock lock(g_lock);
			for (const auto& [key, tracking] : g_states) {
				states.push_back(tracking.state);
			}
		}

		// Each step's time over every actor, for the Timings window
		float foldTime = 0.f;
		float smpTime = 0.f;
		float clipsTime = 0.f;
		float poseTime = 0.f;
		float presetTime = 0.f;
		float sortTime = 0.f;
		for (const auto& state : states) {
			auto sampled = std::make_shared<Sampled>();
			sampled->generation = ++g_sampleGeneration;

			// The modifiers first, then the Actor window's holds over them: what an author drags wins while held
			{
				const auto refr = state->handle.get();
				{
					Timing::Scope scope(foldTime);
					Resolve::Fold(*state, refr.get(), Resolve::Now(), *sampled);
				}
				// SMP's body: the modifiers alone, taken once none is mid-transition, else what it was
				std::optional<Timing::Scope> smpScope(std::in_place, smpTime);
				const bool bSmp = Settings::bPatchSmpBodyCollision && Settings::bSmpInstalled;
				if (bSmp || (Settings::bPatchCbpc && Settings::bCbpcInstalled)) {
					if (Resolve::Settled(*state, Resolve::Now())) {
						auto body = sampled->numbers[static_cast<std::size_t>(Apply::Kind::kBodyMorph)];
						AddPreset(body, state->smpPreset, sampled->presetSliders, Resolve::BodyWeight(*sampled, refr.get()), sampled->presetTakenOff);
						std::ranges::sort(body, {}, &Apply::NumberSample::index);
						sampled->settledBody = std::move(body);
					} else {
						const auto previous = state->sampled.With([](const auto& a_sampled) { return a_sampled; });
						sampled->settledBody = previous && previous->settledBody ? previous->settledBody : std::vector<Apply::NumberSample>{};
					}
					if (bSmp) {
						sampled->smpBody = sampled->settledBody;
					}
				}
				smpScope.reset();
				Timing::Scope scope(clipsTime);
				ClipPlayer::Fold(*state, refr.get(), Resolve::Now(), *sampled);
			}
			state->manual.With([&](const Manual& a_manual) {
				const auto put = [](auto& a_list, auto a_sample) {
					if (auto it = std::ranges::find(a_list, a_sample.index, [](const auto& a_entry) { return a_entry.index; }); it != a_list.end()) {
						*it = a_sample;
					} else {
						a_list.push_back(a_sample);
					}
				};
				for (const auto& [raw, value] : a_manual.values) {
					Apply::ChannelId id;
					id.raw = raw;
					put(sampled->numbers[static_cast<std::size_t>(id.GetKind())], Apply::NumberSample{ id.GetIndex(), value });
				}
				for (const auto& [raw, colour] : a_manual.colours) {
					Apply::ChannelId id;
					id.raw = raw;
					put(sampled->colours[static_cast<std::size_t>(id.GetKind())], Apply::ColourSample{ id.GetIndex(), colour[0], colour[1], colour[2] });
				}
				for (const auto& [raw, value] : a_manual.references) {
					Apply::ChannelId id;
					id.raw = raw;
					put(sampled->references[static_cast<std::size_t>(id.GetKind())], Apply::ReferenceSample{ id.GetIndex(), value });
				}
				for (const auto& [raw, text] : a_manual.texts) {
					Apply::ChannelId id;
					id.raw = raw;
					put(sampled->texts[static_cast<std::size_t>(id.GetKind())], Apply::TextSample{ id.GetIndex(), text });
				}
			});
			// The preview over everything: the one item previewed on the reference actor
			{
				const auto refr = state->handle.get();
				Preview::Apply(*state, refr.get(), Resolve::Now(), *sampled);
			}
			// A pose is what it drives: its bones and look modifiers, added onto the sample
			{
				Timing::Scope scope(poseTime);
				const auto refr = state->handle.get();
				Pose::Expand(*state, refr ? refr->As<RE::Actor>() : nullptr, Resolve::Now(), *sampled);
			}
			std::optional<Timing::Scope> presetScope(std::in_place, presetTime);
			// A body preset is the shape under the sliders: its weights first, what the sliders hold added on top. The
			// Actor window's pick, else the preset channel's by name
			const Scan::BodyPreset* preset = nullptr;
			if (catalogue) {
				const auto held = state->manual.With([](const Manual& a_manual) { return a_manual.bodyPreset; });
				if (held && *held < catalogue->bodyPresets.size()) {
					preset = &catalogue->bodyPresets[*held];
				}
			}
			// The preset's sliders as the modifiers and the clips folded them, the Actor window's pick in their place
			const auto refr = state->handle.get();
			const auto& mix = preset ? Resolve::PresetSliders(preset->name) : sampled->presetSliders;
			const float bodyWeight = Resolve::BodyWeight(*sampled, refr.get());
			AddPreset(sampled->numbers[static_cast<std::size_t>(Apply::Kind::kBodyMorph)], state->preset, mix, bodyWeight, sampled->presetTakenOff);
			presetScope.reset();
			Timing::Scope sortScope(sortTime);
			for (auto& numbers : sampled->numbers) {
				std::ranges::sort(numbers, {}, &Apply::NumberSample::index);
			}
			for (auto& colours : sampled->colours) {
				std::ranges::sort(colours, {}, &Apply::ColourSample::index);
			}
			for (auto& references : sampled->references) {
				std::ranges::sort(references, {}, &Apply::ReferenceSample::index);
			}
			state->sampled.With([&](auto& a_sampled) { a_sampled = std::move(sampled); });
		}
		Timing::RecordPerFrame([&](Timing::PerFrame& a_frame) {
			a_frame.sampleFold.Add(foldTime);
			a_frame.sampleSmp.Add(smpTime);
			a_frame.sampleClips.Add(clipsTime);
			a_frame.samplePose.Add(poseTime);
			a_frame.samplePreset.Add(presetTime);
			a_frame.sampleSort.Add(sortTime);
		});
	}

	void ForEach(const std::function<void(State&)>& a_function)
	{
		std::vector<std::shared_ptr<State>> states;
		{
			std::shared_lock lock(g_lock);
			for (const auto& [key, tracking] : g_states) {
				states.push_back(tracking.state);
			}
		}
		for (const auto& state : states) {
			a_function(*state);
		}
	}

	std::vector<std::shared_ptr<State>> TakeRetired()
	{
		std::unique_lock lock(g_lock);
		return std::move(g_retired);
	}

	void Track(const std::vector<RE::ActorHandle>& a_handles)
	{
		std::unique_lock lock(g_lock);
		for (auto& [key, tracking] : g_states) {
			tracking.bTracked = false;
		}
		for (const auto& handle : a_handles) {
			if (const auto actor = handle.get()) {
				Ensure(actor.get()).bTracked = true;
			}
		}
		for (auto it = g_states.begin(); it != g_states.end();) {
			const auto next = std::next(it);
			if (!it->second.bTracked && it->first != g_watched) {
				Erase(it);
			}
			it = next;
		}
	}

	void Watch(RE::ObjectRefHandle a_refr)
	{
		std::unique_lock lock(g_lock);
		if (a_refr.native_handle() == g_watched) {
			return;
		}
		if (const auto it = g_states.find(g_watched); it != g_states.end() && !it->second.bTracked) {
			Erase(it);
		}
		g_watched = a_refr.native_handle();
		if (const auto refr = a_refr.get()) {
			Ensure(refr.get());
		}
	}

	void MarkDirty(const RE::TESObjectREFR* a_refr)
	{
		if (!a_refr) {
			return;
		}
		std::scoped_lock lock(g_dirtyLock);
		g_dirty.insert(a_refr);
	}

	bool RefreshParts(State& a_state)
	{
		const auto catalogue = Scan::Scanner::GetSingleton().GetCatalogue();
		const auto refr = a_state.handle.get();
		if (!catalogue || !refr) {
			return false;
		}
		auto* root = refr->Get3D(false);
		auto* actor = refr->As<RE::Actor>();
		auto* faceNode = actor ? actor->GetFaceNodeSkinned() : nullptr;
		const auto signature = SignatureOf(root, faceNode);
		{
			std::unique_lock lock(g_lock);
			const auto it = g_states.find(a_state.handle.native_handle());
			if (it == g_states.end() || (it->second.root == root && it->second.signature == signature)) {
				return false;
			}
			LogSignatureChange(refr.get(), root, faceNode);
			// The frame's next start finds it read
			it->second.root = root;
			it->second.signature = signature;
			it->second.bDirty = false;
		}
		auto parts = Read(refr.get(), root, *catalogue);
		parts->generation = ++g_generation;
		a_state.parts.With([&](auto& a_parts) { a_parts = std::move(parts); });
		return true;
	}

	std::shared_ptr<State> FindByRoot(const RE::NiAVObject* a_root)
	{
		std::shared_lock lock(g_lookupLock);
		for (const auto& lookup : g_lookups) {
			if (lookup.root == a_root) {
				return lookup.state;
			}
		}
		return nullptr;
	}

	std::shared_ptr<State> FindByAnimationData(const void* a_animationData)
	{
		if (!a_animationData) {
			return nullptr;
		}
		std::shared_lock lock(g_lookupLock);
		for (const auto& lookup : g_lookups) {
			if (lookup.animationData == a_animationData) {
				return lookup.state;
			}
		}
		return nullptr;
	}

	std::shared_ptr<State> Get(RE::ObjectRefHandle a_refr)
	{
		std::shared_lock lock(g_lock);
		const auto it = g_states.find(a_refr.native_handle());
		return it != g_states.end() ? it->second.state : nullptr;
	}
}
