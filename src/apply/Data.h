#pragma once

#include "Kind.h"
#include "scan/Scan.h"
#include "scan/Tri.h"

#include <array>
#include <charconv>
#include <format>
#include <memory>
#include <string>
#include <vector>

namespace Apply::OverlayTransform
{
	struct State;
}

// What each applier keeps per actor; one ActorState subobject each, touched only through it
namespace Apply
{
	struct NumberSample
	{
		std::uint32_t index = 0;  // into the kind's table
		float value = 0.f;
	};

	struct ColourSample
	{
		std::uint32_t index = 0;
		float red = 1.f;
		float green = 1.f;
		float blue = 1.f;
	};

	struct ReferenceSample
	{
		std::uint32_t index = 0;
		std::uint64_t value = 0;  // a form id, or later a path's hash
	};

	struct TextSample
	{
		std::uint32_t index = 0;
		std::string value;
	};

	// A skin's value: the sets merged onto each other, lowest first, a line each; a row's filter after a tab, in hex
	inline constexpr char kSkinSetSeparator = '\n';
	inline constexpr char kSkinFilterSeparator = '\t';
	inline constexpr std::uint32_t kSkinFilterAll = 0xFFFFFFFF;

	// One set as a row takes it: the parts it may set in the low 16 bits, the maps in the high 16
	struct SkinLayer
	{
		std::string name;
		std::uint32_t filter = kSkinFilterAll;

		[[nodiscard]] bool Takes(std::size_t a_part, std::size_t a_map) const { return (filter >> a_part & 1) && (filter >> (16 + a_map) & 1); }
		[[nodiscard]] std::string Line() const { return filter == kSkinFilterAll ? name : std::format("{}{}{:08X}", name, kSkinFilterSeparator, filter); }
		bool operator==(const SkinLayer&) const = default;
	};

	[[nodiscard]] inline std::vector<SkinLayer> SkinLayersOf(std::string_view a_value)
	{
		std::vector<SkinLayer> out;
		for (const auto part : std::views::split(a_value, kSkinSetSeparator)) {
			const std::string_view line(part.begin(), part.end());
			if (line.empty()) {
				continue;
			}
			SkinLayer layer{ std::string(line.substr(0, line.find(kSkinFilterSeparator))) };
			if (const auto at = line.find(kSkinFilterSeparator); at != std::string_view::npos) {
				std::from_chars(line.data() + at + 1, line.data() + line.size(), layer.filter, 16);
			}
			out.push_back(std::move(layer));
		}
		return out;
	}

	[[nodiscard]] inline std::string SkinValueOf(const std::vector<SkinLayer>& a_layers)
	{
		std::string value;
		for (const auto& layer : a_layers) {
			value += value.empty() ? layer.Line() : kSkinSetSeparator + layer.Line();
		}
		return value;
	}

	[[nodiscard]] inline std::vector<std::string> SkinSetsOf(std::string_view a_value)
	{
		std::vector<std::string> out;
		for (auto& layer : SkinLayersOf(a_value)) {
			out.push_back(std::move(layer.name));
		}
		return out;
	}

	// A tracked pose, resolved to a direction: the bone pass turns the segment's chain towards it from where the
	// animation left it, the shortest way, which no angle convention can get backwards
	struct AimSample
	{
		std::uint8_t segment = 0;  // 0 spine, 1 head
		RE::NiPoint3 goal;         // unit, world
		float weight = 1.f;        // of the angle to close; for the rest pose, how far onto it from the animation's
		bool bRest = false;        // the bones below put on their rest pose first, the animation's turn of them taken off
		std::vector<std::pair<std::string, RE::NiMatrix3>> rests;  // when bRest: each bone by name with the skeleton's rest rotation, down the chain
		float armsDown = 0.f;  // when bRest: the upper arms then turned down this many degrees about the body's forward, the A pose
	};

	// A pose channel's value: what the segment does and, tracking, what it looks at
	struct PoseSample
	{
		enum class Mode : std::uint8_t
		{
			kOffset,  // the angles on the animation's pose
			kFixed,   // the rest pose, the angles on top
			kTrack,   // aimed at the target, the angles on top
			kEngine,  // the gaze only: the engine's own eye tracking
			kReleased  // the spine and head only: nothing written, the bones handed back
		};

		enum class Target : std::uint8_t
		{
			kEngine,  // whoever the AI would have the actor look at
			kCamera,
			kPlayer,
			kForm,
			kDetectedBy,      // the nearest actor detecting it
			kCombatTarget,    // the one it fights
			kDialogueTarget   // the one it talks with
		};

		std::uint32_t index = 0;
		Mode mode = Mode::kOffset;
		Target target = Target::kEngine;
		RE::FormID form = 0;
		std::array<std::string, 2> bones;  // a point each: a bone by name, empty for the eyes; the second empty for one point
		std::array<float, 2> along{};      // how far along each bone, 0 its start to 1 its end
		float weight = 1.f;                // of the turn to the target this segment takes
		float pitch = 0.f;                 // degrees, on top
		float yaw = 0.f;
		float roll = 0.f;
		float strength = 1.f;  // the modifier's transition weight
	};

	// One geometry a body morph writes: where its vertices are, what they were, and the TRI shape that moves them
	// A shape's vertices welded where a UV seam splits them, the triangles round each, and the base's normal at each
	struct BodyMorphTopology
	{
		std::vector<std::uint32_t> group;        // by vertex, its welded point
		std::vector<std::uint32_t> memberFirst;  // by point, into members; one past the last point closes it
		std::vector<std::uint32_t> members;
		std::vector<std::uint32_t> triangles;    // three vertices each
		std::vector<std::uint32_t> triFirst;     // by point, into tris
		std::vector<std::uint32_t> tris;         // into triangles, by triangle
		std::vector<RE::NiPoint3> baseNormal;    // by point, unit
	};

	struct BodyMorphShape
	{
		RE::NiPointer<RE::BSGeometry> geometry;
		RE::NiPointer<RE::NiSkinPartition> partition;  // as bound, never written: what the shape goes back to
		RE::NiPointer<RE::NiSkinPartition> own;        // the shape's own copy, made at the first write SMP reads, until the next bind
		std::shared_ptr<const std::vector<Scan::Tri::BodyTriShapeDeltas>> tri;
		std::size_t shape = 0;  // into *tri
		std::uint32_t vertexCount = 0;
		std::uint32_t stride = 0;
		bool bHalves = true;
		std::shared_ptr<const std::vector<std::uint8_t>> base;  // the whole vertex array, as loaded; shared with a reader off the main thread

		// Two working copies: the one the render thread uploads is left alone while the next is summed into the other
		std::shared_ptr<std::vector<std::uint8_t>> work[2];
		std::vector<std::uint8_t> moved[2];  // per copy, by vertex: 1 its position away from base, 2 its frame turned
		int next = 0;

		std::uint32_t normalOffset = 0;   // bytes into a vertex; 0, the shape has no normals to turn
		std::uint32_t tangentOffset = 0;  // bytes into a vertex; 0, none
		std::shared_ptr<const BodyMorphTopology> topology;  // built at the first write that turns normals

		// Channel index to morph in the TRI shape, for the morphs this shape has
		std::vector<std::pair<std::uint32_t, std::uint32_t>> morphs;

		bool bSummed = false;  // holds the weights last applied; a shape kept through a rebind needs no new sum
	};

	struct BodyMorphData
	{
		std::uint32_t boundGeneration = 0;  // the parts tree the shapes were found from
		std::vector<BodyMorphShape> shapes;
		std::vector<NumberSample> applied;  // the weights last summed in
		bool bWritten = false;              // something other than the base is on the GPU
		std::vector<NumberSample> smpApplied;  // the weights last written into the CPU copy SMP reads; none is the base
	};

	// One face shape with base morph data: the original the engine built, and the TRI morphs that move it
	struct FaceMorphShape
	{
		struct Morph
		{
			std::uint32_t index;  // into the kind's table
			std::shared_ptr<const Scan::Tri::FaceTriDeltas> tri;
			std::uint32_t morph;  // into tri->morphs
		};

		RE::NiPointer<RE::BSGeometry> geometry;
		RE::NiPointer<RE::BSFaceGenBaseMorphExtraData> base;
		std::uint32_t writable = 0;
		std::vector<RE::NiPoint3> original;
		std::vector<Morph> morphs;  // sorted by index
	};

	struct FaceMorphData
	{
		std::uint32_t boundGeneration = 0;
		std::vector<FaceMorphShape> shapes;
		std::vector<NumberSample> applied;
		std::uint32_t appliedOffsets = 0;  // the actor's face offset generation last written
		bool bWritten = false;
	};

	// A child a length moved: its offset from the bone as found, and as left
	struct ChildWrite
	{
		RE::NiPointer<RE::NiAVObject> node;
		RE::NiPoint3 animated;
		RE::NiPoint3 written;
	};

	// One bone turned or scaled after animation. The pass runs more than once a frame on a root, and the
	// engine only rewrites the pose between frames, so what was written is kept to be taken back off first.
	struct BoneWrite
	{
		RE::NiPointer<RE::NiAVObject> node;
		RE::NiTransform animated;  // the pose found under our write
		RE::NiTransform written;   // what we left there
		RE::NiMatrix3 base;        // this pass: what the bone sits on, the animation's or a rest put in its place
		bool bWritten = false;
		RE::NiMatrix3 first;               // the rotation it had when first seen, before any write of ours: a Fixed bone's rest when the skeleton has none
		RE::NiPoint3 firstTranslate;       // its place when first seen: a Fixed bone's moves are made from it
		bool bRested = false;              // this pass: a skeleton rest replaced its rotation
		std::vector<ChildWrite> children;  // what a length moved, taken back with the rest
	};

	struct BoneData
	{
		std::uint32_t boundGeneration = 0;
		std::vector<std::pair<std::uint32_t, BoneWrite>> bones;  // by bone slot in the table
		std::vector<std::pair<std::string, BoneWrite>> named;    // bones the table does not have, by name: the A pose's
	};

	// The mfg arrays: which indices are held, and which were just let go of and need zeroing for a few passes
	struct MfgData
	{
		static constexpr std::uint32_t kReleasePasses = 10;

		std::array<std::uint32_t, 4> held{};       // bitmask per mfg set: expression, modifier, phoneme, custom
		std::array<std::uint32_t, 4> releasing{};  // indices being zeroed
		std::uint32_t releasePassesLeft = 0;
		bool bEyesHeld = false;  // the eye angles are ours: zeroed on release, since the engine never goes back to straight ahead on its own
		std::array<float, 2> engineEyes{};   // the engine's own aim last seen, heading and pitch, for the gaze's Offset
		std::array<float, 2> writtenEyes{};  // the base angles written last pass: the engine has not aimed since while they are still there

		// The eyes' wander: where they are off their aim, where they are going, and when the next glance is drawn
		float wanderTimer = 0.f;
		float wanderHeading = 0.f;
		float wanderPitch = 0.f;
		float wanderTargetHeading = 0.f;
		float wanderTargetPitch = 0.f;
	};

	// A head part slot the player's save says DCMF held: its type, the player's own part, and ours
	struct KeptPart
	{
		std::uint32_t type = 0;
		RE::FormID original = 0;
		RE::FormID applied = 0;
	};

	// A head part slot swapped: the part the actor had, and the one put there
	struct HeadPartData
	{
		struct Held
		{
			bool bHeld = false;
			RE::FormID original = 0;
			RE::FormID applied = 0;
		};
		std::unordered_map<std::uint32_t, Held> held;  // by the head part table's index
		std::unordered_set<RE::FormID> refused;        // parts sent that are not made for the actor, said once each
		std::uint32_t checkedGeneration = 0;           // the parts read last looked at for a slot something else changed
		std::uint32_t keptGeneration = 0;  // the load whose kept slots the player's were taken from
		std::vector<KeptPart> unresolved;  // kept slots of a type the table has no row for yet, before the scan adds it
		RE::NiPointer<RE::NiSourceTexture> faceTint;  // an NPC's baked face tint, put back on the head its parts rebuilt
		bool bNoFaceTint = false;                     // said once: its baked tint would not load
		RE::NiPointer<RE::NiNode> bakedHead;          // an NPC's baked FaceGen head, its shape put back on the head its parts rebuilt
		RE::NiPointer<RE::NiNode> shapedFace;         // the face it was last put on; another face, it is put on again
		bool bNoBakedHead = false;                    // said once: its baked head would not load
	};

	// One shape whose material is tinted or glows, with what it had
	struct MaterialTarget
	{
		enum class Kind : std::uint8_t
		{
			kNone,
			kHair,
			kBrows,
			kBeard,
			kEyes,
			kSkin,  // body, hands and feet
			kFace,
			kPart  // a head part of a type no slot names, by its own tint row
		};

		RE::NiPointer<RE::BSGeometry> geometry;
		Kind kind = Kind::kNone;
		std::uint32_t slot = 0;  // a part's tint row in the material table
		RE::NiColor tint;
		RE::NiColor emissive;
		float emissiveMult = 1.f;
		float specularPower = 1.f;
		float specularColorScale = 1.f;
		float subSurfaceLightRolloff = 0.f;
		float rimLightPower = 0.f;
		bool bSpecular = false;
		bool bRim = false;
	};

	struct MaterialData
	{
		std::uint32_t boundGeneration = 0;
		std::vector<MaterialTarget> targets;
		std::vector<ColourSample> appliedColours;
		std::vector<NumberSample> appliedNumbers;
		bool bWritten = false;

		// The player's skin tone held: its own, ours, and the load whose kept one it was taken from
		std::optional<RE::Color> ownSkinTone;
		std::optional<RE::Color> appliedSkinTone;
		std::optional<RE::Color> ownBodyTint;      // her record's body colour under ours, what a rebuilt body is made with
		std::optional<RE::Color> appliedBodyTint;  // what the game made of our tone for it
		std::uint32_t keptGeneration = 0;
	};

	// One overlay on the actor: a clone of the part's skin drawing the slot's texture, and for a face the skin's
	// morph block it shares or copies
	struct OverlayLayer
	{
		std::uint32_t slot = 0;  // the pick row's index in the table
		std::string item;  // what is drawn: an overlay of the slot's pool, by name
		std::uint32_t alpha = 0;  // the value rows' indices
		std::uint32_t tint = 0;
		std::uint32_t glow = 0;
		std::uint32_t glowStrength = 0;
		std::uint32_t rotation = 0;
		std::uint32_t offsetX = 0;
		std::uint32_t offsetY = 0;
		std::uint32_t scale = 0;
		std::uint32_t target = 0;
		std::uint32_t revealType = 0;
		std::uint32_t revealProgress = 0;
		std::shared_ptr<OverlayTransform::State> transform;  // the moved overlay's surface search and textures; kept while unmoved
		RE::NiPointer<RE::BSGeometry> clone;
		RE::NiPointer<RE::BSGeometry> skin;
		bool bShares = false;   // a face clone drawing from the skin's own block, one owner of it
		bool bOwnNormal = false;   // the texture brought a normal map; else the skin's is followed
		std::string diffuseProvider;  // the providers the textures came from, and their counts then; empty for a file
		std::string normalProvider;
		std::uint64_t diffuseGeneration = 0;
		std::uint64_t normalGeneration = 0;
	};

	struct OverlayData
	{
		std::uint32_t boundGeneration = 0;
		std::vector<OverlayLayer> layers;
		std::vector<OverlayLayer> waiting;  // skin pieces beside a layer whose provider had no texture for them yet; asked again each frame
		std::string lastError;  // said once
		std::vector<std::string> providers;  // the providers whose textures the layers draw, told so
		RE::FormID actor = 0;                // whom they were told of
		std::chrono::steady_clock::time_point lastUpdate;  // the providers' last update
	};

	// One skin or face shape whose maps a skin set replaces: what it held, and what we put there
	struct SkinTarget
	{
		RE::NiPointer<RE::BSGeometry> geometry;
		Scan::SkinPart part = Scan::SkinPart::kBody;
		bool bFace = false;  // the FaceGen shape: its diffuse is the bake and stays
		std::array<RE::NiPointer<RE::NiSourceTexture>, 5> own;   // diffuse, normal, specular, subsurface, tint as found
		std::array<RE::NiPointer<RE::NiSourceTexture>, 5> ours;  // what the set put there; null where it stated nothing
	};

	struct SkinData
	{
		std::uint32_t boundGeneration = 0;
		std::vector<SkinTarget> targets;
		std::string applied;  // the set worn, by name; empty for none
		bool bWritten = false;
		std::vector<std::pair<std::string, std::uint64_t>> providers;  // the texture providers worn, and their counts then
		bool bWaiting = false;  // a provider had no texture yet: worn again next frame
		std::string lastWait;   // what was said of it, said once
		std::uint32_t edits = 0;  // the sets' edit count when last worn
		struct Given
		{
			std::string provider;
			std::string label;  // the part and map, "Body diffuse"
			Scan::SkinPart part = Scan::SkinPart::kBody;
			std::string uv;
			RE::NiPointer<RE::NiSourceTexture> texture;
		};
		std::vector<Given> given;  // what each provider of the worn set gave, for the menu
		std::vector<std::string> told;  // the providers told the actor wears their textures
		RE::FormID toldActor = 0;
		std::chrono::steady_clock::time_point lastUpdate;  // the providers' last update
	};

	// The look-at's gates on the actor's graph, as they were before we closed them
	struct HeadTrackData
	{
		struct Gate
		{
			std::string name;
			bool prior = false;
		};
		bool bHeld = false;
		std::array<Gate, 3> gates{};
		std::size_t count = 0;
	};

	// Weight and alpha: the actor's own values, kept to be put back
	struct ActorPropertyData
	{
		std::uint32_t keptGeneration = 0;  // the load whose kept weight the player's was taken from
		bool bWeightHeld = false;
		float originalWeight = 0.f;
		float appliedWeight = 0.f;
		const RE::BSFaceGenNiNode* neckFace = nullptr;  // the face the neck was last fitted on
		float neckBuiltWeight = 0.f;                    // the weight that face was built at, which the engine's neck morph counts from
		std::string tngApplied;  // the TNG addon set, by name; empty when TNG's own pick stands
		std::int32_t tngSizeApplied = -1;  // the TNG size category set; -1 when the actor's own stands
		bool bAlphaHeld = false;
		float originalAlpha = 1.f;
		float appliedAlpha = 1.f;
	};
}
