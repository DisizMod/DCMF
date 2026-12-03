#include "FaceMorph.h"

#include "ActorState.h"
#include "BodyMorph.h"
#include "Entries.h"
#include "scan/Scan.h"

namespace Apply
{
	namespace
	{
		constexpr std::size_t kUpdateDownwardPassVtableIndex = 0x2C;

		// A head is a few thousand vertices; past this the count was misread and a write would be a heap overwrite
		constexpr std::uint32_t kMaxPlausibleVertices = 200'000;

		using UpdateDownwardPass_t = void(RE::BSFaceGenNiNode*, RE::NiUpdateData&, std::uint32_t);
		UpdateDownwardPass_t* g_original = nullptr;

		// The vertex offset API's sets on face shapes, by shape: each owner's vertices and their offsets
		struct FaceOffsets
		{
			RE::FormID actor = 0;
			RE::NiPointer<RE::BSGeometry> geometry;  // held, so a shape freed and another made at its address is never taken for it
			std::map<std::string, std::vector<std::pair<std::uint32_t, RE::NiPoint3>>, std::less<>> owners;
		};
		std::mutex g_offsetLock;
		std::unordered_map<const RE::BSGeometry*, FaceOffsets> g_offsets;
		std::unordered_map<RE::FormID, std::uint32_t> g_offsetGenerations;

		using ShapeOffsets = std::unordered_map<const RE::BSGeometry*, std::vector<std::pair<std::uint32_t, RE::NiPoint3>>>;

		// Every owner's offsets on the actor's face shapes, and their generation
		std::pair<ShapeOffsets, std::uint32_t> OffsetsOf(RE::FormID a_actor)
		{
			std::pair<ShapeOffsets, std::uint32_t> out;
			std::scoped_lock lock(g_offsetLock);
			if (const auto it = g_offsetGenerations.find(a_actor); it != g_offsetGenerations.end()) {
				out.second = it->second;
			}
			for (const auto& [geometry, offsets] : g_offsets) {
				if (offsets.actor != a_actor) {
					continue;
				}
				auto& summed = out.first[geometry];
				for (const auto& [owner, set] : offsets.owners) {
					summed.insert(summed.end(), set.begin(), set.end());
				}
			}
			return out;
		}

		void ForgetOffsets(RE::FormID a_actor)
		{
			std::scoped_lock lock(g_offsetLock);
			std::erase_if(g_offsets, [&](const auto& a_entry) { return a_entry.second.actor == a_actor; });
			g_offsetGenerations.erase(a_actor);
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

		void UpdateDownwardPassHook(RE::BSFaceGenNiNode* a_node, RE::NiUpdateData& a_data, std::uint32_t a_arg2)
		{
			// TODO: temporary, for the face that gets stuck: whether the engine takes the flag we set, for the player
			auto* animation = a_node ? a_node->GetRuntimeData().animationData.get() : nullptr;
			const bool bPlayer = a_node && RE::PlayerCharacter::GetSingleton() && RE::PlayerCharacter::GetSingleton()->GetFaceNodeSkinned() == a_node;
			const bool bFlagBefore = animation && animation->unk217;
			// Vanilla runs first: lip sync, blink, look-at and dialogue emotion are its to compute
			g_original(a_node, a_data, a_arg2);
			// The player's face's flags and timers from 0x1A0 on, whenever their bytes change, to compare a stuck face with a working one
			if (bPlayer && animation) {
				static std::string last;
				const auto* bytes = reinterpret_cast<const std::uint8_t*>(animation);
				std::string now;
				for (std::size_t at = 0x1D0; at < 0x220; ++at) {
					if (at >= 0x200 && at < 0x214) {
						continue;  // the blink and look timers, which change every frame
					}
					now += std::format("{:02X}{}", bytes[at], (at & 0xF) == 0xF ? "|" : "");
				}
				// And the node's own: its flags, and whether the actor it names is the player
				const auto& node = a_node->GetRuntimeData();
				const auto owner = node.unk15C.get();
				now += std::format(" node flags {:04X}, actor {}", node.flags, owner ? (owner->IsPlayerRef() ? "player" : std::format("{:08X}", owner->GetFormID())) : std::string("none"));
				if (now != last) {
					last = now;
					logger::info("facemorph: player's face {:X} flags after update (flag before {}): {} exprOverride {} blink stage {}", reinterpret_cast<std::uintptr_t>(a_node), bFlagBefore, now, animation->exprOverride,
						static_cast<std::uint32_t>(animation->eyesBlinkingStage));
				}
			}
			if (a_node) {
				if (const auto state = ActorState::FindByAnimationData(a_node->GetRuntimeData().animationData.get())) {
					Run(Pass::kFaceNode, *state);
				}
			}
		}

		std::string Lower(std::string_view a_text)
		{
			std::string out(a_text);
			std::ranges::transform(out, out.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
			return out;
		}

		// One TRI with its deltas, read once per path and shared by every head wearing it
		std::shared_ptr<const Scan::Tri::FaceTriDeltas> LoadTri(const std::string& a_path)
		{
			static std::mutex lock;
			static std::unordered_map<std::string, std::shared_ptr<const Scan::Tri::FaceTriDeltas>> loaded;

			std::scoped_lock guard(lock);
			if (const auto it = loaded.find(a_path); it != loaded.end()) {
				return it->second;
			}

			auto tri = std::make_shared<Scan::Tri::FaceTriDeltas>();
			const auto bytes = Scan::Files::Read(a_path);
			std::string error;
			if (bytes.empty()) {
				error = "not found";
			} else if (!Scan::Tri::ReadFaceTriDeltas(bytes, *tri, error)) {
				*tri = {};
			}
			logger::info("facemorph: read {}: {} vert(s), {} morph(s){}{}", a_path, tri->vertexCount, tri->morphs.size(), error.empty() ? "" : " -- ", error);

			loaded.emplace(a_path, tri);
			return tri;
		}

		RE::BSFaceGenBaseMorphExtraData* BaseMorphOf(RE::NiAVObject* a_object)
		{
			for (std::uint16_t i = 0; i < a_object->GetExtraDataSize(); ++i) {
				if (auto* base = netimmerse_cast<RE::BSFaceGenBaseMorphExtraData*>(a_object->GetExtraDataAt(i))) {
					return base;
				}
			}
			return nullptr;
		}

		const ActorState::Part* FindPart(const ActorState::Part& a_part, std::string_view a_name)
		{
			if (a_part.bGeometry && a_part.name == a_name) {
				return &a_part;
			}
			for (const auto& child : a_part.children) {
				if (const auto* found = FindPart(child, a_name)) {
					return found;
				}
			}
			return nullptr;
		}

		// Every face shape with base morph data whose TRIs the parts tree knows, and every one with offsets
		void Bind(FaceMorphData& a_data, RE::BSFaceGenNiNode* a_face, const ActorState::Parts& a_parts, const ShapeOffsets& a_offsets)
		{
			// A base morph block already bound keeps the original read the first time: what it holds now is our last write
			std::vector<FaceMorphShape> previous;
			previous.swap(a_data.shapes);
			auto& entries = Entries::GetSingleton();

			RE::BSVisit::TraverseScenegraphGeometries(a_face, [&](RE::BSGeometry* a_geometry) {
				auto* base = BaseMorphOf(a_geometry);
				if (!base || !base->vertexData) {
					return RE::BSVisit::BSVisitControl::kContinue;
				}

				// vertexData is allocated against modelVertexCount, which the other counts need not agree with;
				// the smallest non-zero one stays inside every reading of the buffer
				std::uint32_t writable = base->modelVertexCount;
				const std::uint32_t shapeCount = a_geometry->AsTriShape() ? a_geometry->AsTriShape()->GetTrishapeRuntimeData().vertexCount : 0;
				for (const auto count : { base->vertexCount, shapeCount }) {
					if (count != 0) {
						writable = writable == 0 ? count : (std::min)(writable, count);
					}
				}
				if (writable == 0 || writable > kMaxPlausibleVertices) {
					return RE::BSVisit::BSVisitControl::kContinue;
				}

				const ActorState::Part* part = nullptr;
				for (const auto& root : a_parts.roots) {
					if ((part = FindPart(root, a_geometry->name.c_str()))) {
						break;
					}
				}
				const bool bOffsets = a_offsets.contains(a_geometry);
				if (!part && !bOffsets) {
					return RE::BSVisit::BSVisitControl::kContinue;
				}

				FaceMorphShape shape;
				shape.geometry = RE::NiPointer(a_geometry);
				shape.base = RE::NiPointer(base);
				shape.writable = writable;
				if (const auto known = std::ranges::find_if(previous, [&](const FaceMorphShape& a_shape) { return a_shape.base.get() == base && a_shape.writable == writable; }); known != previous.end()) {
					shape.original = std::move(known->original);
				} else {
					shape.original.assign(base->vertexData, base->vertexData + writable);
				}

				// Every TRI of the shape's head part, and each of its morphs the table names; the first TRI to name a morph wins
				for (const auto& tri : part ? part->tris : std::vector<ActorState::Tri>{}) {
					auto loaded = LoadTri(tri.path);
					if (loaded->vertexCount == 0) {
						continue;
					}
					// A TRI for a different mesh moves the wrong vertices
					if (loaded->vertexCount != writable) {
						continue;
					}
					for (std::uint32_t i = 0; i < loaded->morphs.size(); ++i) {
						const auto id = entries.Find(Kind::kFaceMorph, loaded->morphs[i].name);
						if (!id.IsValid()) {
							continue;
						}
						if (std::ranges::any_of(shape.morphs, [&](const auto& a_entry) { return a_entry.index == id.GetIndex(); })) {
							continue;
						}
						shape.morphs.push_back({ id.GetIndex(), loaded, i });
					}
				}
				if (shape.morphs.empty() && !bOffsets) {
					return RE::BSVisit::BSVisitControl::kContinue;
				}
				std::ranges::sort(shape.morphs, {}, &FaceMorphShape::Morph::index);

				logger::info("facemorph: bound '{}': {} vert(s), {} morph(s)", a_geometry->name.c_str(), writable, shape.morphs.size());
				a_data.shapes.push_back(std::move(shape));
				return RE::BSVisit::BSVisitControl::kContinue;
			});
		}

		// The original plus every held morph's share, then every owner's offsets, into the base morph data
		void WriteShape(FaceMorphShape& a_shape, const std::vector<NumberSample>& a_weights, const ShapeOffsets& a_offsets = {})
		{
			auto* data = a_shape.base->vertexData;
			std::memcpy(data, a_shape.original.data(), a_shape.writable * sizeof(RE::NiPoint3));

			auto weight = a_weights.begin();
			for (const auto& morph : a_shape.morphs) {
				while (weight != a_weights.end() && weight->index < morph.index) {
					++weight;
				}
				if (weight == a_weights.end()) {
					break;
				}
				if (weight->index != morph.index || weight->value == 0.f) {
					continue;
				}
				const auto& deltas = morph.tri->morphs[morph.morph].deltas;
				const auto count = (std::min)(static_cast<std::size_t>(a_shape.writable), deltas.size());
				for (std::size_t v = 0; v < count; ++v) {
					data[v].x += deltas[v].x * weight->value;
					data[v].y += deltas[v].y * weight->value;
					data[v].z += deltas[v].z * weight->value;
				}
			}
			if (const auto offsets = a_offsets.find(a_shape.geometry.get()); offsets != a_offsets.end()) {
				for (const auto& [vertex, offset] : offsets->second) {
					if (vertex < a_shape.writable) {
						data[vertex] += offset;
					}
				}
			}
		}

		bool StillAttached(const FaceMorphShape& a_shape, const RE::NiAVObject* a_face)
		{
			for (const RE::NiAVObject* at = a_shape.geometry.get(); at; at = at->parent) {
				if (at == a_face) {
					return true;
				}
			}
			return false;
		}
	}

	bool FaceMorph::Install()
	{
		REL::Relocation<std::uintptr_t> vtable{ RE::BSFaceGenNiNode::VTABLE[0] };
		const auto slot = vtable.address() + sizeof(void*) * kUpdateDownwardPassVtableIndex;
		if (*reinterpret_cast<std::uintptr_t*>(slot) == 0) {
			logger::error("facemorph: BSFaceGenNiNode vtable slot 0x{:X} is empty; nothing patched", kUpdateDownwardPassVtableIndex);
			return false;
		}
		// The engine's own in hand before the hook goes in: a job thread may call the slot the moment it is written
		g_original = *reinterpret_cast<UpdateDownwardPass_t**>(slot);
		vtable.write_vfunc(kUpdateDownwardPassVtableIndex, UpdateDownwardPassHook);
		logger::info("facemorph: hooked BSFaceGenNiNode::UpdateDownwardPass at vtable slot 0x{:X}", kUpdateDownwardPassVtableIndex);
		return true;
	}

	bool FaceMorph::IsFaceShape(RE::Actor* a_actor, RE::BSGeometry* a_shape)
	{
		auto* face = a_actor && a_shape ? a_actor->GetFaceNodeSkinned() : nullptr;
		return face && Under(a_shape, face) && BaseMorphOf(a_shape);
	}

	void FaceMorph::SetOffsets(RE::Actor* a_actor, RE::BSGeometry* a_shape, const char* a_owner, const std::uint32_t* a_vertices, const float* a_xyz, std::uint32_t a_count)
	{
		std::vector<std::pair<std::uint32_t, RE::NiPoint3>> set;
		set.reserve(a_count);
		for (std::uint32_t i = 0; i < a_count; ++i) {
			set.emplace_back(a_vertices[i], RE::NiPoint3{ a_xyz[i * 3], a_xyz[i * 3 + 1], a_xyz[i * 3 + 2] });
		}
		std::scoped_lock lock(g_offsetLock);
		auto& offsets = g_offsets[a_shape];
		offsets.actor = a_actor->GetFormID();
		offsets.geometry = RE::NiPointer(a_shape);
		if (set.empty()) {
			offsets.owners.erase(std::string(a_owner));
		} else {
			offsets.owners.insert_or_assign(std::string(a_owner), std::move(set));
		}
		if (offsets.owners.empty()) {
			g_offsets.erase(a_shape);
		}
		++g_offsetGenerations[a_actor->GetFormID()];
	}

	void FaceMorph::ClearOffsets(RE::Actor* a_actor, const char* a_owner)
	{
		std::scoped_lock lock(g_offsetLock);
		bool bAny = false;
		for (auto it = g_offsets.begin(); it != g_offsets.end();) {
			if (it->second.actor == a_actor->GetFormID() && it->second.owners.erase(std::string(a_owner)) > 0) {
				bAny = true;
			}
			it = it->second.owners.empty() ? g_offsets.erase(it) : std::next(it);
		}
		if (bAny) {
			++g_offsetGenerations[a_actor->GetFormID()];
		}
	}

	bool FaceMorph::CopyPositions(RE::Actor* a_actor, RE::BSGeometry* a_shape, float* a_outXyz, std::uint32_t a_count)
	{
		const auto state = ActorState::Get(a_actor->GetHandle());
		if (!state) {
			return false;
		}
		return state->faceMorph.With([&](FaceMorphData& a_data) {
			const auto shape = std::ranges::find_if(a_data.shapes, [&](const FaceMorphShape& a_bound) { return a_bound.geometry.get() == a_shape; });
			if (shape == a_data.shapes.end()) {
				return false;
			}
			// The original and the morphs as last written, summed again: the base itself holds the offsets too
			std::vector<RE::NiPoint3> positions = shape->original;
			auto weight = a_data.applied.begin();
			for (const auto& morph : shape->morphs) {
				while (weight != a_data.applied.end() && weight->index < morph.index) {
					++weight;
				}
				if (weight == a_data.applied.end()) {
					break;
				}
				if (weight->index != morph.index || weight->value == 0.f) {
					continue;
				}
				const auto& deltas = morph.tri->morphs[morph.morph].deltas;
				const auto count = (std::min)(positions.size(), deltas.size());
				for (std::size_t v = 0; v < count; ++v) {
					positions[v] += RE::NiPoint3{ deltas[v].x, deltas[v].y, deltas[v].z } * weight->value;
				}
			}
			const auto count = (std::min)(static_cast<std::size_t>(a_count), positions.size());
			for (std::size_t v = 0; v < count; ++v) {
				a_outXyz[v * 3] = positions[v].x;
				a_outXyz[v * 3 + 1] = positions[v].y;
				a_outXyz[v * 3 + 2] = positions[v].z;
			}
			return true;
		});
	}

	void FaceMorph::Apply(Pass, ActorState::State& a_state)
	{
		const auto refr = a_state.handle.get();
		auto* face = refr ? refr->GetFaceNodeSkinned() : nullptr;
		const auto parts = a_state.parts.With([](const auto& a_parts) { return a_parts; });
		const auto sampled = a_state.sampled.With([](const auto& a_sampled) { return a_sampled; });
		const bool bRetired = a_state.bRetired.load();

		const auto actorID = refr ? refr->GetFormID() : 0;
		if (bRetired && actorID) {
			ForgetOffsets(actorID);
		}
		const auto [offsets, offsetGeneration] = OffsetsOf(actorID);

		a_state.faceMorph.With([&](FaceMorphData& a_data) {
			const auto& weights = sampled ? sampled->numbers[static_cast<std::size_t>(Kind::kFaceMorph)] : std::vector<NumberSample>{};
			const bool bLetGo = bRetired || !face || !parts || !parts->bLoaded || (weights.empty() && offsets.empty());

			const auto reapply = [&] {
				// The engine only puts the base on the mesh when it thinks the mfg sets changed
				if (auto animation = face ? face->GetRuntimeData().animationData : nullptr) {
					animation->unk217 = true;
				}
			};

			if (bLetGo) {
				// TODO: temporary, for the face that gets stuck
				if (refr && refr->IsPlayerRef() && a_data.bWritten) {
					logger::info("facemorph: player let go: retired {}, face {}, parts {}, loaded {}, weights {}, offsets {}", bRetired, face != nullptr, parts != nullptr, parts && parts->bLoaded, weights.size(), offsets.size());
				}
				if (a_data.bWritten) {
					bool bAny = false;
					for (auto& shape : a_data.shapes) {
						if (StillAttached(shape, face)) {
							WriteShape(shape, {});
							bAny = true;
						}
					}
					if (bAny) {
						reapply();
					}
				}
				a_data = {};
				return;
			}

			// Again when the parts changed, or a shape has offsets and is not bound yet
			const bool bUnbound = std::ranges::any_of(offsets, [&](const auto& a_entry) {
				return std::ranges::none_of(a_data.shapes, [&](const FaceMorphShape& a_shape) { return a_shape.geometry.get() == a_entry.first; });
			});
			const bool bRebind = a_data.boundGeneration != parts->generation || (bUnbound && a_data.appliedOffsets != offsetGeneration);
			if (bRebind) {
				Bind(a_data, face, *parts, offsets);
				a_data.boundGeneration = parts->generation;
				a_data.applied.clear();
			}

			if (!bRebind && a_data.appliedOffsets == offsetGeneration && a_data.applied.size() == weights.size() &&
				std::equal(a_data.applied.begin(), a_data.applied.end(), weights.begin(), [](const NumberSample& a, const NumberSample& b) { return a.index == b.index && a.value == b.value; })) {
				return;
			}

			for (auto& shape : a_data.shapes) {
				WriteShape(shape, weights, offsets);
			}
			if (!a_data.shapes.empty()) {
				reapply();
			}
			// TODO: temporary, for the face that gets stuck
			if (refr && refr->IsPlayerRef()) {
				logger::info("facemorph: player written: {} weight(s), {} shape(s), rebind {}, face {:X}", weights.size(), a_data.shapes.size(), bRebind, reinterpret_cast<std::uintptr_t>(face));
			}
			if (a_data.appliedOffsets != offsetGeneration) {
				BodyMorph::FaceWritten(actorID);
			}
			a_data.applied = weights;
			a_data.appliedOffsets = offsetGeneration;
			a_data.bWritten = true;
		});
	}
}
