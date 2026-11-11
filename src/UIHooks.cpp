#include "UIHooks.h"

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
		// wheel zooms it and the movement keys move. The events the game is handed are copies, the engine's own list
		// left as it is
		bool g_bLooking = false;
		std::set<std::uint32_t> g_heldMoves;  // a movement key pressed while looking goes through until it is let go

		bool IsMovementKey(std::uint32_t a_key)
		{
			auto* controls = RE::ControlMap::GetSingleton();
			auto* events = RE::UserEvents::GetSingleton();
			if (!controls || !events) {
				return false;
			}
			for (const auto& event : { events->forward, events->back, events->strafeLeft, events->strafeRight }) {
				if (controls->GetMappedKey(event.c_str(), RE::INPUT_DEVICE::kKeyboard) == a_key) {
					return true;
				}
			}
			return false;
		}
		constexpr std::size_t kEventSize = (std::max)(sizeof(RE::MouseMoveEvent), sizeof(RE::ButtonEvent));
		struct alignas(RE::ButtonEvent) LookEvent
		{
			std::byte bytes[kEventSize];
		};
		std::array<LookEvent, 8> g_lookEvents;

		RE::InputEvent* LookEvents(RE::InputEvent* const* a_events)
		{
			RE::InputEvent* first = nullptr;
			RE::InputEvent* last = nullptr;
			std::size_t count = 0;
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
				if (!((g_bLooking && bLook) || bMove) || count == g_lookEvents.size()) {
					continue;
				}
				const auto size = button ? sizeof(RE::ButtonEvent) : sizeof(RE::MouseMoveEvent);
				std::memcpy(g_lookEvents[count].bytes, it, size);
				auto* copy = reinterpret_cast<RE::InputEvent*>(g_lookEvents[count++].bytes);
				copy->next = nullptr;
				(last ? last->next : first) = copy;
				last = copy;
			}
			return first;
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
