#pragma once

#include "Applier.h"

namespace Apply
{
	// Face morphs with no mfg slot, summed from the head's TRIs into each shape's base morph data, which the
	// engine then re-applies to the mesh under its own mfg morphs; runs in BSFaceGenNiNode::UpdateDownwardPass
	class FaceMorph : public IApplier
	{
	public:
		[[nodiscard]] Kind GetKind() const override { return Kind::kFaceMorph; }
		void Apply(Pass a_pass, ActorState::State& a_state) override;

		// The vtable hook the pass runs from; false when nothing was patched
		static bool Install();

		// Any thread: whether the shape is one of the actor's face shapes with base morph data
		[[nodiscard]] static bool IsFaceShape(RE::Actor* a_actor, RE::BSGeometry* a_shape);

		// Any thread: an owner's offsets on a face shape, replacing what it set there before, written on the face's next pass
		static void SetOffsets(RE::Actor* a_actor, RE::BSGeometry* a_shape, const char* a_owner, const std::uint32_t* a_vertices, const float* a_xyz, std::uint32_t a_count);

		// Any thread: an owner's offsets taken off every face shape of the actor
		static void ClearOffsets(RE::Actor* a_actor, const char* a_owner);

		// Any thread: a face shape's positions as its morphs make them, without offsets; false when DCMF holds none for it
		static bool CopyPositions(RE::Actor* a_actor, RE::BSGeometry* a_shape, float* a_outXyz, std::uint32_t a_count);
	};
}
