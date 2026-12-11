#include "UIHooks.h"

#include "Camera.h"
#include "ModRegistry.h"
#include "apply/Applier.h"
#include "Settings.h"
#include "UI/ColliderDraw.h"
#include "UI/MeshThumbs.h"
#include "UI/UIManager.h"

#include "imgui.h"

namespace UIHooks
{
	namespace
	{
		// Right held on the game, not on a window, while the menu takes the input: the mouse turns the camera, the
		// wheel zooms it, and the movement and sneak keys work. The game is handed the engine's own events that go through,
		// linked for the call and put back as they were after it
		bool g_bLooking = false;
		std::set<std::uint32_t> g_heldMoves;  // a movement key pressed while looking goes through until it is let go

		bool IsMovementKey(std::uint32_t a_key)
		{
			auto* controls = RE::ControlMap::GetSingleton();
			auto* events = RE::UserEvents::GetSingleton();
			if (!controls || !events) {
				return false;
			}
			for (const auto& event : { events->forward, events->back, events->strafeLeft, events->strafeRight, events->sneak }) {
				if (controls->GetMappedKey(event.c_str(), RE::INPUT_DEVICE::kKeyboard) == a_key) {
					return true;
				}
			}
			return false;
		}
		// The events linked for the call, each with the link it had
		std::vector<std::pair<RE::InputEvent*, RE::InputEvent*>> g_relinked;
		// The wheel events given a zoom name for the call, each with the name it had
		struct NameBits
		{
			std::byte bytes[sizeof(RE::BSFixedString)];
		};
		std::vector<std::pair<RE::BSFixedString*, NameBits>> g_renamed;

		RE::InputEvent* LookEvents(RE::InputEvent* const* a_events)
		{
			std::vector<RE::InputEvent*> through;
			for (auto* it = a_events ? *a_events : nullptr; it; it = it->next) {
				const auto* button = it->AsButtonEvent();
				const bool bMouse = it->GetDevice() == RE::INPUT_DEVICE::kMouse;
				if (button && bMouse && button->GetIDCode() == 1) {
					if (button->IsDown() && !ImGui::GetIO().WantCaptureMouse) {
						g_bLooking = true;
					} else if (!button->IsPressed()) {
						g_bLooking = false;
					}
					continue;
				}
				// The wheel is the mouse's buttons 8 and 9
				const bool bLook = it->GetEventType() == RE::INPUT_EVENT_TYPE::kMouseMove || (button && bMouse && (button->GetIDCode() == 8 || button->GetIDCode() == 9));
				bool bMove = false;
				if (button && it->GetDevice() == RE::INPUT_DEVICE::kKeyboard && IsMovementKey(button->GetIDCode())) {
					const auto key = button->GetIDCode();
					if (g_bLooking && button->IsPressed()) {
						g_heldMoves.insert(key);
					}
					bMove = g_heldMoves.contains(key);
					if (!button->IsPressed()) {
						g_heldMoves.erase(key);
					}
				}
				if (!((g_bLooking && bLook) || bMove)) {
					continue;
				}
				through.push_back(it);
				if (button && bMouse && (button->GetIDCode() == 8 || button->GetIDCode() == 9) && button->IsDown()) {
					Camera::Zoom(button->GetIDCode() == 8 ? -1 : 1);
				}
				// The wheel has no zoom name while the menu is open: the game's own given for the call
				if (auto* events = RE::UserEvents::GetSingleton(); events && button && bMouse && (button->GetIDCode() == 8 || button->GetIDCode() == 9)) {
					auto* name = &static_cast<RE::IDEvent*>(it)->userEvent;
					auto& renamed = g_renamed.emplace_back(name, NameBits{});
					std::memcpy(renamed.second.bytes, static_cast<const void*>(name), sizeof(RE::BSFixedString));
					std::memcpy(static_cast<void*>(name), static_cast<const void*>(button->GetIDCode() == 8 ? &events->zoomIn : &events->zoomOut), sizeof(RE::BSFixedString));
				}
			}
			g_relinked.clear();
			for (std::size_t i = 0; i < through.size(); ++i) {
				g_relinked.emplace_back(through[i], through[i]->next);
				through[i]->next = i + 1 < through.size() ? through[i + 1] : nullptr;
			}
			return through.empty() ? nullptr : through.front();
		}

		// The links as the engine made them
		void PutBack()
		{
			for (const auto& [event, next] : g_relinked) {
				event->next = next;
			}
			g_relinked.clear();
			// The names as the engine made them; the pool's counts were never touched
			for (const auto& [name, bits] : g_renamed) {
				std::memcpy(static_cast<void*>(name), bits.bytes, sizeof(RE::BSFixedString));
			}
			g_renamed.clear();
		}
	}

	void Install()
	{
		if (Settings::bEnableUI) {
			Hooks::Hook();
		}
	}

	void Hooks::InputFunc(RE::BSTEventSource<RE::InputEvent*>* a_dispatcher, RE::InputEvent* const* a_events)
	{
		if (a_events) {
			UI::UIManager::GetSingleton().ProcessInputEvents(a_events);
		}

		if (UI::UIManager::GetSingleton().ShouldConsumeInput()) {
			RE::InputEvent* const look[] = { LookEvents(a_events) };
			_InputFunc(a_dispatcher, look);
			PutBack();
		} else {
			g_bLooking = false;
			_InputFunc(a_dispatcher, a_events);
			g_heldMoves.clear();
		}
	}

	ATOM Hooks::RegisterClassA_Hook(WNDCLASSA* a_wndClass)
	{
		_WndProcHandler = reinterpret_cast<uintptr_t>(a_wndClass->lpfnWndProc);
		a_wndClass->lpfnWndProc = &WndProcHandler;

		return _RegisterClassA_Hook(a_wndClass);
	}

	LRESULT Hooks::WndProcHandler(HWND a_hwnd, UINT a_msg, WPARAM a_wParam, LPARAM a_lParam)
	{
		if (a_msg == WM_KILLFOCUS) {
			UI::UIManager::GetSingleton().OnFocusLost();
		}

		return _WndProcHandler(a_hwnd, a_msg, a_wParam, a_lParam);
	}

	void Hooks::CreateD3D11()
	{
		_CreateD3D11();

		UI::UIManager::GetSingleton().Init();
	}

	void Hooks::Present(uint32_t a1)
	{
		_Present(a1);

		// The queued jobs, once a frame
		ModRegistry::GetSingleton().RunJobs();
		Apply::Upload();
		if (const auto* renderManager = RE::BSGraphics::Renderer::GetSingleton()) {
			UI::MeshThumbs::Advance(reinterpret_cast<ID3D11Device*>(renderManager->GetRuntimeData().forwarder), reinterpret_cast<ID3D11DeviceContext*>(renderManager->GetRuntimeData().context));
			UI::ColliderDraw::Draw(reinterpret_cast<ID3D11Device*>(renderManager->GetRuntimeData().forwarder), reinterpret_cast<ID3D11DeviceContext*>(renderManager->GetRuntimeData().context));
		}
		UI::UIManager::GetSingleton().Render();
	}
}
