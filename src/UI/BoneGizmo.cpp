#include "BoneGizmo.h"

#include "imgui.h"

#include "../ActorState.h"
#include "../apply/Entries.h"

namespace UI::BoneGizmo
{
	namespace
	{
		constexpr float kRadius = 60.f;  // the rings, in pixels; the arrows reach past them
		constexpr float kArrow = 1.4f;
		constexpr float kGrab = 7.f;
		constexpr int kSegments = 64;
		constexpr std::array kProperties{ "x"sv, "y"sv, "z"sv, "move x"sv, "move y"sv, "move z"sv };
		constexpr std::array kColours{ IM_COL32(230, 70, 70, 255), IM_COL32(90, 200, 90, 255), IM_COL32(80, 130, 240, 255) };

		// What the gizmo is on: a bone's six handles, or one, for an editor's value
		struct Target
		{
			RE::FormID actor = 0;
			std::string bone;
			const void* owner = nullptr;
			int only = -1;
		};
		Target g_target;

		// A drag: what it grabbed, and the mouse and the values when it did
		struct Drag
		{
			int handle = -1;  // 0-2 a ring, 3-5 an arrow
			ImVec2 mouse;
			std::array<float, 6> values{};
			RE::NiMatrix3 turn;
			ImVec2 centre;
			ImVec2 axis;       // an arrow's way on screen, in pixels per game unit
			float sign = 1.f;  // a ring's: 1 when its axis faces the camera
			float angle = 0.f;
		};
		std::optional<Drag> g_drag;

		std::optional<ImVec2> ToScreen(RE::NiCamera* a_camera, const RE::NiPoint3& a_point)
		{
			float x = 0.f, y = 0.f, z = 0.f;
			if (!a_camera->WorldPtToScreenPt3(a_point, x, y, z, 1e-5f) || z < 0.f) {
				return std::nullopt;
			}
			const auto& size = ImGui::GetIO().DisplaySize;
			return ImVec2(x * size.x, (1.f - y) * size.y);
		}

		float DistanceToSegment(const ImVec2& a_point, const ImVec2& a_from, const ImVec2& a_to)
		{
			const ImVec2 along{ a_to.x - a_from.x, a_to.y - a_from.y };
			const float squared = along.x * along.x + along.y * along.y;
			const float t = squared > 0.f ? std::clamp(((a_point.x - a_from.x) * along.x + (a_point.y - a_from.y) * along.y) / squared, 0.f, 1.f) : 0.f;
			return std::hypot(a_point.x - (a_from.x + along.x * t), a_point.y - (a_from.y + along.y * t));
		}

		// A right-handed turn about one axis; SetEulerAnglesXYZ turns the other way
		RE::NiMatrix3 AxisTurn(int a_axis, float a_angle)
		{
			RE::NiMatrix3 turn;
			turn.SetEulerAnglesXYZ(a_axis == 0 ? -a_angle : 0.f, a_axis == 1 ? -a_angle : 0.f, a_axis == 2 ? -a_angle : 0.f);
			return turn;
		}

		float Wrap(float a_angle)
		{
			constexpr float pi = std::numbers::pi_v<float>;
			return a_angle - 2.f * pi * std::round(a_angle / (2.f * pi));
		}

		// SetEulerAnglesXYZ undone, exactly: ToEulerAnglesXYZ's arctangent is the fast approximation. Every turn has two
		// sets of angles; the one nearer a_near, so y going past 90 degrees carries on rather than flipping x and z
		void ToAngles(const RE::NiMatrix3& a_turn, const std::array<float, 6>& a_near, float& a_x, float& a_y, float& a_z)
		{
			constexpr float pi = std::numbers::pi_v<float>;
			const float y = -std::asin(std::clamp(a_turn.entry[0][2], -1.f, 1.f));
			const float x = std::atan2(a_turn.entry[1][2], a_turn.entry[2][2]);
			const float z = std::atan2(a_turn.entry[0][1], a_turn.entry[0][0]);
			const std::array first{ x, y, z };
			const std::array second{ Wrap(x + pi), Wrap(pi - y), Wrap(z + pi) };
			const auto distance = [&](const std::array<float, 3>& a_angles) {
				return std::fabs(Wrap(a_angles[0] - a_near[0])) + std::fabs(Wrap(a_angles[1] - a_near[1])) + std::fabs(Wrap(a_angles[2] - a_near[2]));
			};
			const auto& chosen = distance(first) <= distance(second) ? first : second;
			a_x = chosen[0];
			a_y = chosen[1];
			a_z = chosen[2];
		}

		// The angles the actor's bone is sent this frame
		std::array<float, 3> LiveAngles(RE::TESObjectREFR* a_refr, std::string_view a_bone)
		{
			std::array<float, 3> angles{};
			const auto state = ActorState::Get(a_refr->GetHandle());
			const auto sampled = state ? state->sampled.With([](const auto& a_sampled) { return a_sampled; }) : nullptr;
			if (!sampled) {
				return angles;
			}
			auto& entries = Apply::Entries::GetSingleton();
			const auto& list = sampled->numbers[static_cast<std::size_t>(Apply::Kind::kBone)];
			for (std::size_t i = 0; i < angles.size(); ++i) {
				const auto id = entries.Find(Apply::Kind::kBone, std::format("{}.{}", a_bone, kProperties[i]));
				if (const auto it = id.IsValid() ? std::ranges::find(list, id.GetIndex(), &Apply::NumberSample::index) : list.end(); it != list.end()) {
					angles[i] = it->value;
				}
			}
			return angles;
		}

		// The handles over the game; a_only one of them, else all six. The rings about a_ringAxes; with all six a drag
		// turns the bone about its own axis and comes back as three angles, with one it is that angle's alone. The
		// arrows along a_posed's axes, the bone's own before its turns. A ring's dot, where given, the way its angle points
		bool DrawHandles(RE::NiAVObject* a_bone, std::array<float, 6>& a_values, int a_only, const std::array<RE::NiPoint3, 3>& a_ringAxes, const RE::NiMatrix3& a_posed, const std::array<std::optional<RE::NiPoint3>, 3>& a_dots = {})
		{
			auto* camera = RE::Main::WorldRootCamera();
			const auto centre = a_bone && camera ? ToScreen(camera, a_bone->world.translate) : std::nullopt;
			if (!centre) {
				g_drag.reset();
				return false;
			}
			const auto& world = a_bone->world;

			// The size in game units that is kRadius pixels there, from a step across the view
			auto view = world.translate - camera->world.translate;
			view.Unitize();
			auto across = view.Cross({ 0.f, 0.f, 1.f });
			if (across.Length() < 0.1f) {
				across = view.Cross({ 1.f, 0.f, 0.f });
			}
			across.Unitize();
			const auto side = ToScreen(camera, world.translate + across);
			const float pixelsPerUnit = side ? std::hypot(side->x - centre->x, side->y - centre->y) : 0.f;
			if (pixelsPerUnit < 1e-4f) {
				g_drag.reset();
				return false;
			}
			const float radius = kRadius / pixelsPerUnit;

			auto* parent = a_bone->parent;
			// A move is in the bone's own scale as well as its parent's
			const float parentScale = (parent && parent->world.scale > 0.f ? parent->world.scale : 1.f) * (a_bone->local.scale > 0.f ? a_bone->local.scale : 1.f);
			const std::array moveAxes{ a_posed.GetVectorX(), a_posed.GetVectorY(), a_posed.GetVectorZ() };
			const auto shown = [&](int a_handle) { return a_only < 0 || a_only == a_handle; };

			// What lies on the far side of the bone from the camera is drawn faint, so the gizmo reads in 3D
			const auto toCamera = camera->world.translate - world.translate;
			std::array<std::vector<ImVec2>, 3> rings;
			std::array<std::vector<bool>, 3> ringsBehind;
			std::array<std::optional<ImVec2>, 3> tips;
			for (int i = 0; i < 3; ++i) {
				if (shown(i)) {
					const auto& axis = a_ringAxes[i];
					auto u = axis.Cross(std::fabs(axis.z) < 0.9f ? RE::NiPoint3{ 0.f, 0.f, 1.f } : RE::NiPoint3{ 1.f, 0.f, 0.f });
					u.Unitize();
					const auto v = axis.Cross(u);
					for (int s = 0; s <= kSegments; ++s) {
						const float at = 2.f * std::numbers::pi_v<float> * s / kSegments;
						const auto offset = u * std::cos(at) + v * std::sin(at);
						if (const auto point = ToScreen(camera, world.translate + offset * radius)) {
							rings[i].push_back(*point);
							ringsBehind[i].push_back(offset.Dot(toCamera) < 0.f);
						}
					}
				}
				if (shown(3 + i)) {
					tips[i] = ToScreen(camera, world.translate + moveAxes[i] * (radius * kArrow));
				}
			}

			// What the mouse is over, an arrow before a ring, and not through a window
			const ImVec2 mouse = ImGui::GetIO().MousePos;
			int hovered = -1;
			if (!g_drag && !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow)) {
				float best = kGrab;
				for (int i = 0; i < 3; ++i) {
					if (tips[i]) {
						if (const float d = DistanceToSegment(mouse, *centre, *tips[i]); d < best) {
							best = d;
							hovered = 3 + i;
						}
					}
				}
				for (int i = 0; hovered < 0 && i < 3; ++i) {
					for (std::size_t s = 1; s < rings[i].size(); ++s) {
						if (const float d = DistanceToSegment(mouse, rings[i][s - 1], rings[i][s]); d < best) {
							best = d;
							hovered = i;
						}
					}
				}
			}

			if (hovered >= 0 && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
				Drag drag{ .handle = hovered, .mouse = mouse, .values = a_values, .centre = *centre };
				drag.turn.SetEulerAnglesXYZ(a_values[0], a_values[1], a_values[2]);
				if (hovered >= 3) {
					const auto& tip = *tips[hovered - 3];
					drag.axis = ImVec2((tip.x - centre->x) / (radius * kArrow), (tip.y - centre->y) / (radius * kArrow));
				} else {
					drag.sign = a_ringAxes[hovered].Dot(camera->world.translate - world.translate) > 0.f ? 1.f : -1.f;
					drag.angle = std::atan2(mouse.y - centre->y, mouse.x - centre->x);
				}
				g_drag = drag;
			}

			bool bChanged = false;
			if (g_drag && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
				g_drag.reset();
			} else if (g_drag) {
				const auto& drag = *g_drag;
				const auto before = a_values;
				a_values = drag.values;
				if (drag.handle >= 3) {
					// The mouse's way along the arrow on screen, in game units, then in the parent's
					const float squared = drag.axis.x * drag.axis.x + drag.axis.y * drag.axis.y;
					if (squared > 1e-6f) {
						const float units = ((mouse.x - drag.mouse.x) * drag.axis.x + (mouse.y - drag.mouse.y) * drag.axis.y) / squared;
						a_values[drag.handle] = drag.values[drag.handle] + units / parentScale;
					}
				} else {
					// Screen y runs down: a turn the camera sees anticlockwise lowers the angle on screen. The angles count
					// the other way to a right-handed turn
					const float turned = -std::remainder(std::atan2(mouse.y - drag.centre.y, mouse.x - drag.centre.x) - drag.angle, 2.f * std::numbers::pi_v<float>) * drag.sign;
					if (a_only < 0) {
						ToAngles(drag.turn * AxisTurn(drag.handle, turned), drag.values, a_values[0], a_values[1], a_values[2]);
					} else {
						a_values[drag.handle] = Wrap(drag.values[drag.handle] - turned);
					}
				}
				bChanged = a_values != before;
			}

			const int active = g_drag ? g_drag->handle : hovered;
			auto* draw = ImGui::GetForegroundDrawList();
			const auto faded = [](ImU32 a_colour) { return (a_colour & ~IM_COL32_A_MASK) | (90u << IM_COL32_A_SHIFT); };
			// The far side first, then the near side over it
			for (const bool bBehind : { true, false }) {
				for (int i = 0; i < 3; ++i) {
					const auto colour = active == i ? IM_COL32(255, 230, 90, 255) : kColours[i];
					// A segment is behind when both its ends are
					for (std::size_t s = 1; s < rings[i].size(); ++s) {
						if ((ringsBehind[i][s - 1] && ringsBehind[i][s]) == bBehind) {
							draw->AddLine(rings[i][s - 1], rings[i][s], bBehind ? faded(colour) : colour, active == i ? 3.f : 2.f);
						}
					}
					if (const auto dot = !bBehind && a_dots[i] && shown(i) ? ToScreen(camera, world.translate + *a_dots[i] * radius) : std::nullopt) {
						const bool bDotBehind = a_dots[i]->Dot(toCamera) < 0.f;
						draw->AddCircleFilled(*dot, 5.f, bDotBehind ? faded(colour) : colour);
						draw->AddCircle(*dot, 5.f, bDotBehind ? IM_COL32(0, 0, 0, 90) : IM_COL32(0, 0, 0, 200), 0, 1.5f);
					}
				}
				for (int i = 0; i < 3; ++i) {
					if (!tips[i] || (moveAxes[i].Dot(toCamera) < 0.f) != bBehind) {
						continue;
					}
					const auto full = active == 3 + i ? IM_COL32(255, 230, 90, 255) : kColours[i];
					const auto colour = bBehind ? faded(full) : full;
					draw->AddLine(*centre, *tips[i], colour, active == 3 + i ? 4.f : 2.5f);
					// An arrowhead past the tip, its corners softened by an outline of the same colour
					const ImVec2 along{ tips[i]->x - centre->x, tips[i]->y - centre->y };
					if (const float length = std::hypot(along.x, along.y); length > 1.f) {
						const ImVec2 d{ along.x / length, along.y / length };
						const ImVec2 n{ -d.y, d.x };
						const ImVec2 head[]{
							{ tips[i]->x + d.x * 12.f, tips[i]->y + d.y * 12.f },
							{ tips[i]->x + n.x * 6.f, tips[i]->y + n.y * 6.f },
							{ tips[i]->x - n.x * 6.f, tips[i]->y - n.y * 6.f },
						};
						draw->AddTriangleFilled(head[0], head[1], head[2], colour);
						draw->AddPolyline(head, 3, colour, ImDrawFlags_Closed, 2.5f);
					}
				}
			}
			draw->AddCircleFilled(*centre, 3.f, IM_COL32_WHITE);
			return bChanged;
		}
	}

	bool IsOn(RE::FormID a_actor, std::string_view a_bone)
	{
		return !g_target.owner && g_target.actor == a_actor && g_target.bone == a_bone;
	}

	void Toggle(RE::FormID a_actor, std::string_view a_bone)
	{
		g_target = IsOn(a_actor, a_bone) ? Target{} : Target{ a_actor, std::string(a_bone) };
		g_drag.reset();
	}

	bool IsOn(const void* a_owner)
	{
		return g_target.owner && g_target.owner == a_owner;
	}

	void Toggle(const void* a_owner, std::string_view a_bone, std::string_view a_property)
	{
		const auto it = std::ranges::find(kProperties, a_property);
		g_target = IsOn(a_owner) || it == kProperties.end() ? Target{} : Target{ 0, std::string(a_bone), a_owner, static_cast<int>(it - kProperties.begin()) };
		g_drag.reset();
	}

	std::optional<ImU32> ColourOf(std::string_view a_property)
	{
		const auto it = std::ranges::find(kProperties, a_property);
		return it != kProperties.end() ? std::optional(kColours[(it - kProperties.begin()) % 3]) : std::nullopt;
	}

	RE::FormID Actor()
	{
		return g_target.owner ? 0 : g_target.actor;
	}

	const std::string& Bone()
	{
		return g_target.bone;
	}

	bool Draw(RE::NiAVObject* a_bone, std::array<float, 6>& a_values)
	{
		if (!a_bone) {
			g_drag.reset();
			return false;
		}
		const auto& rotate = a_bone->world.rotate;
		RE::NiMatrix3 turn;
		turn.SetEulerAnglesXYZ(a_values[0], a_values[1], a_values[2]);
		return DrawHandles(a_bone, a_values, -1, { rotate.GetVectorX(), rotate.GetVectorY(), rotate.GetVectorZ() }, rotate * turn.Transpose());
	}

	bool DrawOne(RE::TESObjectREFR* a_refr, float& a_value)
	{
		auto* root = a_refr ? a_refr->Get3D(false) : nullptr;
		auto* bone = root && g_target.owner ? root->GetObjectByName(RE::BSFixedString(g_target.bone)) : nullptr;
		if (!bone) {
			g_drag.reset();
			return false;
		}
		// An angle's ring about the axis it alone turns: the bone's turn is x's, then y's, then z's, each about the frame
		// the ones before it leave, so x turns about the frame before any of them, y about the one after x, z about the
		// bone's own
		const auto live = LiveAngles(a_refr, g_target.bone);
		const auto& rotate = bone->world.rotate;
		RE::NiMatrix3 turn;
		turn.SetEulerAnglesXYZ(live[0], live[1], live[2]);
		RE::NiMatrix3 zTurn;
		zTurn.SetEulerAnglesXYZ(0.f, 0.f, live[2]);
		const auto beforeAll = rotate * turn.Transpose();
		const auto beforeZ = rotate * zTurn.Transpose();
		// The dot: the axis after this one, turned by the value as the bone's turn has it; at 0 it is that axis before
		std::array<std::optional<RE::NiPoint3>, 3> dots;
		if (g_target.only < 3) {
			const std::array frames{ beforeAll, beforeZ * AxisTurn(1, live[1]), beforeZ };
			RE::NiMatrix3 own;
			own.SetEulerAnglesXYZ(g_target.only == 0 ? a_value : 0.f, g_target.only == 1 ? a_value : 0.f, g_target.only == 2 ? a_value : 0.f);
			const auto turned = frames[g_target.only] * own;
			const std::array axes{ turned.GetVectorX(), turned.GetVectorY(), turned.GetVectorZ() };
			dots[g_target.only] = axes[(g_target.only + 1) % 3];
		}
		std::array<float, 6> values{};
		values[g_target.only] = a_value;
		if (!DrawHandles(bone, values, g_target.only, { beforeAll.GetVectorX(), beforeZ.GetVectorY(), rotate.GetVectorZ() }, beforeAll, dots)) {
			return false;
		}
		a_value = values[g_target.only];
		return true;
	}
}
