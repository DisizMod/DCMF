#include "OverlayTransform.h"

#include "BodyMorph.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <map>
#include <numbers>
#include <queue>
#include <unordered_map>

namespace Apply::OverlayTransform
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		constexpr float kCmPerUnit = 1.4287f;
		constexpr std::uint32_t kAlphaSide = 128;  // the overlay's alpha as read back, for its centre and its reach
		constexpr float kPatchCap = 60.f;  // units: the farthest an overlay's own surface is looked for from its centre
		constexpr float kOpaque = 0.02f;
		constexpr std::uint32_t kMaxSide = 4096;
		constexpr std::uint32_t kDecalSide = 1024;  // the overlay as an image of its own, its reach to each edge
		constexpr auto kRetireAfter = std::chrono::seconds(1);  // a texture let go is kept while a frame may still draw it

		struct Uv
		{
			float u = 0.f;
			float v = 0.f;
		};

		// Where a target's rays start: its line in the skin's bind pose, and the ray at no offset
		struct Projector
		{
			RE::NiPoint3 origin;
			RE::NiPoint3 along;
			RE::NiPoint3 front;  // the ray at no turn
			RE::NiPoint3 side;  // along x front
			float length = 0.f;  // from the first bone to the second
			float start = 0.f;  // along the line, where the ray starts at no offset
			float angle = 0.f;  // round the line from front, the ray's at no offset
			float roll = 0.f;  // the overlay's turn at no rotation
		};

		// A transformation target: the line from one bone to the next
		struct BodyTarget
		{
			const char* name;
			const char* from;
			const char* to;
		};

		constexpr std::array kTargets{ BodyTarget{ "None", nullptr, nullptr }, BodyTarget{ "Root", nullptr, nullptr }, BodyTarget{ "Torso", "NPC Spine [Spn0]", "NPC Neck [Neck]" }, BodyTarget{ "Head", "NPC Neck [Neck]", "NPC Head [Head]" },
			BodyTarget{ "Left thigh", "NPC L Thigh [LThg]", "NPC L Calf [LClf]" }, BodyTarget{ "Right thigh", "NPC R Thigh [RThg]", "NPC R Calf [RClf]" },
			BodyTarget{ "Left calf", "NPC L Calf [LClf]", "NPC L Foot [Lft ]" }, BodyTarget{ "Right calf", "NPC R Calf [RClf]", "NPC R Foot [Rft ]" },
			BodyTarget{ "Left foot", "NPC L Foot [Lft ]", "NPC L Toe0 [LToe]" }, BodyTarget{ "Right foot", "NPC R Foot [Rft ]", "NPC R Toe0 [RToe]" },
			BodyTarget{ "Left upper arm", "NPC L UpperArm [LUar]", "NPC L Forearm [LLar]" }, BodyTarget{ "Right upper arm", "NPC R UpperArm [RUar]", "NPC R Forearm [RLar]" },
			BodyTarget{ "Left lower arm", "NPC L Forearm [LLar]", "NPC L Hand [LHnd]" }, BodyTarget{ "Right lower arm", "NPC R Forearm [RLar]", "NPC R Hand [RHnd]" },
			BodyTarget{ "Left hand", "NPC L Hand [LHnd]", "NPC L Finger20 [LF20]" }, BodyTarget{ "Right hand", "NPC R Hand [RHnd]", "NPC R Finger20 [RF20]" } };
		constexpr std::array kReveals{ "None", "Left to right", "Right to left", "Top to bottom", "Bottom to top", "Centre out" };
		constexpr std::uint32_t kRoot = 1;  // a vertical line through the actor's origin, starting where the overlay was painted

		struct Frame
		{
			RE::NiPoint3 x;
			RE::NiPoint3 y;
			RE::NiPoint3 n;
		};

		// The skin's surface: corners welded by position across UV seams, each triangle keeping its own UVs
		struct Mesh
		{
			std::vector<RE::NiPoint3> points;
			std::vector<RE::NiPoint3> normals;
			std::vector<std::vector<std::uint32_t>> neighbours;
			std::vector<std::array<std::uint32_t, 3>> tris;
			std::vector<std::array<Uv, 3>> uvs;
			std::vector<std::uint32_t> islands;  // the UV island each triangle is in
			std::vector<std::array<RE::NiPoint3, 2>> tangents;  // each triangle's directions of u and v
		};

		// Each point's place on a seed's tangent plane; a point not reached has an infinite distance
		struct Map
		{
			std::vector<float> distance;
			std::vector<Uv> at;
		};

		// A map's triangles by where they lie on its plane
		struct Layout
		{
			float cell = 1.f;
			Uv low;
			std::int32_t width = 0;
			std::int32_t height = 0;
			std::vector<std::vector<std::uint32_t>> cells;
		};

		struct Hit
		{
			std::uint32_t tri = 0;
			std::array<float, 3> weights{};
		};

		struct Corner
		{
			float target[2];
			float source[2];
			float m0[3];
			float m1[3];
			float m2[3];
			float plane[2];  // where on the overlay, its bounds from -1 to 1, for the reveal
		};

		struct Target
		{
			ComPtr<ID3D11Texture2D> texture;
			ComPtr<ID3D11ShaderResourceView> view;
			ComPtr<ID3D11RenderTargetView> target;
		};
	}

	struct State
	{
		const RE::BSGeometry* clone = nullptr;  // the layer's clone it was made for
		const void* source = nullptr;  // the vertex copy the mesh was read from
		std::uint32_t target = 0;  // the transformation target it is projected from
		Mesh mesh;
		bool bHome = false;
		Map flat;  // each point on the plane at the overlay's centre; its distance how far it lies off it
		Layout patch;  // the overlay's own surface, for what shows where
		Projector projector;
		std::array<float, 5> values{ -1.f, -1.f, -1.f, -1.f, -1.f };  // what the mapping was made for: rotation, offsets, scale, moved
		std::vector<std::uint32_t> patchTris;
		Uv half{ 1.f, 1.f };  // half the opaque bounds on the plane
		std::array<float, 2> drawnReveal{ -1.f, -1.f };  // the reveal and its progress last drawn
		bool bNormal = false;  // the overlay brought its own normal map, moved with it
		bool bModelSpace = false;
		std::vector<Corner> corners;
		ComPtr<ID3D11Buffer> vertices;
		RE::NiPointer<RE::NiSourceTexture> diffuseSource;  // what the material had
		RE::NiPointer<RE::NiSourceTexture> normalSource;
		Target diffuse;
		Target normal;
		RE::NiPointer<RE::NiSourceTexture> diffuseWrap;
		RE::NiPointer<RE::NiSourceTexture> normalWrap;
		bool bDirty = true;
		ComPtr<ID3D11Texture2D> alphaReadback;  // the overlay's alpha asked of the GPU, read on a later frame
		Target decalDiffuse;  // the overlay as an image of its own: its centre in the middle, its reach to each edge
		Target decalNormal;  // its normals in each point's own frame on the plane
		bool bDecal = false;  // the mapping draws from the decal, not the overlay's own textures
		RE::NiPoint3 home;  // the plane at its centre
		Hit pivot;  // its centre on its own skin, or the texture's centre's when that is off it
		float reach = 0.f;  // TODO: drop once the transform works in game: the debug shape, in the skin's bind pose
		RE::NiPoint3 debugFrom, debugHit, debugRight, debugUp;
		bool bDebugHit = false;
		std::string error;  // said once; nothing more is tried until the layer or its target changes

		~State();
	};

	namespace
	{
		// ---- the surface ----

		bool ReadMesh(RE::BSGeometry* a_skin, Mesh& a_out, std::string& a_error)
		{
			using A = RE::BSGraphics::Vertex::Attribute;
			auto& runtime = a_skin->GetGeometryRuntimeData();
			const std::uint8_t* raw = nullptr;
			RE::BSGraphics::VertexDesc desc{};
			std::uint32_t count = 0;
			std::vector<std::uint32_t> corners;
			if (auto* partition = runtime.skinInstance ? runtime.skinInstance->skinPartition.get() : nullptr; partition && partition->numPartitions > 0) {
				// One buffer per partition, each the whole mesh's vertices and its own triangles
				count = partition->vertexCount;
				for (std::uint32_t p = 0; p < partition->numPartitions; ++p) {
					auto& one = partition->partitions[p];
					auto* buffer = one.buffData;
					if (!buffer || !buffer->rawVertexData) {
						continue;
					}
					raw = buffer->rawVertexData;
					desc = buffer->vertexDesc;
					// Read as BodyMorph reads them: each partition's triList indexes the shared buffer
					for (std::uint32_t i = 0; one.triList && i < one.triangles * 3u; ++i) {
						corners.push_back(one.triList[i]);
					}
				}
			} else if (auto* data = runtime.rendererData; data && a_skin->AsTriShape() && data->rawIndexData) {
				const auto& shape = a_skin->AsTriShape()->GetTrishapeRuntimeData();
				raw = data->rawVertexData;
				desc = data->vertexDesc;
				count = shape.vertexCount;
				for (std::uint32_t i = 0; i < shape.triangleCount * 3u; ++i) {
					corners.push_back(data->rawIndexData[i]);
				}
			}
			if (!raw || count == 0 || corners.empty()) {
				a_error = "the skin has no CPU copy of its vertices";
				return false;
			}
			const auto stride = desc.GetSize();
			const auto uvOffset = desc.GetAttributeOffset(A::VA_TEXCOORD0);
			if (uvOffset == 0 || uvOffset + 4 > stride) {
				a_error = "the skin's vertices have no UVs";
				return false;
			}
			const bool bHalves = BodyMorph::VertexPositionsAreHalves(desc);
			std::vector<RE::NiPoint3> positions(count);
			std::vector<Uv> uvs(count);
			for (std::uint32_t v = 0; v < count; ++v) {
				const auto* vertex = raw + static_cast<std::size_t>(v) * stride;
				BodyMorph::ReadVertexPosition(vertex, bHalves, positions[v].x, positions[v].y, positions[v].z);
				std::uint16_t uv[2];
				std::memcpy(uv, vertex + uvOffset, sizeof(uv));
				uvs[v] = { BodyMorph::Half(uv[0]), BodyMorph::Half(uv[1]) };
			}
			// A face's positions are its block's, as it is now
			if (auto* dynamic = a_skin->AsDynamicTriShape()) {
				auto& block = dynamic->GetDynamicTrishapeRuntimeData();
				const auto blockStride = block.dataSize / count;
				block.lock.Lock();
				if (block.dynamicData && blockStride >= sizeof(float) * 3) {
					const auto* bytes = static_cast<const std::uint8_t*>(block.dynamicData);
					for (std::uint32_t v = 0; v < count; ++v) {
						std::memcpy(&positions[v].x, bytes + static_cast<std::size_t>(v) * blockStride, sizeof(float) * 3);
					}
				}
				block.lock.Unlock();
			}

			// Welded by position, to a thousandth of a unit
			std::unordered_map<std::uint64_t, std::uint32_t> byPosition;
			std::vector<std::uint32_t> weld(count);
			for (std::uint32_t v = 0; v < count; ++v) {
				const auto q = [](float a_value) { return static_cast<std::uint64_t>(std::llround(a_value * 1000.f) & 0x1FFFFF); };
				const auto key = q(positions[v].x) | q(positions[v].y) << 21 | q(positions[v].z) << 42;
				const auto [it, bNew] = byPosition.try_emplace(key, static_cast<std::uint32_t>(a_out.points.size()));
				if (bNew) {
					a_out.points.push_back(positions[v]);
				}
				weld[v] = it->second;
			}

			// Islands: triangles sharing an unwelded corner share its UV
			std::vector<std::uint32_t> parent(count);
			std::iota(parent.begin(), parent.end(), 0u);
			const auto find = [&](std::uint32_t a_v) {
				while (parent[a_v] != a_v) {
					a_v = parent[a_v] = parent[parent[a_v]];
				}
				return a_v;
			};
			std::vector<std::array<std::uint32_t, 3>> kept;
			for (std::size_t i = 0; i + 2 < corners.size(); i += 3) {
				const std::array<std::uint32_t, 3> tri{ corners[i], corners[i + 1], corners[i + 2] };
				if (tri[0] >= count || tri[1] >= count || tri[2] >= count || weld[tri[0]] == weld[tri[1]] || weld[tri[1]] == weld[tri[2]] || weld[tri[0]] == weld[tri[2]]) {
					continue;
				}
				parent[find(tri[0])] = find(tri[1]);
				parent[find(tri[1])] = find(tri[2]);
				kept.push_back(tri);
			}

			const auto points = a_out.points.size();
			a_out.normals.assign(points, RE::NiPoint3{});
			a_out.neighbours.assign(points, {});
			for (const auto& tri : kept) {
				const std::array<std::uint32_t, 3> at{ weld[tri[0]], weld[tri[1]], weld[tri[2]] };
				const std::array<Uv, 3> uv{ uvs[tri[0]], uvs[tri[1]], uvs[tri[2]] };
				const auto e1 = a_out.points[at[1]] - a_out.points[at[0]];
				const auto e2 = a_out.points[at[2]] - a_out.points[at[0]];
				const auto face = e1.Cross(e2);
				for (const auto corner : at) {
					a_out.normals[corner] += face;
				}
				for (std::size_t k = 0; k < 3; ++k) {
					a_out.neighbours[at[k]].push_back(at[(k + 1) % 3]);
					a_out.neighbours[at[(k + 1) % 3]].push_back(at[k]);
				}
				const float du1 = uv[1].u - uv[0].u, dv1 = uv[1].v - uv[0].v;
				const float du2 = uv[2].u - uv[0].u, dv2 = uv[2].v - uv[0].v;
				const float r = du1 * dv2 - du2 * dv1;
				std::array<RE::NiPoint3, 2> tangent{};
				if (std::abs(r) > 1.0e-12f) {
					tangent[0] = (e1 * dv2 - e2 * dv1) / r;
					tangent[1] = (e2 * du1 - e1 * du2) / r;
				}
				a_out.tris.push_back(at);
				a_out.uvs.push_back(uv);
				a_out.islands.push_back(find(tri[0]));
				a_out.tangents.push_back(tangent);
			}
			for (auto& normal : a_out.normals) {
				if (normal.Unitize() == 0.f) {
					normal = { 0.f, 0.f, 1.f };
				}
			}
			for (auto& list : a_out.neighbours) {
				std::ranges::sort(list);
				list.erase(std::unique(list.begin(), list.end()), list.end());
			}
			if (a_out.tris.empty()) {
				a_error = "the skin has no triangles";
				return false;
			}
			return true;
		}

		// What the skin's vertices are read from: read again when it changes
		const void* VertexSourceOf(RE::BSGeometry* a_skin)
		{
			auto& runtime = a_skin->GetGeometryRuntimeData();
			if (runtime.skinInstance && runtime.skinInstance->skinPartition) {
				return runtime.skinInstance->skinPartition.get();
			}
			return runtime.rendererData;
		}

		Uv Mix(const std::array<Uv, 3>& a_uv, const std::array<float, 3>& a_weights)
		{
			return { a_uv[0].u * a_weights[0] + a_uv[1].u * a_weights[1] + a_uv[2].u * a_weights[2], a_uv[0].v * a_weights[0] + a_uv[1].v * a_weights[1] + a_uv[2].v * a_weights[2] };
		}

		RE::NiPoint3 Mix(const std::vector<RE::NiPoint3>& a_points, const std::array<std::uint32_t, 3>& a_tri, const std::array<float, 3>& a_weights)
		{
			return a_points[a_tri[0]] * a_weights[0] + a_points[a_tri[1]] * a_weights[1] + a_points[a_tri[2]] * a_weights[2];
		}

		// Where a point is in a triangle, by weight; none when outside it
		std::optional<std::array<float, 3>> Inside(const std::array<Uv, 3>& a_tri, Uv a_at)
		{
			const float u0 = a_tri[1].u - a_tri[0].u, v0 = a_tri[1].v - a_tri[0].v;
			const float u1 = a_tri[2].u - a_tri[0].u, v1 = a_tri[2].v - a_tri[0].v;
			const float u2 = a_at.u - a_tri[0].u, v2 = a_at.v - a_tri[0].v;
			const float d = u0 * v1 - u1 * v0;
			if (std::abs(d) < 1.0e-12f) {
				return std::nullopt;
			}
			const float b = (u2 * v1 - u1 * v2) / d;
			const float c = (u0 * v2 - u2 * v0) / d;
			const float a = 1.f - b - c;
			constexpr float kEdge = -1.0e-4f;
			if (a < kEdge || b < kEdge || c < kEdge) {
				return std::nullopt;
			}
			return std::array{ a, b, c };
		}

		// A bone's place in the skin's bind pose: its own when the skin is weighted to it, else the nearest weighted bone above it and the fixed offsets down to it
		std::optional<RE::NiPoint3> BindPlace(RE::NiSkinInstance* a_instance, const char* a_bone)
		{
			auto* data = a_instance->skinData.get();
			const auto weighted = [&](const RE::NiAVObject* a_node) -> std::optional<std::uint32_t> {
				for (std::uint32_t i = 0; a_node && i < data->GetBoneCount(); ++i) {
					if (a_instance->bones[i] == a_node) {
						return i;
					}
				}
				return std::nullopt;
			};
			RE::NiAVObject* node = nullptr;
			for (std::uint32_t i = 0; i < data->GetBoneCount() && !node; ++i) {
				if (a_instance->bones[i] && a_instance->bones[i]->name == a_bone) {
					node = a_instance->bones[i];
				}
			}
			if (!node && a_instance->rootParent) {
				node = a_instance->rootParent->GetObjectByName(a_bone);
			}
			RE::NiTransform below;  // from the weighted bone down to this one
			for (auto* at = node; at; at = at->parent) {
				if (const auto index = weighted(at)) {
					return data->GetBoneDataSkinToBone(*index).Invert() * below.translate;
				}
				below = at->local * below;
			}
			return std::nullopt;
		}

		// The target's line in the skin's bind pose, from its first bone to its second
		bool AxisOf(RE::BSGeometry* a_skin, std::uint32_t a_target, Projector& a_out, std::string& a_error)
		{
			auto* instance = a_skin->GetGeometryRuntimeData().skinInstance.get();
			if (!instance || !instance->skinData || !instance->bones) {
				a_error = "the skin has no bones";
				return false;
			}
			const auto& target = kTargets[a_target];
			const auto from = BindPlace(instance, target.from);
			const auto to = BindPlace(instance, target.to);
			if (!from || !to) {
				a_error = std::format("the skin is not weighted to '{}' or any bone above it", from ? target.to : target.from);
				return false;
			}
			auto along = *to - *from;
			a_out.length = along.Unitize();
			if (a_out.length == 0.f) {
				a_error = std::format("'{}' and '{}' are at one place", target.from, target.to);
				return false;
			}
			a_out.origin = *from;
			a_out.along = along;
			return true;
		}

		// The surface's directions at a point: towards a_right and up from it, and its normal
		Frame FrameAt(RE::NiPoint3 a_normal, const RE::NiPoint3& a_right)
		{
			a_normal.Unitize();
			auto x = a_right - a_normal * a_normal.Dot(a_right);
			if (x.Unitize() == 0.f) {
				x = std::abs(a_normal.x) < 0.9f ? RE::NiPoint3{ 1.f, 0.f, 0.f }.UnitCross(a_normal) : RE::NiPoint3{ 0.f, 1.f, 0.f }.UnitCross(a_normal);
			}
			return { x, a_normal.Cross(x), a_normal };
		}

		// The first triangle a ray from a_from along a_ray meets, and how far along it
		std::optional<std::pair<Hit, float>> Cast(const Mesh& a_mesh, const RE::NiPoint3& a_from, const RE::NiPoint3& a_ray)
		{
			std::optional<std::pair<Hit, float>> best;
			for (std::uint32_t t = 0; t < a_mesh.tris.size(); ++t) {
				const auto& tri = a_mesh.tris[t];
				const auto e1 = a_mesh.points[tri[1]] - a_mesh.points[tri[0]];
				const auto e2 = a_mesh.points[tri[2]] - a_mesh.points[tri[0]];
				const auto p = a_ray.Cross(e2);
				const float det = e1.Dot(p);
				if (std::abs(det) < 1.0e-9f) {
					continue;
				}
				const auto s = a_from - a_mesh.points[tri[0]];
				const float u = s.Dot(p) / det;
				const auto q = s.Cross(e1);
				const float v = a_ray.Dot(q) / det;
				const float along = e2.Dot(q) / det;
				if (u < 0.f || v < 0.f || u + v > 1.f || along <= 0.f || (best && along >= best->second)) {
					continue;
				}
				best = std::pair{ Hit{ t, { 1.f - u - v, u, v } }, along };
			}
			return best;
		}

		std::array<Uv, 3> PlacesOf(const Mesh& a_mesh, const Map& a_map, std::uint32_t a_tri)
		{
			const auto& tri = a_mesh.tris[a_tri];
			return { a_map.at[tri[0]], a_map.at[tri[1]], a_map.at[tri[2]] };
		}

		Layout Lay(const Mesh& a_mesh, const Map& a_map, const std::vector<std::uint32_t>& a_tris)
		{
			Layout out;
			if (a_tris.empty()) {
				return out;
			}
			Uv low{ std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
			Uv high{ std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest() };
			double edges = 0.;
			for (const auto t : a_tris) {
				const auto places = PlacesOf(a_mesh, a_map, t);
				for (const auto& place : places) {
					low = { (std::min)(low.u, place.u), (std::min)(low.v, place.v) };
					high = { (std::max)(high.u, place.u), (std::max)(high.v, place.v) };
				}
				edges += std::hypot(places[1].u - places[0].u, places[1].v - places[0].v);
			}
			const float area = (high.u - low.u) * (high.v - low.v);
			out.cell = (std::max)({ static_cast<float>(edges / a_tris.size()) * 2.f, std::sqrt(area / static_cast<float>(1 << 20)), 0.01f });
			out.low = low;
			out.width = static_cast<std::int32_t>((high.u - low.u) / out.cell) + 1;
			out.height = static_cast<std::int32_t>((high.v - low.v) / out.cell) + 1;
			out.cells.resize(static_cast<std::size_t>(out.width) * out.height);
			for (const auto t : a_tris) {
				const auto places = PlacesOf(a_mesh, a_map, t);
				const auto cellOf = [&](float a_value, float a_low, std::int32_t a_size) { return std::clamp(static_cast<std::int32_t>((a_value - a_low) / out.cell), 0, a_size - 1); };
				const auto u0 = cellOf((std::min)({ places[0].u, places[1].u, places[2].u }), low.u, out.width);
				const auto u1 = cellOf((std::max)({ places[0].u, places[1].u, places[2].u }), low.u, out.width);
				const auto v0 = cellOf((std::min)({ places[0].v, places[1].v, places[2].v }), low.v, out.height);
				const auto v1 = cellOf((std::max)({ places[0].v, places[1].v, places[2].v }), low.v, out.height);
				for (auto v = v0; v <= v1; ++v) {
					for (auto u = u0; u <= u1; ++u) {
						out.cells[static_cast<std::size_t>(v) * out.width + u].push_back(t);
					}
				}
			}
			return out;
		}

		std::optional<Hit> Locate(const Mesh& a_mesh, const Map& a_map, const Layout& a_layout, Uv a_at)
		{
			if (a_layout.cells.empty()) {
				return std::nullopt;
			}
			const auto u = static_cast<std::int32_t>(std::floor((a_at.u - a_layout.low.u) / a_layout.cell));
			const auto v = static_cast<std::int32_t>(std::floor((a_at.v - a_layout.low.v) / a_layout.cell));
			if (u < 0 || v < 0 || u >= a_layout.width || v >= a_layout.height) {
				return std::nullopt;
			}
			// The flattened surface can lie over itself: of the triangles under a place, the one nearest its plane
			std::optional<Hit> best;
			float bestDistance = std::numeric_limits<float>::infinity();
			for (const auto t : a_layout.cells[static_cast<std::size_t>(v) * a_layout.width + u]) {
				if (const auto weights = Inside(PlacesOf(a_mesh, a_map, t), a_at)) {
					const auto& tri = a_mesh.tris[t];
					const float distance = (std::max)({ a_map.distance[tri[0]], a_map.distance[tri[1]], a_map.distance[tri[2]] });
					if (distance < bestDistance) {
						bestDistance = distance;
						best = Hit{ t, *weights };
					}
				}
			}
			return best;
		}


		// The decal's plane across a ray: up along the target's line, right as seen from outside
		std::pair<RE::NiPoint3, RE::NiPoint3> DecalAxes(const Projector& a_projector, const RE::NiPoint3& a_ray)
		{
			auto up = a_projector.along - a_ray * a_ray.Dot(a_projector.along);
			if (up.Unitize() == 0.f) {
				up = a_projector.front;
			}
			auto right = (a_ray * -1.f).Cross(up);
			right.Unitize();
			return { right, up };
		}

		std::optional<Hit> LocateUv(const Mesh& a_mesh, Uv a_at)
		{
			for (std::uint32_t t = 0; t < a_mesh.tris.size(); ++t) {
				if (const auto weights = Inside(a_mesh.uvs[t], a_at)) {
					return Hit{ t, *weights };
				}
			}
			return std::nullopt;
		}

		float AlphaAt(const std::vector<float>& a_alpha, Uv a_uv)
		{
			const auto texel = [](float a_value) { return std::clamp(static_cast<std::int32_t>((a_value - std::floor(a_value)) * kAlphaSide), 0, static_cast<std::int32_t>(kAlphaSide) - 1); };
			return a_alpha[static_cast<std::size_t>(texel(a_uv.v)) * kAlphaSide + texel(a_uv.u)];
		}

		// A triangle's surface directions along u and v, made square to the normal
		std::pair<RE::NiPoint3, RE::NiPoint3> Square(const std::array<RE::NiPoint3, 2>& a_tangents, const RE::NiPoint3& a_normal)
		{
			auto t = a_tangents[0] - a_normal * a_normal.Dot(a_tangents[0]);
			if (t.Unitize() == 0.f) {
				t = std::abs(a_normal.x) < 0.9f ? RE::NiPoint3{ 1.f, 0.f, 0.f }.UnitCross(a_normal).Cross(a_normal) : RE::NiPoint3{ 0.f, 1.f, 0.f }.UnitCross(a_normal).Cross(a_normal);
				t.Unitize();
			}
			auto b = a_tangents[1] - a_normal * a_normal.Dot(a_tangents[1]) - t * t.Dot(a_tangents[1]);
			if (b.Unitize() == 0.f) {
				b = a_normal.Cross(t);
			}
			return { t, b };
		}

		// ---- the skin laid flat ----

		// How far along the skin each point is from a point on it, by its edges; past a_radius not followed
		std::vector<float> AlongSkin(const Mesh& a_mesh, const Hit& a_from, float a_radius)
		{
			std::vector<float> distance(a_mesh.points.size(), std::numeric_limits<float>::infinity());
			const auto from = Mix(a_mesh.points, a_mesh.tris[a_from.tri], a_from.weights);
			using Open = std::pair<float, std::uint32_t>;
			std::priority_queue<Open, std::vector<Open>, std::greater<>> open;
			for (const auto point : a_mesh.tris[a_from.tri]) {
				distance[point] = (a_mesh.points[point] - from).Length();
				open.emplace(distance[point], point);
			}
			while (!open.empty()) {
				const auto [at, point] = open.top();
				open.pop();
				if (at > distance[point] || at > a_radius) {
					continue;
				}
				for (const auto next : a_mesh.neighbours[point]) {
					if (const float further = at + (a_mesh.points[next] - a_mesh.points[point]).Length(); further < distance[next]) {
						distance[next] = further;
						open.emplace(further, next);
					}
				}
			}
			return distance;
		}

		double Dot(const std::vector<double>& a_a, const std::vector<double>& a_b)
		{
			double out = 0.;
			for (std::size_t i = 0; i < a_a.size(); ++i) {
				out += a_a[i] * a_b[i];
			}
			return out;
		}

		// Conjugate gradients for a_normal(x) = a_b, the matrix given by its product and scaled by its diagonal; a_fixed entries kept as they are
		template <class Product>
		void Solve(Product&& a_product, const std::vector<double>& a_diagonal, const std::vector<double>& a_b, const std::vector<std::uint8_t>& a_fixed, std::vector<double>& a_x, std::uint32_t a_iterations)
		{
			const auto n = a_x.size();
			std::vector<double> r(n), z(n), p(n), q(n);
			a_product(a_x, q);
			for (std::size_t i = 0; i < n; ++i) {
				r[i] = a_fixed[i] ? 0. : a_b[i] - q[i];
				z[i] = r[i] / a_diagonal[i];
			}
			p = z;
			double rz = Dot(r, z);
			const double stop = 1.0e-12 * (std::max)(Dot(a_b, a_b), Dot(r, r));
			for (std::uint32_t k = 0; k < a_iterations && Dot(r, r) > stop; ++k) {
				a_product(p, q);
				for (std::size_t i = 0; i < n; ++i) {
					q[i] = a_fixed[i] ? 0. : q[i];
				}
				const double pq = Dot(p, q);
				if (pq <= 0.) {
					break;
				}
				const double alpha = rz / pq;
				for (std::size_t i = 0; i < n; ++i) {
					a_x[i] += alpha * p[i];
					r[i] -= alpha * q[i];
					z[i] = r[i] / a_diagonal[i];
				}
				const double next = Dot(r, z);
				for (std::size_t i = 0; i < n; ++i) {
					p[i] = z[i] + next / rz * p[i];
				}
				rz = next;
			}
		}

		// The way on the skin a triangle's laid place grows along u
		RE::NiPoint3 AlongU(const Mesh& a_mesh, const std::vector<Uv>& a_places, std::uint32_t a_tri)
		{
			const auto& tri = a_mesh.tris[a_tri];
			const Uv q1{ a_places[tri[1]].u - a_places[tri[0]].u, a_places[tri[1]].v - a_places[tri[0]].v };
			const Uv q2{ a_places[tri[2]].u - a_places[tri[0]].u, a_places[tri[2]].v - a_places[tri[0]].v };
			const float det = q1.u * q2.v - q2.u * q1.v;
			if (std::abs(det) < 1.0e-12f) {
				return {};
			}
			return ((a_mesh.points[tri[1]] - a_mesh.points[tri[0]]) * q2.v - (a_mesh.points[tri[2]] - a_mesh.points[tri[0]]) * q1.v) / det;
		}

		// The skin within a_radius along it from a point, laid flat keeping its lengths as far as it can (LSCM, then ARAP), the point at 0, a_right along u and a_up along v
		std::vector<std::uint32_t> Unfold(const Mesh& a_mesh, const Hit& a_from, float a_radius, const RE::NiPoint3& a_right, const RE::NiPoint3& a_up, std::vector<Uv>& a_places)
		{
			const auto distance = AlongSkin(a_mesh, a_from, a_radius);
			std::vector<std::uint32_t> tris;
			std::vector<std::int32_t> local(a_mesh.points.size(), -1);
			std::vector<std::uint32_t> global;
			for (std::uint32_t t = 0; t < a_mesh.tris.size(); ++t) {
				const auto& tri = a_mesh.tris[t];
				if (t != a_from.tri && !std::ranges::all_of(tri, [&](std::uint32_t a_point) { return distance[a_point] <= a_radius; })) {
					continue;
				}
				tris.push_back(t);
				for (const auto point : tri) {
					if (local[point] < 0) {
						local[point] = static_cast<std::int32_t>(global.size());
						global.push_back(point);
					}
				}
			}
			const auto n = global.size();

			// Each triangle as it is, flat in its own plane, and its edges' cotangent weights
			struct Rest
			{
				std::array<std::size_t, 3> at;
				std::array<Uv, 3> x;
				std::array<double, 3> w;  // the edge across from each corner
				double area;
			};
			std::vector<Rest> rests;
			for (const auto t : tris) {
				const auto& tri = a_mesh.tris[t];
				auto e1 = a_mesh.points[tri[1]] - a_mesh.points[tri[0]];
				const auto e2 = a_mesh.points[tri[2]] - a_mesh.points[tri[0]];
				auto ey = e1.Cross(e2).Cross(e1);
				const float length = e1.Unitize();
				if (length == 0.f || ey.Unitize() == 0.f) {
					continue;
				}
				Rest rest{ { static_cast<std::size_t>(local[tri[0]]), static_cast<std::size_t>(local[tri[1]]), static_cast<std::size_t>(local[tri[2]]) }, { Uv{}, Uv{ length, 0.f }, Uv{ e2.Dot(e1), e2.Dot(ey) } }, {}, 0. };
				rest.area = 0.5 * length * rest.x[2].v;
				for (std::size_t k = 0; k < 3; ++k) {
					const auto& o = rest.x[k];
					const auto& a = rest.x[(k + 1) % 3];
					const auto& b = rest.x[(k + 2) % 3];
					const double au = a.u - o.u, av = a.v - o.v, bu = b.u - o.u, bv = b.v - o.v;
					rest.w[k] = 0.5 * (std::max)((au * bu + av * bv) / (au * bv - av * bu), 1.0e-3);  // obtuse angles kept just positive, else the solve can diverge
				}
				rests.push_back(rest);
			}

			// Start: on the plane at the point, two points pinned, as conformal as it can be (LSCM)
			const auto& from = a_mesh.tris[a_from.tri];
			const auto centre = Mix(a_mesh.points, from, a_from.weights);
			const auto nearest = static_cast<std::size_t>(local[from[std::distance(a_from.weights.begin(), std::ranges::max_element(a_from.weights))]]);
			std::size_t farthest = nearest;
			std::vector<double> x(2 * n);
			for (std::size_t i = 0; i < n; ++i) {
				const auto offset = a_mesh.points[global[i]] - centre;
				x[2 * i] = offset.Dot(a_right);
				x[2 * i + 1] = offset.Dot(a_up);
				farthest = distance[global[i]] > distance[global[farthest]] ? i : farthest;
			}
			std::vector<std::uint8_t> fixed(2 * n, 0);
			fixed[2 * nearest] = fixed[2 * nearest + 1] = fixed[2 * farthest] = fixed[2 * farthest + 1] = 1;
			{
				const auto coefficient = [&](const Rest& a_rest, std::size_t a_k) {
					const double scale = 1. / std::sqrt(2. * a_rest.area);
					const auto& a = a_rest.x[(a_k + 1) % 3];
					const auto& b = a_rest.x[(a_k + 2) % 3];
					return std::pair{ (b.u - a.u) * scale, (b.v - a.v) * scale };
				};
				// Its normal equations: each triangle's two rows, real and imaginary
				const auto normal = [&](const std::vector<double>& a_in, std::vector<double>& a_out) {
					std::ranges::fill(a_out, 0.);
					for (const auto& rest : rests) {
						double re = 0., im = 0.;
						for (std::size_t k = 0; k < 3; ++k) {
							const auto [ar, ai] = coefficient(rest, k);
							re += ar * a_in[2 * rest.at[k]] - ai * a_in[2 * rest.at[k] + 1];
							im += ai * a_in[2 * rest.at[k]] + ar * a_in[2 * rest.at[k] + 1];
						}
						for (std::size_t k = 0; k < 3; ++k) {
							const auto [ar, ai] = coefficient(rest, k);
							a_out[2 * rest.at[k]] += ar * re + ai * im;
							a_out[2 * rest.at[k] + 1] += -ai * re + ar * im;
						}
					}
				};
				std::vector<double> diagonal(2 * n, 1.0e-12);
				for (const auto& rest : rests) {
					for (std::size_t k = 0; k < 3; ++k) {
						const auto [ar, ai] = coefficient(rest, k);
						diagonal[2 * rest.at[k]] += ar * ar + ai * ai;
						diagonal[2 * rest.at[k] + 1] += ar * ar + ai * ai;
					}
				}
				Solve(normal, diagonal, std::vector<double>(2 * n, 0.), fixed, x, 2000);
			}

			// Then as rigid as it can be (ARAP): each triangle's best turn, then every point placed to fit them, one point pinned
			std::vector<double> diagonal(n, 1.0e-12);
			for (const auto& rest : rests) {
				for (std::size_t k = 0; k < 3; ++k) {
					diagonal[rest.at[(k + 1) % 3]] += rest.w[k];
					diagonal[rest.at[(k + 2) % 3]] += rest.w[k];
				}
			}
			const auto laplace = [&](const std::vector<double>& a_in, std::vector<double>& a_out) {
				std::ranges::fill(a_out, 0.);
				for (const auto& rest : rests) {
					for (std::size_t k = 0; k < 3; ++k) {
						const auto i = rest.at[(k + 1) % 3], j = rest.at[(k + 2) % 3];
						a_out[i] += rest.w[k] * (a_in[i] - a_in[j]);
						a_out[j] += rest.w[k] * (a_in[j] - a_in[i]);
					}
				}
			};
			std::vector<std::uint8_t> pinned(n, 0);
			pinned[nearest] = 1;
			std::vector<double> u(n), v(n), bu(n), bv(n);
			for (std::size_t i = 0; i < n; ++i) {
				u[i] = x[2 * i];
				v[i] = x[2 * i + 1];
			}
			for (std::uint32_t round = 0; round < 10; ++round) {
				std::ranges::fill(bu, 0.);
				std::ranges::fill(bv, 0.);
				for (const auto& rest : rests) {
					double s00 = 0., s01 = 0., s10 = 0., s11 = 0.;
					for (std::size_t k = 0; k < 3; ++k) {
						const auto i = rest.at[(k + 1) % 3], j = rest.at[(k + 2) % 3];
						const double du = u[i] - u[j], dv = v[i] - v[j];
						const double xu = rest.x[(k + 1) % 3].u - rest.x[(k + 2) % 3].u, xv = rest.x[(k + 1) % 3].v - rest.x[(k + 2) % 3].v;
						s00 += rest.w[k] * du * xu;
						s01 += rest.w[k] * du * xv;
						s10 += rest.w[k] * dv * xu;
						s11 += rest.w[k] * dv * xv;
					}
					const double turn = std::atan2(s10 - s01, s00 + s11), cos = std::cos(turn), sin = std::sin(turn);
					for (std::size_t k = 0; k < 3; ++k) {
						const auto i = rest.at[(k + 1) % 3], j = rest.at[(k + 2) % 3];
						const double xu = rest.x[(k + 1) % 3].u - rest.x[(k + 2) % 3].u, xv = rest.x[(k + 1) % 3].v - rest.x[(k + 2) % 3].v;
						const double ru = rest.w[k] * (cos * xu - sin * xv), rv = rest.w[k] * (sin * xu + cos * xv);
						bu[i] += ru;
						bv[i] += rv;
						bu[j] -= ru;
						bv[j] -= rv;
					}
				}
				Solve(laplace, diagonal, bu, pinned, u, 1000);
				Solve(laplace, diagonal, bv, pinned, v, 1000);
			}

			// The point to 0, turned so a_right lies along u; a_up along -v means it came out mirrored
			for (std::size_t i = 0; i < n; ++i) {
				a_places[global[i]] = { static_cast<float>(u[i]), static_cast<float>(v[i]) };
			}
			const auto c = Mix(std::array{ a_places[from[0]], a_places[from[1]], a_places[from[2]] }, a_from.weights);
			const auto e1 = a_mesh.points[from[1]] - a_mesh.points[from[0]];
			const auto e2 = a_mesh.points[from[2]] - a_mesh.points[from[0]];
			const Uv q1{ a_places[from[1]].u - a_places[from[0]].u, a_places[from[1]].v - a_places[from[0]].v };
			const Uv q2{ a_places[from[2]].u - a_places[from[0]].u, a_places[from[2]].v - a_places[from[0]].v };
			const float g00 = e1.Dot(e1), g01 = e1.Dot(e2), g11 = e2.Dot(e2), det = g00 * g11 - g01 * g01;
			const auto image = [&](const RE::NiPoint3& a_d) {
				const float h0 = e1.Dot(a_d), h1 = e2.Dot(a_d);
				const float a0 = (g11 * h0 - g01 * h1) / det, a1 = (g00 * h1 - g01 * h0) / det;
				return Uv{ q1.u * a0 + q2.u * a1, q1.v * a0 + q2.v * a1 };
			};
			const auto right = image(a_right);
			const auto up = image(a_up);
			const float mirror = right.u * up.v - right.v * up.u < 0.f ? -1.f : 1.f;
			const float turn = std::atan2(mirror * right.v, right.u), cos = std::cos(turn), sin = std::sin(turn);
			for (std::size_t i = 0; i < n; ++i) {
				auto& place = a_places[global[i]];
				const float a = place.u - c.u, b = mirror * (place.v - c.v);
				place = { cos * a + sin * b, -sin * a + cos * b };
			}
			return tris;
		}

		// ---- the GPU ----

		constexpr const char kShader[] = R"(
cbuffer Params : register(b0)
{
    float Mode; float Effect; float Progress; float Clip;
};

Texture2D    Source : register(t0);
SamplerState Linear : register(s0);

struct VSIn  { float2 target : POSITION; float2 source : TEXCOORD0; float3 m0 : TEXCOORD1; float3 m1 : TEXCOORD2; float3 m2 : TEXCOORD3; float2 plane : TEXCOORD4; };
struct VSOut { float4 pos : SV_Position; float2 source : TEXCOORD0; float3 m0 : TEXCOORD1; float3 m1 : TEXCOORD2; float3 m2 : TEXCOORD3; float2 plane : TEXCOORD4; };

VSOut VS(VSIn i)
{
    VSOut o;
    o.pos = float4(i.target.x * 2.0 - 1.0, 1.0 - i.target.y * 2.0, 0.0, 1.0);
    o.source = i.source;
    o.m0 = i.m0;
    o.m1 = i.m1;
    o.m2 = i.m2;
    o.plane = i.plane;
    return o;
}

float4 PS(VSOut i) : SV_Target
{
    float4 s = Source.Sample(Linear, i.source);
    // A decal is nothing past its edges
    if (Clip > 0.5 && (any(i.source < 0.0) || any(i.source > 1.0))) { s.a = 0.0; }
    // The reveal, over the overlay's bounds from -1 to 1, up positive; its edge a tenth of the way soft
    float t = 0.0;
    if (Effect > 0.5 && Effect < 1.5) { t = i.plane.x * 0.5 + 0.5; }
    else if (Effect < 2.5) { t = 0.5 - i.plane.x * 0.5; }
    else if (Effect < 3.5) { t = 0.5 - i.plane.y * 0.5; }
    else if (Effect < 4.5) { t = i.plane.y * 0.5 + 0.5; }
    else if (Effect < 5.5) { t = length(i.plane) * 0.70710678; }
    s.a *= Effect < 0.5 ? 1.0 :saturate((Progress * 1.1 - t) / 0.1);
    if (Mode < 0.5) { return s; }
    // A normal: 1 tangent space to tangent space, 2 model space to model space, 3 model space to tangent space, 4 tangent space to model space; model space keeps z in green
    bool readMs = Mode > 1.5 && Mode < 3.5;
    bool writeMs = (Mode > 1.5 && Mode < 2.5) || Mode > 3.5;
    float3 n = (readMs ? s.xzy : s.xyz) * 2.0 - 1.0;
    n = normalize(float3(dot(i.m0, n), dot(i.m1, n), dot(i.m2, n))) * 0.5 + 0.5;
    return float4(writeMs ? n.xzy : n, s.a);
}
)";

		ComPtr<ID3D11VertexShader> g_vs;
		ComPtr<ID3D11PixelShader> g_ps;
		ComPtr<ID3D11InputLayout> g_layout;
		ComPtr<ID3D11Buffer> g_constants;
		ComPtr<ID3D11RasterizerState> g_rasterizer;
		ComPtr<ID3D11BlendState> g_opaque;
		ComPtr<ID3D11DepthStencilState> g_noDepth;
		ComPtr<ID3D11SamplerState> g_sampler;
		bool g_bPipelineFailed = false;

		bool EnsurePipeline(ID3D11Device* a_device)
		{
			if (g_vs) {
				return true;
			}
			if (g_bPipelineFailed) {
				return false;
			}
			ComPtr<ID3DBlob> vs, ps, errors;
			if (FAILED(::D3DCompile(kShader, sizeof(kShader) - 1, "OverlayTransform", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, &errors)) ||
				FAILED(::D3DCompile(kShader, sizeof(kShader) - 1, "OverlayTransform", nullptr, nullptr, "PS", "ps_5_0", 0, 0, &ps, &errors))) {
				g_bPipelineFailed = true;
				logger::error("overlay transform: shader: {}", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
				return false;
			}
			bool ok = SUCCEEDED(a_device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &g_vs)) &&
			          SUCCEEDED(a_device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &g_ps));
			const D3D11_INPUT_ELEMENT_DESC layout[]{
				{ "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(Corner, target), D3D11_INPUT_PER_VERTEX_DATA, 0 },
				{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(Corner, source), D3D11_INPUT_PER_VERTEX_DATA, 0 },
				{ "TEXCOORD", 1, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Corner, m0), D3D11_INPUT_PER_VERTEX_DATA, 0 },
				{ "TEXCOORD", 2, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Corner, m1), D3D11_INPUT_PER_VERTEX_DATA, 0 },
				{ "TEXCOORD", 3, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Corner, m2), D3D11_INPUT_PER_VERTEX_DATA, 0 },
				{ "TEXCOORD", 4, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(Corner, plane), D3D11_INPUT_PER_VERTEX_DATA, 0 },
			};
			ok = ok && SUCCEEDED(a_device->CreateInputLayout(layout, 6, vs->GetBufferPointer(), vs->GetBufferSize(), &g_layout));
			D3D11_BUFFER_DESC constants{};
			constants.ByteWidth = 16;
			constants.Usage = D3D11_USAGE_DYNAMIC;
			constants.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			constants.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			ok = ok && SUCCEEDED(a_device->CreateBuffer(&constants, nullptr, &g_constants));
			D3D11_RASTERIZER_DESC rasterizer{};
			rasterizer.FillMode = D3D11_FILL_SOLID;
			rasterizer.CullMode = D3D11_CULL_NONE;
			rasterizer.DepthClipEnable = TRUE;
			ok = ok && SUCCEEDED(a_device->CreateRasterizerState(&rasterizer, &g_rasterizer));
			D3D11_BLEND_DESC opaque{};
			opaque.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
			ok = ok && SUCCEEDED(a_device->CreateBlendState(&opaque, &g_opaque));
			D3D11_DEPTH_STENCIL_DESC depth{};
			ok = ok && SUCCEEDED(a_device->CreateDepthStencilState(&depth, &g_noDepth));
			D3D11_SAMPLER_DESC sampler{};
			sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			sampler.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
			sampler.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
			sampler.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
			sampler.MaxLOD = D3D11_FLOAT32_MAX;
			ok = ok && SUCCEEDED(a_device->CreateSamplerState(&sampler, &g_sampler));
			if (!ok) {
				g_bPipelineFailed = true;
				g_vs.Reset();
				logger::error("overlay transform: could not build the pipeline");
			}
			return ok;
		}

		// The context's state our draw changes, put back after it so the engine's own record of it stays true
		struct SavedState
		{
			ComPtr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
			ComPtr<ID3D11DepthStencilView> dsv;
			D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
			UINT viewportCount = 0;
			ComPtr<ID3D11RasterizerState> rasterizer;
			ComPtr<ID3D11BlendState> blend;
			float blendFactor[4]{};
			UINT sampleMask = 0;
			ComPtr<ID3D11DepthStencilState> depth;
			UINT stencilRef = 0;
			ComPtr<ID3D11InputLayout> layout;
			ComPtr<ID3D11Buffer> vertexBuffer;
			UINT vertexStride = 0;
			UINT vertexOffset = 0;
			D3D11_PRIMITIVE_TOPOLOGY topology{};
			ComPtr<ID3D11VertexShader> vs;
			ComPtr<ID3D11PixelShader> ps;
			ComPtr<ID3D11GeometryShader> gs;
			ComPtr<ID3D11HullShader> hs;
			ComPtr<ID3D11DomainShader> ds;
			ComPtr<ID3D11Buffer> psConstants;
			ComPtr<ID3D11SamplerState> sampler;
			ComPtr<ID3D11ShaderResourceView> resource;

			explicit SavedState(ID3D11DeviceContext* a_ctx)
			{
				ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
				a_ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, &dsv);
				for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
					rtvs[i].Attach(targets[i]);
				}
				viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
				a_ctx->RSGetViewports(&viewportCount, viewports);
				a_ctx->RSGetState(&rasterizer);
				a_ctx->OMGetBlendState(&blend, blendFactor, &sampleMask);
				a_ctx->OMGetDepthStencilState(&depth, &stencilRef);
				a_ctx->IAGetInputLayout(&layout);
				a_ctx->IAGetVertexBuffers(0, 1, &vertexBuffer, &vertexStride, &vertexOffset);
				a_ctx->IAGetPrimitiveTopology(&topology);
				a_ctx->VSGetShader(&vs, nullptr, nullptr);
				a_ctx->PSGetShader(&ps, nullptr, nullptr);
				a_ctx->GSGetShader(&gs, nullptr, nullptr);
				a_ctx->HSGetShader(&hs, nullptr, nullptr);
				a_ctx->DSGetShader(&ds, nullptr, nullptr);
				a_ctx->PSGetConstantBuffers(0, 1, &psConstants);
				a_ctx->PSGetSamplers(0, 1, &sampler);
				a_ctx->PSGetShaderResources(0, 1, &resource);
			}

			void Restore(ID3D11DeviceContext* a_ctx)
			{
				ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
				for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
					targets[i] = rtvs[i].Get();
				}
				a_ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, dsv.Get());
				a_ctx->RSSetViewports(viewportCount, viewports);
				a_ctx->RSSetState(rasterizer.Get());
				a_ctx->OMSetBlendState(blend.Get(), blendFactor, sampleMask);
				a_ctx->OMSetDepthStencilState(depth.Get(), stencilRef);
				a_ctx->IASetInputLayout(layout.Get());
				ID3D11Buffer* vbs[]{ vertexBuffer.Get() };
				a_ctx->IASetVertexBuffers(0, 1, vbs, &vertexStride, &vertexOffset);
				a_ctx->IASetPrimitiveTopology(topology);
				a_ctx->VSSetShader(vs.Get(), nullptr, 0);
				a_ctx->PSSetShader(ps.Get(), nullptr, 0);
				a_ctx->GSSetShader(gs.Get(), nullptr, 0);
				a_ctx->HSSetShader(hs.Get(), nullptr, 0);
				a_ctx->DSSetShader(ds.Get(), nullptr, 0);
				ID3D11Buffer* pcb[]{ psConstants.Get() };
				a_ctx->PSSetConstantBuffers(0, 1, pcb);
				ID3D11SamplerState* samplers[]{ sampler.Get() };
				a_ctx->PSSetSamplers(0, 1, samplers);
				ID3D11ShaderResourceView* resources[]{ resource.Get() };
				a_ctx->PSSetShaderResources(0, 1, resources);
			}
		};

		ID3D11ShaderResourceView* ViewOf(const RE::NiSourceTexture* a_texture)
		{
			auto* renderer = a_texture ? a_texture->rendererTexture : nullptr;
			return renderer ? reinterpret_cast<ID3D11ShaderResourceView*>(renderer->resourceView) : nullptr;
		}

		std::pair<std::uint32_t, std::uint32_t> SizeOf(ID3D11ShaderResourceView* a_view)
		{
			ComPtr<ID3D11Resource> resource;
			a_view->GetResource(&resource);
			ComPtr<ID3D11Texture2D> texture;
			D3D11_TEXTURE2D_DESC desc{};
			if (resource && SUCCEEDED(resource.As(&texture))) {
				texture->GetDesc(&desc);
			}
			return { (std::min)(desc.Width, kMaxSide), (std::min)(desc.Height, kMaxSide) };
		}

		bool Create(ID3D11Device* a_device, Target& a_out, std::uint32_t a_width, std::uint32_t a_height, bool a_bMips)
		{
			const D3D11_TEXTURE2D_DESC desc{ a_width, a_height, a_bMips ? 0u : 1u, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0,
				a_bMips ? static_cast<UINT>(D3D11_RESOURCE_MISC_GENERATE_MIPS) : 0u };
			return SUCCEEDED(a_device->CreateTexture2D(&desc, nullptr, &a_out.texture)) && SUCCEEDED(a_device->CreateRenderTargetView(a_out.texture.Get(), nullptr, &a_out.target)) &&
			       SUCCEEDED(a_device->CreateShaderResourceView(a_out.texture.Get(), nullptr, &a_out.view));
		}

		// Corners into the target, sampling the source; cleared to a_clear first
		void Draw(ID3D11DeviceContext* a_ctx, const Target& a_target, ID3D11ShaderResourceView* a_source, ID3D11Buffer* a_vertices, UINT a_count, float a_mode, const float (&a_clear)[4], float a_effect = 0.f, float a_progress = 1.f, float a_clip = 0.f)
		{
			D3D11_TEXTURE2D_DESC desc{};
			a_target.texture->GetDesc(&desc);
			SavedState saved(a_ctx);
			ID3D11ShaderResourceView* none[]{ nullptr };
			a_ctx->PSSetShaderResources(0, 1, none);
			ID3D11RenderTargetView* rtvs[]{ a_target.target.Get() };
			a_ctx->OMSetRenderTargets(1, rtvs, nullptr);
			a_ctx->ClearRenderTargetView(a_target.target.Get(), a_clear);
			if (a_count > 0) {
				D3D11_VIEWPORT viewport{ 0.f, 0.f, static_cast<float>(desc.Width), static_cast<float>(desc.Height), 0.f, 1.f };
				a_ctx->RSSetViewports(1, &viewport);
				a_ctx->RSSetState(g_rasterizer.Get());
				a_ctx->OMSetBlendState(g_opaque.Get(), nullptr, 0xFFFFFFFF);
				a_ctx->OMSetDepthStencilState(g_noDepth.Get(), 0);
				a_ctx->IASetInputLayout(g_layout.Get());
				const UINT stride = sizeof(Corner);
				const UINT offset = 0;
				a_ctx->IASetVertexBuffers(0, 1, &a_vertices, &stride, &offset);
				a_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				a_ctx->VSSetShader(g_vs.Get(), nullptr, 0);
				a_ctx->PSSetShader(g_ps.Get(), nullptr, 0);
				a_ctx->GSSetShader(nullptr, nullptr, 0);
				a_ctx->HSSetShader(nullptr, nullptr, 0);
				a_ctx->DSSetShader(nullptr, nullptr, 0);
				D3D11_MAPPED_SUBRESOURCE mapped{};
				if (SUCCEEDED(a_ctx->Map(g_constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
					const float constants[4]{ a_mode, a_effect, a_progress, a_clip };
					std::memcpy(mapped.pData, constants, sizeof(constants));
					a_ctx->Unmap(g_constants.Get(), 0);
				}
				ID3D11Buffer* cbs[]{ g_constants.Get() };
				a_ctx->PSSetConstantBuffers(0, 1, cbs);
				ID3D11SamplerState* samplers[]{ g_sampler.Get() };
				a_ctx->PSSetSamplers(0, 1, samplers);
				a_ctx->PSSetShaderResources(0, 1, &a_source);
				a_ctx->Draw(a_count, 0);
			}
			saved.Restore(a_ctx);
			if (desc.MipLevels != 1) {
				a_ctx->GenerateMips(a_target.view.Get());
			}
		}

		ComPtr<ID3D11Buffer> MakeVertices(ID3D11Device* a_device, const std::vector<Corner>& a_corners)
		{
			ComPtr<ID3D11Buffer> out;
			if (a_corners.empty()) {
				return out;
			}
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = static_cast<UINT>(a_corners.size() * sizeof(Corner));
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
			const D3D11_SUBRESOURCE_DATA data{ a_corners.data(), 0, 0 };
			a_device->CreateBuffer(&desc, &data, &out);
			return out;
		}

		Corner Plain(Uv a_target, Uv a_source)
		{
			return { { a_target.u, a_target.v }, { a_source.u, a_source.v }, { 1.f, 0.f, 0.f }, { 0.f, 1.f, 0.f }, { 0.f, 0.f, 1.f } };
		}

		// The overlay's alpha, kAlphaSide square, copied where the CPU can read it once the GPU gets to it; none when it could not be
		ComPtr<ID3D11Texture2D> RequestAlpha(ID3D11Device* a_device, ID3D11DeviceContext* a_ctx, ID3D11ShaderResourceView* a_source)
		{
			Target readback;
			if (!Create(a_device, readback, kAlphaSide, kAlphaSide, false)) {
				return nullptr;
			}
			const std::vector<Corner> quad{ Plain({ 0.f, 0.f }, { 0.f, 0.f }), Plain({ 1.f, 0.f }, { 1.f, 0.f }), Plain({ 0.f, 1.f }, { 0.f, 1.f }), Plain({ 1.f, 0.f }, { 1.f, 0.f }),
				Plain({ 1.f, 1.f }, { 1.f, 1.f }), Plain({ 0.f, 1.f }, { 0.f, 1.f }) };
			const auto vertices = MakeVertices(a_device, quad);
			ComPtr<ID3D11Texture2D> staging;
			const D3D11_TEXTURE2D_DESC desc{ kAlphaSide, kAlphaSide, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0 };
			if (!vertices || FAILED(a_device->CreateTexture2D(&desc, nullptr, &staging))) {
				return nullptr;
			}
			const float clear[4]{ 0.f, 0.f, 0.f, 0.f };
			Draw(a_ctx, readback, a_source, vertices.Get(), static_cast<UINT>(quad.size()), 0.f, clear);
			a_ctx->CopyResource(staging.Get(), readback.texture.Get());
			return staging;
		}

		// The requested alpha, never waited for: none while the GPU is still on it, empty when it cannot be read
		std::optional<std::vector<float>> CollectAlpha(ID3D11DeviceContext* a_ctx, ID3D11Texture2D* a_staging)
		{
			D3D11_MAPPED_SUBRESOURCE mapped{};
			const auto result = a_ctx->Map(a_staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
			if (result == DXGI_ERROR_WAS_STILL_DRAWING) {
				return std::nullopt;
			}
			std::vector<float> out;
			if (FAILED(result)) {
				return out;
			}
			out.resize(static_cast<std::size_t>(kAlphaSide) * kAlphaSide);
			for (std::uint32_t y = 0; y < kAlphaSide; ++y) {
				const auto* row = static_cast<const std::uint8_t*>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch;
				for (std::uint32_t x = 0; x < kAlphaSide; ++x) {
					out[static_cast<std::size_t>(y) * kAlphaSide + x] = row[x * 4 + 3] / 255.f;
				}
			}
			a_ctx->Unmap(a_staging, 0);
			return out;
		}

		// The overlay's own surface drawn into an image of its own, its centre in the middle and its reach to each edge; a normal map's normals into each point's
		// own frame on the plane, a_mode as Draw takes it
		void MakeDecal(ID3D11Device* a_device, ID3D11DeviceContext* a_ctx, ID3D11ShaderResourceView* a_source, const State& a_state, Target& a_out, float a_mode)
		{
			const auto& mesh = a_state.mesh;
			std::vector<Corner> corners;
			corners.reserve(a_state.patchTris.size() * 3);
			for (const auto t : a_state.patchTris) {
				const auto& tri = mesh.tris[t];
				for (std::size_t k = 0; k < 3; ++k) {
					const auto& place = a_state.flat.at[tri[k]];
					auto corner = Plain({ 0.5f + place.u / (2.f * a_state.reach), 0.5f - place.v / (2.f * a_state.reach) }, mesh.uvs[t][k]);
					if (a_mode > 0.5f) {
						const auto& normal = mesh.normals[tri[k]];
						const auto frame = FrameAt(normal, AlongU(mesh, a_state.flat.at, t));
						std::array<RE::NiPoint3, 3> basis{ RE::NiPoint3{ 1.f, 0.f, 0.f }, RE::NiPoint3{ 0.f, 1.f, 0.f }, RE::NiPoint3{ 0.f, 0.f, 1.f } };
						if (a_mode < 1.5f) {
							const auto [ts, bs] = Square(mesh.tangents[t], normal);
							basis = { ts, bs, normal };
						}
						for (std::size_t j = 0; j < 3; ++j) {
							corner.m0[j] = frame.x.Dot(basis[j]);
							corner.m1[j] = frame.y.Dot(basis[j]);
							corner.m2[j] = frame.n.Dot(basis[j]);
						}
					}
					corners.push_back(corner);
				}
			}
			const auto vertices = MakeVertices(a_device, corners);
			if (!vertices || (!a_out.texture && !Create(a_device, a_out, kDecalSide, kDecalSide, true))) {
				return;
			}
			const float clear[4]{ 0.f, 0.f, 0.f, 0.f };
			const float flat[4]{ 0.5f, 0.5f, 1.f, 0.f };
			Draw(a_ctx, a_out, a_source, vertices.Get(), static_cast<UINT>(corners.size()), a_mode, a_mode > 0.5f ? flat : clear);
		}

		// ---- the engine's textures over ours ----

		// Never freed: a layer let go at exit may still hand its textures back
		auto& g_free = *new std::vector<RE::NiPointer<RE::NiSourceTexture>>;  // wrappers no layer draws; never let go, their destructor would unlink them from a list they are not on
		auto& g_retired = *new std::vector<std::pair<std::chrono::steady_clock::time_point, Target>>;

		// The engine texture over a target, built as Dynamic Sun Exposure builds its tan's
		RE::NiPointer<RE::NiSourceTexture> Wrap(const Target& a_target)
		{
			RE::NiPointer<RE::NiSourceTexture> engine;
			if (!g_free.empty()) {
				engine = std::move(g_free.back());
				g_free.pop_back();
			} else {
				auto* made = static_cast<RE::NiSourceTexture*>(RE::malloc(sizeof(RE::NiSourceTexture)));
				auto* renderer = static_cast<RE::BSGraphics::Texture*>(RE::malloc(sizeof(RE::BSGraphics::Texture)));
				if (!made || !renderer) {
					return nullptr;
				}
				std::memset(static_cast<void*>(made), 0, sizeof(RE::NiSourceTexture));
				std::memset(static_cast<void*>(renderer), 0, sizeof(RE::BSGraphics::Texture));
				if (!SKSE::stl::emplace_vtable(made)) {
					return nullptr;
				}
				renderer->refCount = 1;
				made->rendererTexture = renderer;
				made->name = "DCMF Overlay Transform";
				made->IncRefCount();  // ours for good
				engine = RE::NiPointer(made);
			}
			D3D11_TEXTURE2D_DESC desc{};
			a_target.texture->GetDesc(&desc);
			auto* renderer = engine->rendererTexture;
			a_target.texture->AddRef();
			a_target.view->AddRef();
			renderer->texture = reinterpret_cast<REX::W32::ID3D11Resource*>(a_target.texture.Get());
			renderer->resourceView = reinterpret_cast<REX::W32::ID3D11ShaderResourceView*>(a_target.view.Get());
			renderer->width = static_cast<std::uint16_t>(desc.Width);
			renderer->height = static_cast<std::uint16_t>(desc.Height);
			renderer->mips = static_cast<std::uint8_t>(desc.MipLevels);
			return engine;
		}

		void Unwrap(RE::NiPointer<RE::NiSourceTexture>& a_engine)
		{
			if (!a_engine) {
				return;
			}
			if (auto* renderer = a_engine->rendererTexture) {
				if (renderer->texture) {
					reinterpret_cast<IUnknown*>(renderer->texture)->Release();
				}
				if (renderer->resourceView) {
					reinterpret_cast<IUnknown*>(renderer->resourceView)->Release();
				}
				renderer->texture = nullptr;
				renderer->resourceView = nullptr;
			}
			g_free.push_back(std::move(a_engine));
		}

		void Flush()
		{
			const auto now = std::chrono::steady_clock::now();
			std::erase_if(g_retired, [&](const auto& a_retired) { return now - a_retired.first > kRetireAfter; });
		}

		// ---- a layer's overlay, moved ----

		// Its centre on the skin, its own surface flattened on the plane there, and where the target's rays start; the error says why not, none with false means try again later
		bool Home(State& a_state, RE::BSGeometry* a_skin, ID3D11Device* a_device, ID3D11DeviceContext* a_ctx, std::string& a_error)
		{
			auto* view = ViewOf(a_state.diffuseSource.get());
			if (!view) {
				return false;
			}
			if (!a_state.alphaReadback) {
				a_state.alphaReadback = RequestAlpha(a_device, a_ctx, view);
				if (!a_state.alphaReadback) {
					a_error = "the overlay's alpha could not be read";
				}
				return false;
			}
			const auto collected = CollectAlpha(a_ctx, a_state.alphaReadback.Get());
			if (!collected) {
				return false;
			}
			a_state.alphaReadback.Reset();
			const auto& alpha = *collected;
			if (alpha.empty()) {
				a_error = "the overlay's alpha could not be read";
				return false;
			}
			double weight = 0., cu = 0., cv = 0.;
			for (std::uint32_t y = 0; y < kAlphaSide; ++y) {
				for (std::uint32_t x = 0; x < kAlphaSide; ++x) {
					if (const float a = alpha[static_cast<std::size_t>(y) * kAlphaSide + x]; a > kOpaque) {
						weight += a;
						cu += a * (x + 0.5) / kAlphaSide;
						cv += a * (y + 0.5) / kAlphaSide;
					}
				}
			}
			if (weight <= 0.) {
				a_error = "the overlay has no opaque pixels";
				return false;
			}
			const Uv centre{ static_cast<float>(cu / weight), static_cast<float>(cv / weight) };
			auto hit = LocateUv(a_state.mesh, centre);
			// A centre between two pieces, as a pair of marks: the opaque pixel nearest it
			if (!hit) {
				float best = std::numeric_limits<float>::max();
				Uv nearest;
				for (std::uint32_t y = 0; y < kAlphaSide; ++y) {
					for (std::uint32_t x = 0; x < kAlphaSide; ++x) {
						const Uv at{ (x + 0.5f) / kAlphaSide, (y + 0.5f) / kAlphaSide };
						const float d = std::hypot(at.u - centre.u, at.v - centre.v);
						if (alpha[static_cast<std::size_t>(y) * kAlphaSide + x] > kOpaque && d < best && LocateUv(a_state.mesh, at)) {
							best = d;
							nearest = at;
						}
					}
				}
				hit = best < std::numeric_limits<float>::max() ? LocateUv(a_state.mesh, nearest) : std::nullopt;
			}
			if (!hit) {
				a_error = "the overlay's pixels fall on none of the skin's triangles";
				return false;
			}

			// The plane at its centre: up the texture, and right as seen from outside
			const auto& mesh = a_state.mesh;
			auto home = Mix(mesh.points, mesh.tris[hit->tri], hit->weights);
			auto normal = Mix(mesh.normals, mesh.tris[hit->tri], hit->weights);
			normal.Unitize();
			const auto [across, down] = Square(mesh.tangents[hit->tri], normal);
			const auto up = down * -1.f;
			auto right = (normal * -1.f).Cross(up);
			right.Unitize();

			// Every point flattened on it; its distance how far it lies off the plane
			auto& flat = a_state.flat;
			flat.at.assign(mesh.points.size(), {});
			flat.distance.assign(mesh.points.size(), 0.f);
			for (std::size_t p = 0; p < mesh.points.size(); ++p) {
				const auto offset = mesh.points[p] - home;
				flat.at[p] = { offset.Dot(right), offset.Dot(up) };
				flat.distance[p] = std::abs(offset.Dot(normal));
			}
			// The opaque triangles reached along the skin from the texture's centre
			const auto along = AlongSkin(mesh, *hit, kPatchCap);
			std::vector<std::uint32_t> opaque;
			float laid = 0.f;
			for (std::uint32_t t = 0; t < mesh.tris.size(); ++t) {
				const auto& tri = mesh.tris[t];
				const auto& uv = mesh.uvs[t];
				const float farthest = (std::max)({ along[tri[0]], along[tri[1]], along[tri[2]] });
				if (farthest <= kPatchCap && (AlphaAt(alpha, uv[0]) > kOpaque || AlphaAt(alpha, uv[1]) > kOpaque || AlphaAt(alpha, uv[2]) > kOpaque || AlphaAt(alpha, Mix(uv, { 1.f / 3.f, 1.f / 3.f, 1.f / 3.f })) > kOpaque)) {
					opaque.push_back(t);
					laid = (std::max)(laid, farthest);
				}
			}
			// Its own skin unfolded over the plane, the rest left on it
			const auto patch = Unfold(mesh, *hit, laid, right, up, flat.at);
			// Its centre on the skin: the middle of the opaque triangles' bounds on the plane, every point moved to it
			Uv low{ std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
			Uv high{ std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest() };
			for (const auto t : opaque) {
				for (const auto& place : PlacesOf(mesh, flat, t)) {
					low = { (std::min)(low.u, place.u), (std::min)(low.v, place.v) };
					high = { (std::max)(high.u, place.u), (std::max)(high.v, place.v) };
				}
			}
			a_state.pivot = *hit;
			if (!opaque.empty()) {
				const Uv middle{ (low.u + high.u) * 0.5f, (low.v + high.v) * 0.5f };
				for (auto& at : flat.at) {
					at = { at.u - middle.u, at.v - middle.v };
				}
				a_state.patch = Lay(mesh, flat, patch);
				if (const auto pivot = Locate(mesh, flat, a_state.patch, {})) {
					home = Mix(mesh.points, mesh.tris[pivot->tri], pivot->weights);
					a_state.pivot = *pivot;
				} else {
					home += right * middle.u + up * middle.v;  // between two marks: off its skin, so where the plane puts it
				}
			}
			// Its own surface: out from that centre to the farthest opaque pixel
			float extent = 0.f;
			for (const auto t : opaque) {
				for (const auto& place : PlacesOf(mesh, flat, t)) {
					extent = (std::max)(extent, std::hypot(place.u, place.v));
				}
			}
			a_state.reach = (std::max)(extent, 0.001f);
			a_state.home = home;
			a_state.patchTris = patch;
			a_state.half = opaque.empty() ? Uv{ 1.f, 1.f } : Uv{ (std::max)((high.u - low.u) * 0.5f, 0.001f), (std::max)((high.v - low.v) * 0.5f, 0.001f) };
			// No target: only revealed where it is
			if (a_state.target == 0) {
				a_state.bHome = true;
				return true;
			}

			// Where the rays start: the target's line, its front the actor's forward
			auto& projector = a_state.projector;
			if (a_state.target == kRoot) {
				projector.origin = {};
				projector.along = { 0.f, 0.f, 1.f };
			} else if (!AxisOf(a_skin, a_state.target, projector, a_error)) {
				return false;
			}
			const auto& target = kTargets[a_state.target];
			auto front = RE::NiPoint3{ 0.f, 1.f, 0.f } - projector.along * projector.along.y;
			if (front.Unitize() < 0.1f) {
				front = RE::NiPoint3{ 0.f, 0.f, 1.f } - projector.along * projector.along.z;  // a foot points forward: its front is its top
				front.Unitize();
			}
			projector.front = front;
			projector.side = projector.along.Cross(front);
			projector.start = 0.f;
			projector.angle = 0.f;
			projector.roll = 0.f;
			if (a_state.target == kRoot) {
				// Root starts where the overlay was painted, turned as it was
				auto offset = home - projector.origin;
				projector.start = offset.Dot(projector.along);
				offset = offset - projector.along * projector.start;
				projector.angle = std::atan2(offset.Dot(projector.side), offset.Dot(projector.front));
				const auto ray = projector.front * std::cos(projector.angle) + projector.side * std::sin(projector.angle);
				const auto [startRight, startUp] = DecalAxes(projector, ray);
				projector.roll = std::atan2(-up.Dot(startRight), up.Dot(startUp));
			} else {
				projector.start = (projector.length * 0.5f);
			}
			// TODO: drop once the transform works in game
			logger::info("overlay transform: home on {}: extent {:.1f}, patch {} triangles, start {:.1f}, angle {:.0f}", target.name, extent, patch.size(), projector.start, projector.angle * 180.f / std::numbers::pi_v<float>);
			// TODO: drop once the transform works in game: what the opaque part is made of, by how opaque and by UV island, on the plane from the pivot
			for (const float level : { kOpaque, 0.1f, 0.5f }) {
				const auto pixels = std::ranges::count_if(alpha, [&](float a_a) { return a_a > level; });
				std::map<std::uint32_t, std::pair<std::size_t, std::array<float, 4>>> islands;  // triangles, and low u, low v, high u, high v
				for (const auto t : opaque) {
					const auto& uv = mesh.uvs[t];
					if ((std::max)({ AlphaAt(alpha, uv[0]), AlphaAt(alpha, uv[1]), AlphaAt(alpha, uv[2]), AlphaAt(alpha, Mix(uv, { 1.f / 3.f, 1.f / 3.f, 1.f / 3.f })) }) <= level) {
						continue;
					}
					auto& [count, box] = islands.try_emplace(mesh.islands[t], 0, std::array{ std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest() }).first->second;
					++count;
					for (const auto& place : PlacesOf(mesh, flat, t)) {
						box = { (std::min)(box[0], place.u), (std::min)(box[1], place.v), (std::max)(box[2], place.u), (std::max)(box[3], place.v) };
					}
				}
				logger::info("overlay transform:   alpha > {:.2f}: {} of {} pixels, {} island(s)", level, pixels, alpha.size(), islands.size());
				for (const auto& [island, entry] : islands) {
					const auto& [count, box] = entry;
					logger::info("overlay transform:     island {}: {} triangles, u {:.1f} to {:.1f}, v {:.1f} to {:.1f}", island, count, box[0], box[2], box[1], box[3]);
				}
			}
			logger::info("overlay transform:   extent {:.1f}", extent);
			a_state.bHome = true;
			return true;
		}

		// Each shown corner's place on the overlay, for its colour and its reveal. Revealed where it is and not grown, every triangle as itself; else from the decal,
		// moved along the ray or where it is, grown from where its centre meets the skin through what faces the ray and reaches the decal. a_grow scales it from its centre
		void Remap(State& a_state, bool a_bMoved, float a_rotation, float a_x, float a_y, float a_grow)
		{
			const auto& mesh = a_state.mesh;
			const auto& projector = a_state.projector;
			a_state.corners.clear();
			a_state.bDecal = false;
			if (a_grow <= 0.f) {
				return;
			}
			if (!a_bMoved && a_grow == 1.f) {
				for (std::uint32_t t = 0; t < mesh.tris.size(); ++t) {
					for (std::size_t k = 0; k < 3; ++k) {
						const auto& place = a_state.flat.at[mesh.tris[t][k]];
						auto corner = Plain(mesh.uvs[t][k], mesh.uvs[t][k]);
						corner.plane[0] = place.u / a_state.half.u;
						corner.plane[1] = place.v / a_state.half.v;
						a_state.corners.push_back(corner);
					}
				}
				return;
			}
			// Laid flat where it shows: its own unfolding where it was, else the skin around where the ray meets it unfolded, the decal's right along u
			auto places = a_state.flat.at;
			auto shown = a_state.patchTris;
			float cos = 1.f, sin = 0.f;
			if (!a_bMoved && a_grow > 1.f) {
				// Grown past its own skin: the skin round its centre unfolded again, wider, its directions where it was
				const auto& pivot = a_state.pivot;
				const auto& tri = mesh.tris[pivot.tri];
				const auto offset = Mix(std::array{ a_state.flat.at[tri[0]], a_state.flat.at[tri[1]], a_state.flat.at[tri[2]] }, pivot.weights);
				const auto frame = FrameAt(Mix(mesh.normals, tri, pivot.weights), AlongU(mesh, a_state.flat.at, pivot.tri));
				shown = Unfold(mesh, pivot, (a_state.reach * a_grow + std::hypot(offset.u, offset.v)) * 1.2f, frame.x, frame.y, places);
				for (auto& place : places) {
					place = { place.u + offset.u, place.v + offset.v };
				}
			}
			if (a_bMoved) {
				const float angle = projector.angle + a_x * std::numbers::pi_v<float> / 180.f;
				const auto ray = projector.front * std::cos(angle) + projector.side * std::sin(angle);
				const auto from = projector.origin + projector.along * (projector.start + a_y / kCmPerUnit);
				const auto met = Cast(mesh, from, ray);
				a_state.debugFrom = from;  // TODO: drop once the transform works in game
				a_state.bDebugHit = met.has_value();
				if (!met) {
					return;  // the ray leaves the skin
				}
				const auto centre = from + ray * met->second;
				const auto [right, up] = DecalAxes(projector, ray);
				// Edge paths run up to about a sixth longer than the skin's own, so the unfolding reaches past the decal's rim
				shown = Unfold(mesh, met->first, a_state.reach * a_grow * 1.2f, right, up, places);
				const float roll = projector.roll + a_rotation * std::numbers::pi_v<float> / 180.f;
				cos = std::cos(roll);
				sin = std::sin(roll);
				a_state.debugHit = centre;  // TODO: drop once the transform works in game
				a_state.debugRight = (right * cos + up * sin) * a_state.reach;
				a_state.debugUp = (up * cos - right * sin) * a_state.reach;
			}
			// The turn and the growth undone
			for (auto& place : places) {
				place = { (cos * place.u + sin * place.v) / a_grow, (-sin * place.u + cos * place.v) / a_grow };
			}
			const float reach = a_state.reach;
			a_state.bDecal = true;
			for (const auto t : shown) {
				const auto& tri = mesh.tris[t];
				for (std::size_t k = 0; k < 3; ++k) {
					const auto& place = places[tri[k]];
					auto corner = Plain(mesh.uvs[t][k], { 0.5f + place.u / (2.f * reach), 0.5f - place.v / (2.f * reach) });
					corner.plane[0] = place.u / a_state.half.u;
					corner.plane[1] = place.v / a_state.half.v;
					if (a_state.bNormal) {
						// Out of the decal's frame into the surface where it shows
						const auto& normal = mesh.normals[tri[k]];
						const auto to = FrameAt(normal, AlongU(mesh, places, t));
						const auto turn = [&](const RE::NiPoint3& a_v) { return to.x * a_v.x + to.y * a_v.y + to.n * a_v.z; };
						std::array<RE::NiPoint3, 3> columns{ turn({ 1.f, 0.f, 0.f }), turn({ 0.f, 1.f, 0.f }), turn({ 0.f, 0.f, 1.f }) };
						if (!a_state.bModelSpace) {
							const auto [tt, bt] = Square(mesh.tangents[t], normal);
							for (auto& column : columns) {
								column = { tt.Dot(column), bt.Dot(column), normal.Dot(column) };
							}
						}
						for (std::size_t j = 0; j < 3; ++j) {
							corner.m0[j] = columns[j].x;
							corner.m1[j] = columns[j].y;
							corner.m2[j] = columns[j].z;
						}
					}
					a_state.corners.push_back(corner);
				}
			}
		}
	}

	State::~State()
	{
		Unwrap(diffuseWrap);
		Unwrap(normalWrap);
		const auto now = std::chrono::steady_clock::now();
		for (auto* target : { &diffuse, &normal, &decalDiffuse, &decalNormal }) {
			if (target->texture) {
				g_retired.emplace_back(now, std::move(*target));
			}
		}
	}

	std::optional<DebugShape> DebugOf(const OverlayLayer& a_layer)
	{
		const auto* state = a_layer.transform.get();
		auto* skin = a_layer.skin.get();
		auto* instance = skin ? skin->GetGeometryRuntimeData().skinInstance.get() : nullptr;
		if (!state || !state->bHome || !instance || !instance->skinData || !instance->bones) {
			return std::nullopt;
		}
		// The bind pose into the world by the bone the target starts at, or the nearest weighted one above it; Root by the pelvis
		auto* data = instance->skinData.get();
		if (state->target == 0) {
			return std::nullopt;
		}
		const char* bone = state->target == kRoot ? "NPC Pelvis [Pelv]" : kTargets[state->target].from;
		const RE::NiAVObject* node = instance->rootParent ? instance->rootParent->GetObjectByName(bone) : nullptr;
		for (; node; node = node->parent) {
			for (std::uint32_t i = 0; i < data->GetBoneCount(); ++i) {
				if (instance->bones[i] == node) {
					const auto toWorld = node->world * data->GetBoneDataSkinToBone(i);
					const auto turn = [&](const RE::NiPoint3& a_v) { return toWorld.rotate * a_v * toWorld.scale; };
					const auto& projector = state->projector;
					const float length = state->target == kRoot ? 20.f : projector.length;
					return DebugShape{ toWorld * projector.origin, toWorld * (projector.origin + projector.along * length), toWorld * state->debugFrom, toWorld * state->debugHit,
						turn(state->debugRight), turn(state->debugUp), state->bDebugHit };
				}
			}
		}
		return std::nullopt;
	}

	void* SurfaceOf(const OverlayLayer& a_layer)
	{
		return a_layer.transform && a_layer.transform->bHome ? a_layer.transform->decalDiffuse.view.Get() : nullptr;
	}

	const std::vector<std::string>& RevealNames()
	{
		static const std::vector<std::string> names(kReveals.begin(), kReveals.end());
		return names;
	}

	const std::vector<std::string>& TargetNames()
	{
		static const auto names = [] {
			std::vector<std::string> out;
			for (const auto& target : kTargets) {
				out.emplace_back(target.name);
			}
			return out;
		}();
		return names;
	}

	void Write(OverlayLayer& a_layer, std::uint32_t a_target, float a_rotation, float a_x, float a_y, float a_scale, std::uint32_t a_reveal, float a_progress)
	{
		Flush();
		auto* clone = a_layer.clone.get();
		auto* skin = a_layer.skin.get();
		auto* shader = clone ? netimmerse_cast<RE::BSLightingShaderProperty*>(clone->GetGeometryRuntimeData().shaderProperty.get()) : nullptr;
		auto* material = shader ? static_cast<RE::BSLightingShaderMaterialBase*>(shader->material) : nullptr;
		if (!material || !skin) {
			return;
		}
		auto& state = a_layer.transform;
		if (state && state->clone != clone) {
			state.reset();
		}
		// Neither moved, scaled nor being revealed: the overlay's own textures back; the search kept while the target stays
		a_target = a_target < kTargets.size() ? a_target : 0;
		a_reveal = a_reveal < kReveals.size() ? a_reveal : 0;
		a_progress = std::clamp(a_progress, 0.f, 1.f);
		const bool bMoved = a_target != 0 && !(a_target == kRoot && a_rotation == 0.f && a_x == 0.f && a_y == 0.f);
		const bool bReveal = a_reveal != 0 && a_progress < 1.f;
		a_scale = (std::max)(a_scale, 0.f);
		const bool bIdle = !bMoved && !bReveal && a_scale == 1.f;
		if (state && (bIdle || state->target != a_target)) {
			if (state->diffuseWrap && material->diffuseTexture.get() == state->diffuseWrap.get()) {
				material->diffuseTexture = state->diffuseSource;
			}
			if (state->normalWrap && material->normalTexture.get() == state->normalWrap.get()) {
				material->normalTexture = state->normalSource;
			}
			state->bDirty = true;
			if (state->target != a_target) {
				state.reset();
			}
		}
		if (bIdle) {
			return;
		}
		if (!state) {
			state = std::make_shared<State>();
			state->clone = clone;
			state->target = a_target;
		}
		if (!state->error.empty()) {
			return;
		}
		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		auto* device = renderer ? reinterpret_cast<ID3D11Device*>(renderer->GetRuntimeData().forwarder) : nullptr;
		auto* ctx = renderer ? reinterpret_cast<ID3D11DeviceContext*>(renderer->GetRuntimeData().context) : nullptr;
		if (!device || !ctx || !EnsurePipeline(device)) {
			return;
		}
		const auto fail = [&](std::string a_error) {
			state->error = std::move(a_error);
			logger::warn("overlay: '{}' on '{}' cannot be moved: {}", a_layer.item, skin->name.c_str(), state->error);
		};

		// What the material draws that is not ours is the overlay as it is now: drawn again from
		if (material->diffuseTexture.get() != state->diffuseWrap.get()) {
			state->diffuseSource = material->diffuseTexture;
			state->bDirty = true;
		}
		if (a_layer.bOwnNormal && material->normalTexture.get() != state->normalWrap.get()) {
			state->normalSource = material->normalTexture;
			state->bDirty = true;
		}
		// shortcut: a body morph that rewrites the same partition in place keeps the old surface; read again when morphs should move overlays
		if (const auto* source = VertexSourceOf(skin); source != state->source) {
			state->source = source;
			state->mesh = {};
			state->bHome = false;
			state->values.fill(-1.f);
			std::string error;
			if (!ReadMesh(skin, state->mesh, error)) {
				fail(std::move(error));
				return;
			}
		}
		if (!state->bHome) {
			std::string error;
			if (!Home(*state, skin, device, ctx, error)) {
				if (!error.empty()) {
					fail(std::move(error));
				}
				return;
			}
		}
		state->bNormal = a_layer.bOwnNormal && state->normalSource;
		state->bModelSpace = shader->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kModelSpaceNormals);
		if (const std::array values{ a_rotation, a_x, a_y, a_scale, bMoved ? 1.f : 0.f }; values != state->values) {
			state->values = values;
			const auto started = std::chrono::steady_clock::now();
			Remap(*state, bMoved, a_rotation, a_x, a_y, a_scale);
			state->vertices = MakeVertices(device, state->corners);
			// TODO: drop once the transform works in game
			logger::info("overlay transform: {} {} {}, scale {:.2f}: {} triangles in {:.1f} ms", a_rotation, a_x, a_y, a_scale, state->corners.size() / 3, std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - started).count());
			state->bDirty = true;
		}
		if (const std::array reveal{ bReveal ? static_cast<float>(a_reveal) : 0.f, a_progress }; reveal != state->drawnReveal) {
			state->drawnReveal = reveal;
			state->bDirty = true;
		}

		auto* diffuseView = ViewOf(state->diffuseSource.get());
		auto* normalView = state->bNormal ? ViewOf(state->normalSource.get()) : nullptr;
		if (!diffuseView || (state->bNormal && !normalView)) {
			return;  // still loading
		}
		const auto make = [&](Target& a_target, RE::NiPointer<RE::NiSourceTexture>& a_wrap, ID3D11ShaderResourceView* a_view) {
			if (a_target.texture) {
				return true;
			}
			const auto [width, height] = SizeOf(a_view);
			if (width == 0 || height == 0 || !Create(device, a_target, width, height, true) || !(a_wrap = Wrap(a_target))) {
				fail("its textures could not be created");
				return false;
			}
			return true;
		};
		if (!make(state->diffuse, state->diffuseWrap, diffuseView) || (state->bNormal && !make(state->normal, state->normalWrap, normalView))) {
			return;
		}
		// A provider's texture changes under the same pointer: drawn again every frame
		if (state->bDirty || !a_layer.diffuseProvider.empty() || (state->bNormal && !a_layer.normalProvider.empty())) {
			const auto count = static_cast<UINT>(state->vertices ? state->corners.size() : 0);
			const float clear[4]{ 0.f, 0.f, 0.f, 0.f };
			// Moved or grown: the overlay made a decal first, drawn from that
			if (state->bDecal) {
				MakeDecal(device, ctx, diffuseView, *state, state->decalDiffuse, 0.f);
				if (state->bNormal) {
					MakeDecal(device, ctx, normalView, *state, state->decalNormal, state->bModelSpace ? 3.f : 1.f);
				}
			}
			const float clip = state->bDecal ? 1.f : 0.f;
			auto* diffuseFrom = state->bDecal ? state->decalDiffuse.view.Get() : diffuseView;
			Draw(ctx, state->diffuse, diffuseFrom, diffuseFrom ? state->vertices.Get() : nullptr, diffuseFrom ? count : 0, 0.f, clear, state->drawnReveal[0], state->drawnReveal[1], clip);
			if (state->bNormal) {
				const float flat[4]{ 0.5f, 0.5f, 1.f, 0.f };
				auto* normalFrom = state->bDecal ? state->decalNormal.view.Get() : normalView;
				const float mode = state->bDecal ? (state->bModelSpace ? 4.f : 1.f) : (state->bModelSpace ? 2.f : 1.f);
				Draw(ctx, state->normal, normalFrom, normalFrom ? state->vertices.Get() : nullptr, normalFrom ? count : 0, mode, flat, state->drawnReveal[0], state->drawnReveal[1], clip);
			}
			state->bDirty = false;
		}
		material->diffuseTexture = state->diffuseWrap;
		if (state->bNormal) {
			material->normalTexture = state->normalWrap;
		}
	}
}
