#include "Overlay.h"
#include "DynamicData.h"

#include "ActorState.h"
#include "BodyTypes.h"
#include "Entries.h"
#include "ModRegistry.h"
#include "OverlayTransform.h"
#include "RegisteredMods.h"
#include "Resources.h"
#include "Settings.h"
#include "Skin.h"

namespace Apply
{
	namespace
	{
		constexpr auto kNodePrefix = Overlay::kNodePrefix;

		RE::BSLightingShaderProperty* ShaderOf(RE::BSGeometry* a_geometry)
		{
			auto& runtime = a_geometry->GetGeometryRuntimeData();
			return runtime.shaderProperty ? netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.shaderProperty.get()) : nullptr;
		}

		RE::BSLightingShaderMaterialBase* MaterialOf(RE::BSGeometry* a_geometry)
		{
			auto* shader = ShaderOf(a_geometry);
			return shader ? static_cast<RE::BSLightingShaderMaterialBase*>(shader->material) : nullptr;
		}

		// A shape that takes the actor's skin tone, by its own material or by a tint map
		bool IsSkinTone(RE::BSGeometry* a_geometry, RE::BSLightingShaderMaterialBase* a_material)
		{
			return a_material->GetFeature() == RE::BSShaderMaterial::Feature::kFaceGenRGBTint || Skin::TintMappedTone(a_geometry);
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

		// The actor's own 3D, third or first person, that holds the object; none when it was taken out
		RE::NiAVObject* ActorRootOf(RE::Actor* a_actor, const RE::NiAVObject* a_object)
		{
			for (auto* root : { a_actor->Get3D(false), a_actor->Get3D(true) }) {
				if (root && Under(a_object, root)) {
					return root;
				}
			}
			return nullptr;
		}

		std::string_view NameOf(const RE::NiAVObject* a_object)
		{
			return a_object && a_object->name.c_str() ? a_object->name.c_str() : ""sv;
		}

		// RaceMenu's overlays and ours draw with the skin's shader too, and are not skin to build on
		bool IsOverlayName(std::string_view a_name)
		{
			return a_name.find("[Ovl") != std::string_view::npos || a_name.find("[SOvl") != std::string_view::npos || a_name.starts_with(kNodePrefix);
		}

		std::mutex g_orderLock;  // the menu sets the order, the main thread reads it

		// Blended passes draw in traversal order: NPC Root's overlays put in the draw order, RaceMenu's at its place
		// and kept in their own order, ours at their slots', anything unnamed last; the other children stay where they are
		void Sort(const OverlayData& a_data, const std::vector<std::string>& a_order)
		{
			const auto rankOf = [&](std::string_view a_name) { return static_cast<std::size_t>(std::ranges::find(a_order, a_name) - a_order.begin()); };
			const auto raceMenu = rankOf(Overlay::kRaceMenu);
			auto& entries = Entries::GetSingleton();
			std::vector<RE::NiNode*> parents;
			for (const auto& layer : a_data.layers) {
				if (layer.clone && layer.clone->parent && !std::ranges::contains(parents, layer.clone->parent)) {
					parents.push_back(layer.clone->parent);
				}
			}
			for (auto* parent : parents) {
				auto& children = parent->GetChildren();
				std::vector<std::size_t> at;
				std::vector<std::pair<std::size_t, RE::NiPointer<RE::NiAVObject>>> overlays;
				for (std::size_t i = 0; i < children.capacity(); ++i) {  // capacity: every slot, nulls included
					auto* child = children[i].get();
					const auto name = NameOf(child);
					if (!child || !IsOverlayName(name)) {
						continue;
					}
					std::size_t rank = a_order.size();
					if (!name.starts_with(kNodePrefix)) {
						rank = raceMenu;
					} else if (const auto layer = std::ranges::find(a_data.layers, child, [](const OverlayLayer& a_layer) { return a_layer.clone.get(); }); layer != a_data.layers.end()) {
						rank = rankOf(entries.Get({ Kind::kOverlay, layer->slot }).name);
					}
					at.push_back(i);
					overlays.emplace_back(rank, RE::NiPointer(child));
				}
				std::ranges::stable_sort(overlays, {}, &std::pair<std::size_t, RE::NiPointer<RE::NiAVObject>>::first);
				for (std::size_t k = 0; k < at.size(); ++k) {
					if (children[at[k]].get() != overlays[k].second.get()) {
						children[at[k]] = overlays[k].second;
					}
					// DetachChild goes by the child's own index, so it must follow the move
					overlays[k].second->parentIndex = static_cast<std::uint32_t>(at[k]);
				}
			}
		}

		// The overlay of the name, when it is on, among every mod's overlays of the slot's name
		Overlays::Item* ItemNamed(Overlays::Slot* a_slot, std::string_view a_name)
		{
			Overlays::Item* found = nullptr;
			Overlays::ForEachItem(a_slot->GetName(), [&](Overlays::Slot&, std::string_view, Overlays::Item& a_item) {
				if (!a_item.bDisabled && a_item.name == a_name) {
					found = &a_item;
					return false;
				}
				return true;
			});
			return found;
		}

		// The actor's layout for a part; hands and feet are painted for the body's
		std::string UvFor(RE::Actor* a_actor, Scan::SkinPart a_part)
		{
			auto* base = a_actor->GetActorBase();
			const bool bFemale = base && base->GetSex() == RE::SEX::kFemale;
			const bool bHead = a_part == Scan::SkinPart::kHead;
			const auto path = bHead ? BodyTypes::HeadPathOf(a_actor) : BodyTypes::BodyPathOf(a_actor);
			return BodyTypes::UvOf(bHead ? Scan::SkinPart::kHead : Scan::SkinPart::kBody, path, bFemale);
		}

		// The item's texture for the actor's layout on the slot's part
		const Overlays::Texture* TextureFor(RE::Actor* a_actor, Overlays::Slot* a_slot, Overlays::Item* a_item)
		{
			const auto* texture = a_item->FindTexture(UvFor(a_actor, a_slot->GetPart()));
			return texture && texture->bEnabled && !texture->diffuse.empty() ? texture : nullptr;
		}

		// Where a texture is, loose or in an archive, relative to Data/Textures; empty when nowhere
		std::string ResolveTexture(std::string_view a_path)
		{
			std::string relative(a_path);
			std::ranges::replace(relative, '/', '\\');
			if (relative.size() > 9 && _strnicmp(relative.c_str(), "textures\\", 9) == 0) {
				relative.erase(0, 9);
			}
			RE::BSResourceNiBinaryStream stream(std::format("textures\\{}", relative));
			return stream.good() ? relative : std::string{};
		}

		RE::BIPED_OBJECT BipedSlotOf(Scan::SkinPart a_part)
		{
			switch (a_part) {
			case Scan::SkinPart::kHands:
				return RE::BIPED_OBJECT::kHands;
			case Scan::SkinPart::kFeet:
				return RE::BIPED_OBJECT::kFeet;
			case Scan::SkinPart::kPenis:
				return RE::BIPED_OBJECT::kModPelvisSecondary;
			default:
				return RE::BIPED_OBJECT::kBody;
			}
		}

		// The skin to build on. Head: the largest dynamic shape under the face node drawing with the FaceGen
		// shader. Else the largest skinned shape drawing with FaceGenRGBTint under what the part's biped slot
		// holds; an empty slot, the body being re-equipped, means wait
		RE::BSGeometry* FindSkin(RE::Actor* a_actor, Scan::SkinPart a_part)
		{
			auto* faceNode = a_actor->GetFaceNodeSkinned();
			if (a_part == Scan::SkinPart::kHead) {
				if (!faceNode) {
					return nullptr;
				}
				RE::BSGeometry* best = nullptr;
				std::uint32_t bestSize = 0;
				for (const auto& child : faceNode->GetChildren()) {
					auto* dynamic = child ? child->AsDynamicTriShape() : nullptr;
					if (!dynamic || IsOverlayName(NameOf(child.get()))) {
						continue;
					}
					auto* material = MaterialOf(dynamic);
					if (!material || material->GetFeature() != RE::BSShaderMaterial::Feature::kFaceGen) {
						continue;
					}
					const auto size = dynamic->GetDynamicTrishapeRuntimeData().dataSize;
					if (size > bestSize) {
						best = dynamic;
						bestSize = size;
					}
				}
				return best;
			}

			RE::BSGeometry* found = nullptr;
			std::uint32_t foundVertices = 0;
			const auto visit = [&](auto& a_self, RE::NiAVObject* a_object) -> void {
				if (!a_object || a_object == faceNode) {
					return;
				}
				if (auto* geometry = a_object->AsGeometry()) {
					if (IsOverlayName(NameOf(a_object))) {
						return;
					}
					auto* material = MaterialOf(geometry);
					if (!material || !geometry->GetGeometryRuntimeData().skinInstance || !IsSkinTone(geometry, material)) {
						return;
					}
					auto* triShape = geometry->AsTriShape();
					const auto vertices = triShape ? triShape->GetTrishapeRuntimeData().vertexCount : 0;
					if (!found || vertices > foundVertices) {
						found = geometry;
						foundVertices = vertices;
					}
					return;
				}
				if (auto* node = a_object->AsNode()) {
					for (const auto& child : node->GetChildren()) {
						a_self(a_self, child.get());
					}
				}
			};
			if (const auto& biped = a_actor->GetCurrentBiped()) {
				visit(visit, biped->objects[BipedSlotOf(a_part)].partClone.get());
			}
			return found;
		}

		std::string DiffusePathOf(RE::BSGeometry* a_geometry)
		{
			auto* material = MaterialOf(a_geometry);
			const char* path = material && material->textureSet ? material->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr;
			std::string out = path ? path : "";
			std::ranges::replace(out, '/', '\\');
			std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			if (out.starts_with("data\\")) {
				out.erase(0, 5);
			}
			if (out.starts_with("textures\\")) {
				out.erase(0, 9);
			}
			return out;
		}

		// Skinned FaceGenRGBTint pieces beside the part's skin, in any slot, with its diffuse (so its UVs): a skin piece in an armor belongs
		// to the part whose texture it wears; another part's own skin, a_others, stays that part's
		std::vector<RE::BSGeometry*> ExtraSkins(RE::Actor* a_actor, RE::BSGeometry* a_skin, const std::vector<RE::BSGeometry*>& a_others)
		{
			std::vector<RE::BSGeometry*> found;
			const auto diffuse = DiffusePathOf(a_skin);
			const auto& biped = a_actor->GetCurrentBiped();
			if (diffuse.empty() || !biped) {
				return found;
			}
			auto* faceNode = a_actor->GetFaceNodeSkinned();
			std::vector<RE::NiAVObject*> visited;
			const auto visit = [&](auto& a_self, RE::NiAVObject* a_object) -> void {
				if (!a_object || a_object == faceNode) {
					return;
				}
				if (auto* geometry = a_object->AsGeometry()) {
					auto* material = MaterialOf(geometry);
					if (geometry != a_skin && !IsOverlayName(NameOf(a_object)) && material && geometry->GetGeometryRuntimeData().skinInstance &&
						IsSkinTone(geometry, material) && DiffusePathOf(geometry) == diffuse && !std::ranges::contains(a_others, geometry) && !std::ranges::contains(found, geometry)) {
						found.push_back(geometry);
					}
					return;
				}
				if (auto* node = a_object->AsNode()) {
					for (const auto& child : node->GetChildren()) {
						a_self(a_self, child.get());
					}
				}
			};
			// An addon over several slots is the same clone in each
			for (const auto& object : biped->objects) {
				auto* clone = object.partClone.get();
				if (clone && !std::ranges::contains(visited, clone)) {
					visited.push_back(clone);
					visit(visit, clone);
				}
			}
			return found;
		}

		// An alpha property from nothing, the engine having no constructor to call: source alpha over inverse
		// source alpha, test greater than zero, RaceMenu's overlay defaults
		RE::NiAlphaProperty* MakeAlpha()
		{
			auto* alpha = static_cast<RE::NiAlphaProperty*>(RE::malloc(sizeof(RE::NiAlphaProperty)));
			if (!alpha) {
				return nullptr;
			}
			std::memset(static_cast<void*>(alpha), 0, sizeof(RE::NiAlphaProperty));
			if (!SKSE::stl::emplace_vtable(alpha)) {
				RE::free(alpha);
				return nullptr;
			}
			using Fn = RE::NiAlphaProperty::AlphaFunction;
			alpha->alphaFlags = static_cast<std::uint16_t>(1 | (static_cast<int>(Fn::kSrcAlpha) << 1) | (static_cast<int>(Fn::kInvSrcAlpha) << 5) | 0x200 | (4 << 10));
			alpha->alphaThreshold = 0;
			return alpha;
		}

		// A face clone drawing from the skin's own block: one more owner of it, the clone's own let go; the error says why not
		bool Share(OverlayLayer& a_layer, std::string& a_error)
		{
			auto* clone = a_layer.clone ? a_layer.clone->AsDynamicTriShape() : nullptr;
			auto* skin = a_layer.skin ? a_layer.skin->AsDynamicTriShape() : nullptr;
			if (!clone || !skin) {
				a_error = "the face's clone is not a dynamic shape";
				return false;
			}
			if (!DynamicData::IsInstalled()) {
				a_error = "the face's vertex blocks are not counted on this runtime";
				return false;
			}
			auto& to = clone->GetDynamicTrishapeRuntimeData();
			auto& from = skin->GetDynamicTrishapeRuntimeData();
			if (to.dataSize != from.dataSize) {
				a_error = std::format("the clone's vertex block is {} bytes, the face's {}", to.dataSize, from.dataSize);
				return false;
			}
			if (!DynamicData::Retain(from.dynamicData)) {
				a_error = "the face's vertex block is not one the hooks counted";
				return false;
			}
			from.lock.Lock();
			to.lock.Lock();
			void* own = to.dynamicData;
			to.dynamicData = from.dynamicData;
			to.frameCount = from.frameCount;
			to.unk178 = from.unk178;
			to.lock.Unlock();
			from.lock.Unlock();
			DynamicData::Release(own);
			// TODO: temporary, for the face that gets stuck
			logger::info("overlay: '{}' shares the face '{}''s vertex block {:X} ({} bytes), its own {:X} let go", a_layer.item, NameOf(skin), reinterpret_cast<std::uintptr_t>(from.dynamicData), from.dataSize, reinterpret_cast<std::uintptr_t>(own));
			return true;
		}

		void TearDown(OverlayLayer& a_layer);

		// Clones the skin and builds the rest; the error says why not
		bool Build(OverlayLayer& a_layer, RE::Actor* a_actor, Scan::SkinPart a_part, const Overlays::Texture& a_texture, RE::BSGeometry* a_skin, std::string& a_error)
		{
			auto* skin = a_skin;
			if (!skin || !skin->parent) {
				a_error = std::format("nothing in the {} slot to build on yet", Scan::SkinPartName(a_part));
				return false;
			}
			// Under the skeleton's NPC Root beside RaceMenu's overlays, so one blended list draws both in child order
			auto* top = ActorRootOf(a_actor, skin);
			auto* npcRoot = top ? top->GetObjectByName("NPC Root [Root]"sv) : nullptr;
			auto* parent = npcRoot ? npcRoot->AsNode() : nullptr;
			if (!parent) {
				a_error = std::format("skin '{}''s actor 3D '{}' has no 'NPC Root [Root]' node", NameOf(skin), NameOf(top));
				return false;
			}
			auto* skinShader = ShaderOf(skin);
			auto* skinMaterial = MaterialOf(skin);
			if (!skinShader || !skinMaterial) {
				a_error = std::format("skin '{}' has no lighting shader", NameOf(skin));
				return false;
			}
			// A "provider:<name>" texture is asked of that plugin; a file is looked for
			const auto diffuseProvider = Resources::ProviderOf(a_texture.diffuse);
			const auto normalProvider = Resources::ProviderOf(a_texture.normal);
			const auto diffuse = diffuseProvider.empty() ? ResolveTexture(a_texture.diffuse) : std::string{};
			if (diffuseProvider.empty() && diffuse.empty()) {
				a_error = std::format("texture not found, loose or in an archive: '{}'", a_texture.diffuse);
				return false;
			}
			const auto normal = a_texture.normal.empty() || !normalProvider.empty() ? std::string{} : ResolveTexture(a_texture.normal);
			if (!a_texture.normal.empty() && normalProvider.empty() && normal.empty()) {
				a_error = std::format("normal map not found: '{}'", a_texture.normal);
				return false;
			}
			using T = RE::BSTextureSet::Texture;
			const auto part = Scan::SkinPartName(a_part);
			const auto uv = UvFor(a_actor, a_part);
			RE::NiPointer<RE::NiSourceTexture> providedDiffuse, providedNormal;
			if (!diffuseProvider.empty()) {
				a_layer.diffuseGeneration = Resources::TextureGeneration(diffuseProvider, a_actor->GetFormID());
				providedDiffuse = Resources::ProvidedTexture(diffuseProvider, a_actor, part, uv, skin, nullptr, 0, a_error);
				if (!providedDiffuse) {
					return false;
				}
			}
			if (!normalProvider.empty()) {
				a_layer.normalGeneration = Resources::TextureGeneration(normalProvider, a_actor->GetFormID());
				providedNormal = Resources::ProvidedTexture(normalProvider, a_actor, part, uv, skin, nullptr, 0, a_error);
				if (!providedNormal) {
					return false;
				}
			}

			auto* cloned = skin->Clone();
			auto* clone = cloned ? cloned->AsGeometry() : nullptr;
			if (!clone) {
				a_error = std::format("cloning skin '{}' gave no geometry", NameOf(skin));
				return false;
			}
			clone->name = std::format("{}{}.{}", kNodePrefix, a_layer.slot, a_layer.item);

			// The skin's extra data came along and none of it is about us; Mu Dynamic NormalMap is asked to leave the clone out
			while (clone->GetExtraDataSize() > 0) {
				clone->RemoveExtraDataAt(0);
			}
			if (auto* leaveOut = RE::NiIntegerExtraData::Create("NoDynamicNormalMap", 1)) {
				clone->AddExtraData(leaveOut);
			}

			// The skin instance is the skin's own: whatever reshapes the body swaps the partition there, and a clone of it would keep the old shape
			clone->GetGeometryRuntimeData().skinInstance = skin->GetGeometryRuntimeData().skinInstance;

			// A copy of the skin's own shader: one created from nothing is never drawn on AE
			auto* copied = skinShader->Clone();
			auto* shader = copied ? netimmerse_cast<RE::BSLightingShaderProperty*>(copied) : nullptr;
			if (!shader) {
				a_error = std::format("could not copy skin '{}''s shader", NameOf(skin));
				return false;
			}
			// The emissive colour is a pointer to something shared; one of this layer's own
			if (auto* colour = static_cast<RE::NiColor*>(RE::malloc(sizeof(RE::NiColor)))) {
				*colour = RE::NiColor{ 0.f, 0.f, 0.f };
				shader->emissiveColor = colour;
			}
			// What the geometry is comes from the skin; what an overlay is, blended and not a decal as RaceMenu's, is ours
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag8;
			for (const auto flag : { Flag::kSkinned, Flag::kModelSpaceNormals, Flag::kVertexColors, Flag::kVertexAlpha, Flag::kSpecular, Flag::kReceiveShadows, Flag::kCastShadows, Flag::kZBufferTest, Flag::kRemappableTextures }) {
				shader->SetFlags(flag, skinShader->flags.any(static_cast<RE::BSShaderProperty::EShaderPropertyFlag>(std::uint64_t{ 1 } << static_cast<std::uint8_t>(flag))));
			}
			shader->SetFlags(Flag::kDecal, false);
			shader->SetFlags(Flag::kDynamicDecal, false);
			shader->SetFlags(Flag::kOwnEmit, true);
			shader->SetFlags(Flag::kFaceGenRGBTint, true);
			shader->SetFlags(Flag::kFace, false);  // a skin a tint map drew as a face carries it
			shader->SetFlags(Flag::kZBufferWrite, true);
			shader->SetFlags(Flag::kAssumeShadowmask, true);  // without it a blended pass misses shadow-casting lights

			// Tintable and lit like the skin; SetMaterial copies, so the shader's own is what gets the textures
			auto* material = RE::BSLightingShaderMaterialBase::CreateMaterial(RE::BSShaderMaterial::Feature::kFaceGenRGBTint);
			material->CopyBaseMembers(skinMaterial);
			material->materialAlpha = 0.f;  // nothing until the first write
			shader->SetMaterial(material, true);
			// CreateMaterial takes it from the thread's scrap heap, so it goes back there
			material->~BSLightingShaderMaterialBase();
			RE::MemoryManager::GetSingleton()->GetThreadScrapHeap()->Deallocate(material);
			auto* live = static_cast<RE::BSLightingShaderMaterialBase*>(shader->material);
			if (!live) {
				a_error = "the shader took no material";
				return false;
			}

			// Our diffuse over the skin's other maps, loaded before the material is given them; a provided map keeps the
			// skin's path in the set and is put in after
			auto textures = RE::NiPointer<RE::BSTextureSet>{ RE::BSShaderTextureSet::Create() };
			if (skinMaterial->textureSet) {
				for (std::uint32_t i = 1; i < static_cast<std::uint32_t>(T::kTotal); ++i) {
					if (const auto* path = skinMaterial->textureSet->GetTexturePath(static_cast<T>(i))) {
						textures->SetTexturePath(static_cast<T>(i), path);
					}
				}
			}
			if (!diffuse.empty()) {
				textures->SetTexturePath(T::kDiffuse, diffuse.c_str());
			} else if (const auto* path = skinMaterial->textureSet ? skinMaterial->textureSet->GetTexturePath(T::kDiffuse) : nullptr) {
				textures->SetTexturePath(T::kDiffuse, path);
			}
			if (!normal.empty()) {
				textures->SetTexturePath(T::kNormal, normal.c_str());
			}
			RE::NiPointer<RE::NiSourceTexture> diffuseTexture, normalTexture;
			textures->SetTexture(T::kDiffuse, diffuseTexture);
			textures->SetTexture(T::kNormal, normalTexture);
			if (providedDiffuse) {
				diffuseTexture = providedDiffuse;
			}
			if (providedNormal) {
				normalTexture = providedNormal;
			}
			if (!diffuseTexture || !normalTexture) {
				a_error = std::format("could not load the textures (diffuse {}, normal {})", diffuseTexture ? "ok" : "missing", normalTexture ? "ok" : "missing");
				return false;
			}
			live->diffuseTexture = diffuseTexture;
			live->normalTexture = normalTexture;
			live->textureSet = textures;

			auto* alpha = MakeAlpha();
			if (!alpha) {
				a_error = "could not make an alpha property";
				return false;
			}
			auto& runtime = clone->GetGeometryRuntimeData();
			runtime.shaderProperty.reset(shader);
			runtime.alphaProperty.reset(alpha);
			shader->SetupGeometry(clone);
			shader->FinishSetupGeometry(clone);

			// Appended; Sort puts it at its place in the draw order
			parent->AttachChild(clone, false);

			a_layer.clone = RE::NiPointer(clone);
			a_layer.skin = RE::NiPointer(skin);
			a_layer.bOwnNormal = !normal.empty() || providedNormal;
			a_layer.diffuseProvider = diffuseProvider;
			a_layer.normalProvider = normalProvider;
			// The face's vertices move every frame: a clone of a dynamic face draws from its block, or is not drawn
			if (skin->AsDynamicTriShape()) {
				if (!Share(a_layer, a_error)) {
					TearDown(a_layer);
					return false;
				}
				a_layer.bShares = true;
			}
			return true;
		}

		// Takes the clone off: the skin instance is the skin's, not ours to take down
		void TearDown(OverlayLayer& a_layer)
		{
			if (a_layer.clone) {
				// TODO: temporary, for the face that gets stuck
				if (auto* dynamic = a_layer.clone->AsDynamicTriShape()) {
					auto* face = a_layer.skin ? a_layer.skin->AsDynamicTriShape() : nullptr;
					logger::info("overlay: '{}' torn down, its block {:X}, the face's {:X}, clone refs {}", a_layer.item, reinterpret_cast<std::uintptr_t>(dynamic->GetDynamicTrishapeRuntimeData().dynamicData),
						face ? reinterpret_cast<std::uintptr_t>(face->GetDynamicTrishapeRuntimeData().dynamicData) : 0, a_layer.clone->GetRefCount());
				}
				a_layer.clone->GetGeometryRuntimeData().skinInstance = nullptr;
				if (auto* parent = a_layer.clone->parent) {
					parent->DetachChild2(a_layer.clone.get());
				}
			}
			a_layer.clone.reset();
			a_layer.skin.reset();
		}

		// Provided textures whose provider was invalidated since: asked again; false when one has none now
		bool Refresh(OverlayLayer& a_layer, RE::Actor* a_actor, Scan::SkinPart a_part)
		{
			auto* material = MaterialOf(a_layer.clone.get());
			if (!material) {
				return true;
			}
			const auto refresh = [&](const std::string& a_provider, std::uint64_t& a_generation, RE::NiPointer<RE::NiSourceTexture>& a_into) {
				if (a_provider.empty()) {
					return true;
				}
				const auto generation = Resources::TextureGeneration(a_provider, a_actor->GetFormID());
				if (generation == a_generation) {
					return true;
				}
				a_generation = generation;
				std::string error;
				auto texture = Resources::ProvidedTexture(a_provider, a_actor, Scan::SkinPartName(a_part), UvFor(a_actor, a_part), a_layer.skin.get(), nullptr, 0, error);
				if (!texture) {
					logger::info("overlay: {:08X} '{}': {}; built again once it has one", a_actor->GetFormID(), a_layer.item, error);
					return false;
				}
				// TODO: temporary, for the tan that goes missing in game
				logger::info("overlay: {:08X} '{}': provider '{}' texture {} at generation {}", a_actor->GetFormID(), a_layer.item, a_provider, a_into.get() == texture.get() ? "kept" : "replaced", generation);
				a_into = texture;
				return true;
			};
			return refresh(a_layer.diffuseProvider, a_layer.diffuseGeneration, material->diffuseTexture) &&
			       refresh(a_layer.normalProvider, a_layer.normalGeneration, material->normalTexture);
		}

		const NumberSample* NumberAt(const std::vector<NumberSample>& a_samples, std::uint32_t a_index)
		{
			const auto it = std::ranges::find(a_samples, a_index, &NumberSample::index);
			return it != a_samples.end() ? &*it : nullptr;
		}

		const ColourSample* ColourAt(const std::vector<ColourSample>& a_samples, std::uint32_t a_index)
		{
			const auto it = std::ranges::find(a_samples, a_index, &ColourSample::index);
			return it != a_samples.end() ? &*it : nullptr;
		}

		// This frame's values onto the clone's material; the normal follows the skin's, which Mu Dynamic NormalMap rebakes
		void Write(OverlayLayer& a_layer, const std::vector<NumberSample>& a_numbers, const std::vector<ColourSample>& a_colours)
		{
			auto* shader = ShaderOf(a_layer.clone.get());
			auto* material = shader ? static_cast<RE::BSLightingShaderMaterialBase*>(shader->material) : nullptr;
			if (!material) {
				return;
			}
			if (auto* skinMaterial = MaterialOf(a_layer.skin.get()); !a_layer.bOwnNormal && skinMaterial && skinMaterial->normalTexture.get() != material->normalTexture.get()) {
				material->normalTexture = skinMaterial->normalTexture;
			}
			const auto* alpha = NumberAt(a_numbers, a_layer.alpha);
			const auto* tint = ColourAt(a_colours, a_layer.tint);
			const auto* glow = ColourAt(a_colours, a_layer.glow);
			const auto* glowStrength = NumberAt(a_numbers, a_layer.glowStrength);
			material->materialAlpha = alpha ? std::clamp(alpha->value, 0.f, 1.f) : 1.f;
			static_cast<RE::BSLightingShaderMaterialFacegenTint*>(material)->tintColor = tint ? RE::NiColor{ tint->red, tint->green, tint->blue } : RE::NiColor{ 1.f, 1.f, 1.f };
			if (shader->emissiveColor) {
				*shader->emissiveColor = glow ? RE::NiColor{ glow->red, glow->green, glow->blue } : RE::NiColor{ 0.f, 0.f, 0.f };
			}
			shader->emissiveMult = glowStrength ? glowStrength->value : 1.f;
			const auto valueOf = [&](std::uint32_t a_index) {
				const auto* sample = NumberAt(a_numbers, a_index);
				return sample ? sample->value : 0.f;
			};
			const auto* progress = NumberAt(a_numbers, a_layer.revealProgress);
			const auto* scale = NumberAt(a_numbers, a_layer.scale);
			OverlayTransform::Write(a_layer, static_cast<std::uint32_t>((std::max)(valueOf(a_layer.target), 0.f)), valueOf(a_layer.rotation), valueOf(a_layer.offsetX), valueOf(a_layer.offsetY), scale ? scale->value : 1.f,
				static_cast<std::uint32_t>((std::max)(valueOf(a_layer.revealType), 0.f)), progress ? progress->value : 1.f);
		}

		// The providers the layers draw from told who started or stopped drawing them, and updated for an actor drawing them
		void TellProviders(OverlayData& a_data, RE::Actor* a_actor)
		{
			std::vector<std::string> using_;
			if (a_actor) {
				for (const auto& layer : a_data.layers) {
					for (const auto* provider : { &layer.diffuseProvider, &layer.normalProvider }) {
						if (!provider->empty() && !std::ranges::contains(using_, *provider)) {
							using_.push_back(*provider);
						}
					}
				}
			}
			const auto id = a_actor ? a_actor->GetFormID() : a_data.actor;
			for (const auto& provider : a_data.providers) {
				if (!std::ranges::contains(using_, provider) || id != a_data.actor) {
					Resources::ProviderUsing(provider, a_data.actor, false);
				}
			}
			const auto now = std::chrono::steady_clock::now();
			for (const auto& provider : using_) {
				const bool bNew = !std::ranges::contains(a_data.providers, provider) || id != a_data.actor;
				if (bNew) {
					Resources::ProviderUsing(provider, id, true);
				}
				Resources::ProviderUpdate(provider, a_actor, bNew ? 0.f : std::chrono::duration<float>(now - a_data.lastUpdate).count());
			}
			a_data.providers = std::move(using_);
			a_data.actor = id;
			a_data.lastUpdate = now;
		}
	}

	std::vector<Overlay::Provided> Overlay::ProvidedTextures(ActorState::State& a_state)
	{
		std::vector<Provided> out;
		const auto refr = a_state.handle.get();
		auto* actor = refr ? refr->As<RE::Actor>() : nullptr;
		auto& entries = Entries::GetSingleton();
		a_state.overlay.With([&](OverlayData& a_data) {
			for (const auto& layer : a_data.layers) {
				auto* material = MaterialOf(layer.clone.get());
				auto* slot = Overlays::SlotNamed(entries.Get({ Kind::kOverlay, layer.slot }).name);
				if (!material || !slot || !actor) {
					continue;
				}
				const auto label = std::format("{} on {}", layer.item, NameOf(layer.skin.get()));
				const auto part = slot->GetPart();
				for (const auto& [provider, texture] : { std::pair{ &layer.diffuseProvider, material->diffuseTexture }, std::pair{ &layer.normalProvider, material->normalTexture } }) {
					if (!provider->empty() && texture && !std::ranges::any_of(out, [&](const Provided& a_seen) { return a_seen.texture == texture; })) {
						out.push_back({ *provider, label, texture, part, UvFor(actor, part) });
					}
				}
			}
		});
		return out;
	}

	std::vector<Overlay::Moved> Overlay::MovedSurfaces(ActorState::State& a_state)
	{
		std::vector<Moved> out;
		a_state.overlay.With([&](OverlayData& a_data) {
			for (const auto& layer : a_data.layers) {
				if (auto* view = OverlayTransform::SurfaceOf(layer)) {
					out.push_back({ std::format("{} on {}", layer.item, NameOf(layer.skin.get())), view, OverlayTransform::DebugOf(layer) });
				}
			}
		});
		return out;
	}

	void Overlay::Apply(Pass a_pass, ActorState::State& a_state)
	{
		const auto refr = a_state.handle.get();
		auto* actor = refr ? refr->As<RE::Actor>() : nullptr;
		auto* root = actor ? actor->Get3D(false) : nullptr;

		if (a_pass == Pass::kFaceNode) {
			a_state.overlay.With([&](OverlayData& a_data) {
				for (auto& layer : a_data.layers) {
					// The skin given a new block, its old one kept alive by our count: shared again
					if (layer.bShares) {
						auto* clone = layer.clone ? layer.clone->AsDynamicTriShape() : nullptr;
						auto* skin = layer.skin ? layer.skin->AsDynamicTriShape() : nullptr;
						// TODO: temporary, for the face that gets stuck: the face's and the clone's block and frame count, every two seconds
						static auto lastLog = std::chrono::steady_clock::now();
						if (actor && actor->IsPlayerRef() && clone && skin && std::chrono::steady_clock::now() - lastLog > std::chrono::seconds(2)) {
							lastLog = std::chrono::steady_clock::now();
							const auto& c = clone->GetDynamicTrishapeRuntimeData();
							const auto& s = skin->GetDynamicTrishapeRuntimeData();
							logger::info("overlay: player '{}': face block {:X} frame {} unk178 {}, clone block {:X} frame {} unk178 {}, clone hidden {}", layer.item, reinterpret_cast<std::uintptr_t>(s.dynamicData), s.frameCount, s.unk178,
								reinterpret_cast<std::uintptr_t>(c.dynamicData), c.frameCount, c.unk178, clone->GetFlags().any(RE::NiAVObject::Flag::kHidden));
						}
						if (clone && skin && clone->GetDynamicTrishapeRuntimeData().dynamicData != skin->GetDynamicTrishapeRuntimeData().dynamicData) {
							// TODO: temporary, for the face that gets stuck
							logger::info("overlay: {:08X} '{}': the face's vertex block moved {:X} -> {:X}; sharing again", actor ? actor->GetFormID() : 0, layer.item,
								reinterpret_cast<std::uintptr_t>(clone->GetDynamicTrishapeRuntimeData().dynamicData), reinterpret_cast<std::uintptr_t>(skin->GetDynamicTrishapeRuntimeData().dynamicData));
							std::string error;
							layer.bShares = Share(layer, error);
							if (!layer.bShares) {
								logger::error("overlay: {:08X} '{}': the face's new vertex block could not be shared: {}", actor ? actor->GetFormID() : 0, layer.item, error);
							}
						}
					}
				}
			});
			return;
		}

		const auto parts = a_state.parts.With([](const auto& a_parts) { return a_parts; });
		const auto sampled = a_state.sampled.With([](const auto& a_sampled) { return a_sampled; });
		const bool bRetired = a_state.bRetired.load();
		auto& entries = Entries::GetSingleton();

		a_state.overlay.With([&](OverlayData& a_data) {
			const auto& picks = sampled ? sampled->texts[static_cast<std::size_t>(Kind::kOverlay)] : std::vector<TextSample>{};
			const auto& numbers = sampled ? sampled->numbers[static_cast<std::size_t>(Kind::kOverlay)] : std::vector<NumberSample>{};
			const auto& colours = sampled ? sampled->colours[static_cast<std::size_t>(Kind::kOverlay)] : std::vector<ColourSample>{};
			const bool bLetGo = bRetired || !root || !parts || !parts->bLoaded || picks.empty();
			const bool bRebind = !bLetGo && a_data.boundGeneration != parts->generation;

			// Everything off: the actor is going, or nothing is picked
			if (bLetGo) {
				// TODO: temporary, for the tan that goes missing in game
				if (!a_data.layers.empty()) {
					logger::info("overlay: {:08X} all {} layer(s) off: retired {}, root {}, parts {}, loaded {}, picks {}", actor ? actor->GetFormID() : 0, a_data.layers.size(), bRetired, root != nullptr, parts != nullptr, parts && parts->bLoaded, picks.size());
				}
				for (auto& layer : a_data.layers) {
					if (layer.clone && Under(layer.clone.get(), root)) {
						TearDown(layer);
					}
				}
				TellProviders(a_data, nullptr);
				a_data = {};
				return;
			}
			// A rebuilt 3D: a layer whose skin stayed stays, one whose skin left comes off below, and the skins it added are built
			if (bRebind) {
				a_data.waiting.clear();
				a_data.boundGeneration = parts->generation;
			}

			// A layer whose pick went, or changed, comes off
			std::erase_if(a_data.layers, [&](OverlayLayer& a_layer) {
				const auto pick = std::ranges::find(picks, a_layer.slot, &TextSample::index);
				if (pick != picks.end() && pick->value == a_layer.item) {
					return false;
				}
				logger::info("overlay: {:08X} '{}' off: its pick went or changed", actor ? actor->GetFormID() : 0, a_layer.item);  // TODO: temporary
				TearDown(a_layer);
				return true;
			});

			// A skin taken out of the 3D, as an armor piece unequipped, takes its layer off; built again on the skin that replaced it
			std::erase_if(a_data.layers, [&](OverlayLayer& a_layer) {
				if (auto* home = a_layer.skin && a_layer.clone ? ActorRootOf(actor, a_layer.skin.get()) : nullptr; home && Under(a_layer.clone.get(), home)) {
					return false;
				}
				logger::info("overlay: {:08X} '{}' off: its skin left the 3D", actor->GetFormID(), a_layer.item);
				TearDown(a_layer);
				return true;
			});

			// A provider's texture that changed is put in, or the layer comes off to be built again
			std::erase_if(a_data.layers, [&](OverlayLayer& a_layer) {
				if (a_layer.diffuseProvider.empty() && a_layer.normalProvider.empty()) {
					return false;
				}
				auto* slot = Overlays::SlotNamed(entries.Get({ Kind::kOverlay, a_layer.slot }).name);
				if (!slot || Refresh(a_layer, actor, slot->GetPart())) {
					return false;
				}
				TearDown(a_layer);
				return true;
			});

			// A pick with no layer yet is built, when its slot has a texture for this actor and the skin is there; a laid one after a rebuilt 3D on the skins it lacks
			for (const auto& pick : picks) {
				const auto laid = std::ranges::find(a_data.layers, pick.index, &OverlayLayer::slot);
				const bool bLaid = laid != a_data.layers.end();
				if (bLaid && !bRebind) {
					continue;
				}
				const auto entry = entries.Get({ Kind::kOverlay, pick.index });
				if (entry.type != ValueType::kReference) {
					continue;
				}
				auto* slot = Overlays::SlotNamed(entry.name);
				auto* item = slot ? ItemNamed(slot, pick.value) : nullptr;
				const auto* texture = item ? TextureFor(actor, slot, item) : nullptr;
				if (!texture) {
					continue;
				}
				std::string error;
				auto* skin = FindSkin(actor, slot->GetPart());
				OverlayLayer base;
				if (bLaid) {
					base = *laid;
					base.clone.reset();
					base.skin.reset();
				} else {
					OverlayLayer layer;
					layer.slot = pick.index;
					layer.item = pick.value;
					const auto alpha = entries.Require(Kind::kOverlay, std::format("{}.alpha", entry.name));
					const auto tint = entries.Require(Kind::kOverlay, std::format("{}.tint", entry.name));
					const auto glow = entries.Require(Kind::kOverlay, std::format("{}.glow", entry.name));
					const auto glowStrength = entries.Require(Kind::kOverlay, std::format("{}.glowstrength", entry.name));
					const auto rotation = entries.Require(Kind::kOverlay, std::format("{}.transformation.rotation", entry.name));
					const auto offsetX = entries.Require(Kind::kOverlay, std::format("{}.transformation.offsetx", entry.name));
					const auto offsetY = entries.Require(Kind::kOverlay, std::format("{}.transformation.offsety", entry.name));
					const auto scale = entries.Require(Kind::kOverlay, std::format("{}.transformation.scale", entry.name));
					const auto target = entries.Require(Kind::kOverlay, std::format("{}.transformation.target", entry.name));
					const auto revealType = entries.Require(Kind::kOverlay, std::format("{}.reveal.mode", entry.name));
					const auto revealProgress = entries.Require(Kind::kOverlay, std::format("{}.reveal.progress", entry.name));
					if (!alpha.IsValid() || !tint.IsValid() || !glow.IsValid() || !glowStrength.IsValid() || !rotation.IsValid() || !offsetX.IsValid() || !offsetY.IsValid() || !scale.IsValid() || !target.IsValid() ||
						!revealType.IsValid() || !revealProgress.IsValid()) {
						continue;
					}
					layer.alpha = alpha.GetIndex();
					layer.tint = tint.GetIndex();
					layer.glow = glow.GetIndex();
					layer.glowStrength = glowStrength.GetIndex();
					layer.rotation = rotation.GetIndex();
					layer.offsetX = offsetX.GetIndex();
					layer.offsetY = offsetY.GetIndex();
					layer.scale = scale.GetIndex();
					layer.target = target.GetIndex();
					layer.revealType = revealType.GetIndex();
					layer.revealProgress = revealProgress.GetIndex();
					if (!Build(layer, actor, slot->GetPart(), *texture, skin, error)) {
						if (error != a_data.lastError) {
							// Said once per reason; the build is tried again each frame, a body being re-equipped is back within a few
							a_data.lastError = error;
							logger::warn("overlay: {:08X} '{}' '{}': {}", actor->GetFormID(), entry.name, item->name, error);
						}
						continue;
					}
					base = layer;
					a_data.layers.push_back(std::move(layer));
					std::erase_if(a_data.waiting, [&](const OverlayLayer& a_piece) { return a_piece.slot == pick.index; });
				}
				// The pieces an armor adds get a layer each; a new piece comes with a re-read of the parts, which builds those the pick lacks
				std::vector<RE::BSGeometry*> others;
				for (const auto part : { Scan::SkinPart::kBody, Scan::SkinPart::kHands, Scan::SkinPart::kFeet, Scan::SkinPart::kPenis }) {
					if (auto* own = part != slot->GetPart() ? FindSkin(actor, part) : nullptr) {
						others.push_back(own);
					}
				}
				auto extras = slot->GetPart() == Scan::SkinPart::kHead || !skin ? std::vector<RE::BSGeometry*>{} : ExtraSkins(actor, skin, others);
				if (bLaid && skin) {
					extras.insert(extras.begin(), skin);
				}
				std::erase_if(extras, [&](RE::BSGeometry* a_skin) {
					return std::ranges::any_of(a_data.layers, [&](const OverlayLayer& a_layer) { return a_layer.slot == pick.index && a_layer.skin.get() == a_skin; });
				});
				if (bLaid && extras.empty()) {
					continue;
				}
				for (auto* extra : extras) {
					auto piece = base;
					piece.clone.reset();
					piece.skin.reset();
					if (Build(piece, actor, slot->GetPart(), *texture, extra, error)) {
						a_data.layers.push_back(std::move(piece));
					} else {
						logger::warn("overlay: {:08X} '{}' '{}' on '{}': {}; asked again each frame", actor->GetFormID(), entry.name, item->name, NameOf(extra), error);
						piece.skin = RE::NiPointer(extra);
						a_data.waiting.push_back(std::move(piece));
					}
				}
				logger::info("overlay: {:08X} '{}' shows '{}' from '{}' on {} {}skin shapes", actor->GetFormID(), entry.name, item->name, texture->diffuse, (bLaid ? 0 : 1) + extras.size(), bLaid ? "more " : "");
			}

			// A piece whose provider had no texture for it yet is asked again while its slot's layer stands
			std::erase_if(a_data.waiting, [&](OverlayLayer& a_piece) {
				if (!std::ranges::any_of(a_data.layers, [&](const OverlayLayer& a_layer) { return a_layer.slot == a_piece.slot && a_layer.item == a_piece.item; })) {
					return true;
				}
				auto* slot = Overlays::SlotNamed(entries.Get({ Kind::kOverlay, a_piece.slot }).name);
				auto* item = slot ? ItemNamed(slot, a_piece.item) : nullptr;
				const auto* texture = item ? TextureFor(actor, slot, item) : nullptr;
				if (!texture) {
					return true;
				}
				const auto skin = a_piece.skin;
				std::string error;
				if (!Build(a_piece, actor, slot->GetPart(), *texture, skin.get(), error)) {
					a_piece.skin = skin;
					return false;
				}
				logger::info("overlay: {:08X} '{}' now on '{}'", actor->GetFormID(), a_piece.item, NameOf(skin.get()));
				a_data.layers.push_back(std::move(a_piece));
				return true;
			});

			Sort(a_data, DrawOrder());
			for (auto& layer : a_data.layers) {
				// Hidden with its skin: what hides the skin's parents, a helmet's head or a covered slot, no longer reaches the clone
				bool bHidden = false;
				for (const RE::NiAVObject* at = layer.skin.get(); at && !bHidden; at = at->parent) {
					bHidden = at->GetAppCulled();
				}
				if (layer.clone->GetAppCulled() != bHidden) {
					layer.clone->SetAppCulled(bHidden);
				}
				Write(layer, numbers, colours);
			}
			TellProviders(a_data, actor);
		});
	}

	std::vector<std::string> Overlay::DrawOrder()
	{
		std::vector<std::string> live;
		Entries::GetSingleton().ForEach(Kind::kOverlay, [&](ChannelId, const Entry& a_entry) {
			if (a_entry.type == ValueType::kReference && !a_entry.bRetired) {
				live.push_back(a_entry.name);
			}
		});
		std::string saved;
		{
			std::scoped_lock lock(g_orderLock);
			saved = Settings::sOverlayOrder;
		}
		std::vector<std::string> order;
		for (const auto part : std::views::split(saved, '|')) {
			std::string name(part.begin(), part.end());
			if ((name == kRaceMenu || std::ranges::contains(live, name)) && !std::ranges::contains(order, name)) {
				order.push_back(std::move(name));
			}
		}
		for (auto& name : live) {
			if (!std::ranges::contains(order, name)) {
				order.push_back(std::move(name));
			}
		}
		// RaceMenu's overlays draw over every slot unless placed
		if (!std::ranges::contains(order, kRaceMenu)) {
			order.emplace_back(kRaceMenu);
		}
		return order;
	}

	void Overlay::SetDrawOrder(const std::vector<std::string>& a_order)
	{
		std::string joined;
		for (const auto& name : a_order) {
			joined += (joined.empty() ? "" : "|") + name;
		}
		{
			std::scoped_lock lock(g_orderLock);
			Settings::sOverlayOrder = joined;
		}
		Settings::WriteSettings();
	}
}
