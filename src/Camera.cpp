#include "Camera.h"

namespace Camera
{
	namespace
	{
		using Update_t = void(RE::FreeCameraState*, RE::BSTSmartPointer<RE::TESCameraState>&);
		Update_t* g_original = nullptr;
		constexpr std::size_t kUpdateVtableIndex = 0x3;

		std::atomic<Framing> g_requested = Framing::kDefault;
		Framing g_framing = Framing::kDefault;  // what the hook frames; main thread
		RE::ObjectRefHandle g_target;
		bool g_bEnteredFree = false;  // the free camera was turned on by the framing, and is turned off with it
		std::atomic<int> g_notches = 0;  // the wheel since the last frame, in notches; out is positive
		float g_zoom = 1.f;              // the shot's distance scaled by the wheel
		RE::BSTPoint2<float> g_lastRotation;  // pitch and yaw as the hook left them
		constexpr float kTurnScale = 4.f;    // the free camera turns slowly for the mouse
		constexpr float kMaxPitch = 1.4f;

		struct Shot
		{
			const char* bone;
			float distance;
		};

		Shot ShotOf(Framing a_framing)
		{
			return a_framing == Framing::kFace ? Shot{ "NPC Head [Head]", 35.f } : Shot{ "NPC Spine1 [Spn1]", 130.f };
		}

		// The free camera on a sphere round the bone, turned as the mouse turns it
		void UpdateHook(RE::FreeCameraState* a_this, RE::BSTSmartPointer<RE::TESCameraState>& a_nextState)
		{
			g_original(a_this, a_nextState);
			if (g_framing == Framing::kDefault) {
				return;
			}
			const auto refr = g_target.get();
			auto* root = refr ? refr->Get3D(false) : nullptr;
			const auto shot = ShotOf(g_framing);
			auto* bone = root ? root->GetObjectByName(shot.bone) : nullptr;
			if (!bone) {
				return;
			}
			// The turn since the last frame scaled up, each by its shorter way round: the engine wraps both
			auto& turned = a_this->rotation;
			const float pitch = std::remainder(turned.x - g_lastRotation.x, 2.f * RE::NI_PI);
			const float yaw = std::remainder(turned.y - g_lastRotation.y, 2.f * RE::NI_PI);
			turned.x = std::clamp(g_lastRotation.x + pitch * kTurnScale, -kMaxPitch, kMaxPitch);
			turned.y = g_lastRotation.y + yaw * kTurnScale;
			g_lastRotation = turned;
			g_zoom = std::clamp(g_zoom * std::pow(1.1f, static_cast<float>(g_notches.exchange(0))), 0.2f, 4.f);
			RE::NiQuaternion rotation;
			a_this->GetRotation(rotation);
			const auto forward = rotation.ToRotation() * RE::NiPoint3{ 0.f, 1.f, 0.f };
			a_this->translation = bone->world.translate - forward * (shot.distance * g_zoom);
		}

		void Begin(RE::PlayerCamera* a_camera, RE::Actor* a_actor, Framing a_framing)
		{
			if (g_framing == Framing::kDefault) {
				g_bEnteredFree = !a_camera->IsInFreeCameraMode();
				if (g_bEnteredFree) {
					a_camera->ToggleFreeCameraMode(false);
				}
				// VR keeps the camera's states at its own offsets; kFree is the same index on both
				auto* vr = REL::Module::IsVR() ? a_camera->GetVRRuntimeData() : nullptr;
				auto* states = vr ? vr->cameraStates : a_camera->GetRuntimeData().cameraStates;
				if (auto* free = static_cast<RE::FreeCameraState*>(states[RE::CameraStates::kFree].get())) {
					// Turned to the actor's front, level; x is the pitch, y the yaw
					free->rotation.x = 0.f;
					free->rotation.y = a_actor->GetAngleZ() + RE::NI_PI;
					g_lastRotation = free->rotation;
				}
				g_zoom = 1.f;
				g_notches = 0;
			}
			g_target = a_actor->GetHandle();
			g_framing = a_framing;
		}

		void End(RE::PlayerCamera* a_camera)
		{
			if (g_framing == Framing::kDefault) {
				return;
			}
			g_framing = Framing::kDefault;
			g_target = {};
			if (g_bEnteredFree && a_camera->IsInFreeCameraMode()) {
				a_camera->ToggleFreeCameraMode(false);
			}
			g_bEnteredFree = false;
		}
	}

	bool Install()
	{
		REL::Relocation<std::uintptr_t> vtable{ RE::VTABLE_FreeCameraState[0] };
		const auto slot = vtable.address() + sizeof(void*) * kUpdateVtableIndex;
		if (*reinterpret_cast<std::uintptr_t*>(slot) == 0) {
			logger::error("camera: FreeCameraState vtable slot 0x{:X} is empty; nothing patched", kUpdateVtableIndex);
			return false;
		}
		g_original = *reinterpret_cast<Update_t**>(slot);
		vtable.write_vfunc(kUpdateVtableIndex, UpdateHook);
		logger::info("camera: hooked FreeCameraState::Update at vtable slot 0x{:X}", kUpdateVtableIndex);
		return true;
	}

	void Request(Framing a_framing)
	{
		g_requested = a_framing;
	}

	Framing Requested()
	{
		return g_requested.load();
	}

	void Zoom(int a_notches)
	{
		g_notches += a_notches;
	}

	void Update(bool a_bMenuOpen, RE::TESObjectREFR* a_reference)
	{
		auto* camera = RE::PlayerCamera::GetSingleton();
		if (!camera || !g_original) {
			return;
		}
		auto* actor = a_reference ? a_reference->As<RE::Actor>() : nullptr;
		// The menu closed, or another reference picked: the game's camera back, and the menu's choice with it
		if (g_framing != Framing::kDefault && (!a_bMenuOpen || !actor || g_target.get().get() != a_reference)) {
			End(camera);
			g_requested = Framing::kDefault;
			return;
		}
		const auto wanted = a_bMenuOpen && actor ? g_requested.load() : Framing::kDefault;
		if (wanted == Framing::kDefault) {
			End(camera);
		} else if (wanted != g_framing) {
			Begin(camera, actor, wanted);
		}
	}
}
