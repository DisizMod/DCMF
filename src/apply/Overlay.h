#pragma once

#include "Applier.h"
#include "OverlayTransform.h"
#include "scan/Scan.h"

namespace Apply
{
	// An overlay slot's pick: the part's skin cloned with the slot's texture for the actor's layout, blended over
	// it at the slot's alpha, tint and glow. Built and written on the main thread, a face clone's morph block
	// followed on the face pass, and taken off when the pick goes.
	class Overlay : public IApplier
	{
	public:
		// What our clones are named, so a walk of the actor's 3D can leave them out
		static constexpr auto kNodePrefix = "DCMF Overlay "sv;

		[[nodiscard]] Kind GetKind() const override { return Kind::kOverlay; }
		void Apply(Pass a_pass, ActorState::State& a_state) override;

		// For the panel: a texture a provider gave one of the actor's layers, with the layer's overlay and the skin shape it covers
		struct Provided
		{
			std::string provider;
			std::string label;
			RE::NiPointer<RE::NiSourceTexture> texture;
			Scan::SkinPart part = Scan::SkinPart::kBody;  // the layer's slot's part, and the actor's layout on it
			std::string uv;
		};
		[[nodiscard]] static std::vector<Provided> ProvidedTextures(ActorState::State& a_state);
		// TODO: drop once the transform works in game
		// For the panel: each moved layer's own surface as flattened, with the layer's overlay and the skin shape it covers
		struct Moved
		{
			std::string label;
			void* view = nullptr;
			std::optional<OverlayTransform::DebugShape> shape;
		};
		[[nodiscard]] static std::vector<Moved> MovedSurfaces(ActorState::State& a_state);

		// What "RaceMenu" stands for in the draw order: every RaceMenu overlay, in RaceMenu's own order
		static constexpr auto kRaceMenu = "RaceMenu"sv;
		// The overlay slots, first drawn first: the saved order's live names, then slots it does not name yet; RaceMenu's first by default
		[[nodiscard]] static std::vector<std::string> DrawOrder();
		// Any thread: the draw order kept and saved; every actor's overlays sorted to it on their next update
		static void SetDrawOrder(const std::vector<std::string>& a_order);
	};
}
