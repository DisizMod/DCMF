#include "Preview.h"

#include <DirectXMath.h>
#include <DirectXPackedVector.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <CommCtrl.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <DDSTextureLoader.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <numbers>
#include <set>
#include <string_view>

using Microsoft::WRL::ComPtr;
using namespace DirectX;

namespace Preview
{
	namespace
	{
		struct Vertex
		{
			XMFLOAT3 position;
			XMFLOAT3 normal;
			XMFLOAT2 uv;
		};

		// One skin shape in the actor's space, the maps its texture set names, and its shine
		struct Shape
		{
			std::vector<Vertex> vertices;
			std::vector<std::uint32_t> indices;
			std::array<std::string, 4> maps;
			bool bModelSpace = false;
			bool bSoftLighting = false;
			float rolloff = 0.f;
			float glossiness = 1.f;
			XMFLOAT3 specularColor{ 1.f, 1.f, 1.f };
			float specularStrength = 1.f;
			float alphaTest = -1.f;
		};

		class Reader
		{
		public:
			explicit Reader(const std::vector<char>& a_bytes) :
				_bytes(a_bytes) {}

			std::size_t at = 0;

			bool Ok() const { return _bOk; }

			void Seek(std::size_t a_at)
			{
				at = a_at;
				_bOk = true;
			}

			template <class T>
			T Get()
			{
				T out{};
				if (_bOk && at + sizeof(T) <= _bytes.size()) {
					std::memcpy(&out, _bytes.data() + at, sizeof(T));
				} else {
					_bOk = false;
				}
				at += sizeof(T);
				return out;
			}

			void Skip(std::size_t a_count)
			{
				_bOk = _bOk && at + a_count <= _bytes.size();
				at += a_count;
			}

			std::string Sized()
			{
				const auto length = Get<std::uint32_t>();
				if (!_bOk || at + length > _bytes.size()) {
					_bOk = false;
					return {};
				}
				at += length;
				return std::string(_bytes.data() + at - length, length);
			}

			// a_count bytes from here, or none past the end
			const char* Span(std::size_t a_count) const { return _bOk && at + a_count <= _bytes.size() ? _bytes.data() + at : nullptr; }

		private:
			const std::vector<char>& _bytes;
			bool _bOk = true;
		};

		// SSE's packed vertices: the low nibble the size in dwords, each attribute's offset a nibble above it, the attributes from bit 44
		std::vector<Vertex> Unpack(const char* a_data, std::uint64_t a_desc, std::size_t a_stride, std::size_t a_count, bool& a_bNormals)
		{
			const auto flags = a_desc >> 44;
			const auto offset = [&](int a_attribute) { return static_cast<std::size_t>((a_desc >> (4 * a_attribute + 4)) & 0xF) * 4; };
			const auto half = [](const char* a_at) {
				std::uint16_t bits;
				std::memcpy(&bits, a_at, 2);
				return PackedVector::XMConvertHalfToFloat(bits);
			};
			a_bNormals = flags & 0x8;
			std::vector<Vertex> out(a_count);
			for (std::size_t i = 0; i < a_count; ++i) {
				const char* vertex = a_data + i * a_stride;
				auto& one = out[i];
				// SSE's positions are full floats whatever the flag says
				std::memcpy(&one.position, vertex + offset(0), 12);
				if (flags & 0x2) {
					one.uv = { half(vertex + offset(1)), half(vertex + offset(1) + 2) };
				}
				if (a_bNormals) {
					const auto* normal = reinterpret_cast<const unsigned char*>(vertex + offset(3));
					one.normal = { normal[0] / 127.5f - 1.f, normal[1] / 127.5f - 1.f, normal[2] / 127.5f - 1.f };
				}
			}
			return out;
		}

		// The shapes drawn with the skin tint (5) or FaceGen (4) shader and no blended alpha: brows, lashes and hair stay out
		using Bones = std::map<std::string, XMFLOAT4X4>;  // by lowercase name

		// Skinned shapes go on a_skeleton's bones, as the game binds them; a_nodes gets every node's place
		std::vector<Shape> ReadNif(const std::vector<char>& a_nif, const Bones& a_skeleton, const std::vector<std::uint32_t>& a_shaders, Bones* a_nodes = nullptr)
		{
			const auto line = std::string_view(a_nif.data(), (std::min)(a_nif.size(), std::size_t(64)));
			if (!line.starts_with("Gamebryo File Format, Version 20.2.0.7\n")) {
				return {};
			}
			Reader r(a_nif);
			r.at = 39;
			if (r.Get<std::uint32_t>() != 0x14020007 || r.Get<std::uint8_t>() != 1) {
				return {};
			}
			r.Get<std::uint32_t>();  // user version
			const auto blocks = r.Get<std::uint32_t>();
			if (r.Get<std::uint32_t>() != 100 || blocks > a_nif.size()) {
				return {};  // only SSE's stream
			}
			for (int i = 0; i < 3; ++i) {
				r.Skip(r.Get<std::uint8_t>());
			}
			std::vector<std::string> types(r.Get<std::uint16_t>());
			for (auto& type : types) {
				type = r.Sized();
			}
			std::vector<std::uint16_t> typeOf(blocks);
			for (auto& type : typeOf) {
				type = r.Get<std::uint16_t>();
			}
			std::vector<std::uint32_t> sizes(blocks);
			for (auto& size : sizes) {
				size = r.Get<std::uint32_t>();
			}
			std::vector<std::string> strings((std::min)(r.Get<std::uint32_t>(), static_cast<std::uint32_t>(a_nif.size())));
			r.Get<std::uint32_t>();  // longest string
			for (auto& string : strings) {
				string = r.Sized();
				std::ranges::transform(string, string.begin(), [](char a_c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(a_c))); });
			}
			r.Skip(std::size_t(r.Get<std::uint32_t>()) * 4);
			if (!r.Ok()) {
				return {};
			}
			std::vector<std::size_t> starts(blocks);
			for (std::uint32_t i = 0; i < blocks; ++i) {
				starts[i] = r.at;
				r.at += sizes[i];
			}
			const auto typeName = [&](std::int32_t a_ref) -> std::string_view {
				return a_ref >= 0 && static_cast<std::uint32_t>(a_ref) < blocks && typeOf[a_ref] < types.size() ? std::string_view(types[typeOf[a_ref]]) : std::string_view();
			};

			// NiObjectNET then NiAVObject: name, extra data, controller, flags, the transform, collision
			const auto readObject = [&]() {
				r.Get<std::uint32_t>();
				r.Skip(std::size_t(r.Get<std::uint32_t>()) * 4);
				r.Get<std::int32_t>();
				r.Get<std::uint32_t>();
				float t[3], m[9];
				for (auto& v : t) {
					v = r.Get<float>();
				}
				for (auto& v : m) {
					v = r.Get<float>();
				}
				const float s = r.Get<float>();
				r.Get<std::int32_t>();
				return XMMATRIX(m[0] * s, m[3] * s, m[6] * s, 0.f, m[1] * s, m[4] * s, m[7] * s, 0.f, m[2] * s, m[5] * s, m[8] * s, 0.f, t[0], t[1], t[2], 1.f);
			};

			std::vector<Shape> out;
			std::map<std::int32_t, XMFLOAT4X4> nodes;  // each node's place in the file
			std::map<std::int32_t, std::string> names;
			const auto readShape = [&](std::uint32_t a_block, const XMMATRIX& a_parent) {
				r.Seek(starts[a_block]);
				auto world = readObject() * a_parent;
				r.Skip(16);  // bounding sphere
				const auto skin = r.Get<std::int32_t>();
				const auto shader = r.Get<std::int32_t>();
				const auto alpha = r.Get<std::int32_t>();
				const auto desc = r.Get<std::uint64_t>();
				const std::size_t tris = r.Get<std::uint16_t>();
				const std::size_t count = r.Get<std::uint16_t>();
				const auto dataSize = r.Get<std::uint32_t>();
				const auto dataAt = r.at;
				if (!r.Ok() || typeName(shader) != "BSLightingShaderProperty") {
					return;
				}
				Shape shape;
				std::map<std::size_t, XMFLOAT4X4> bones;  // skin to actor, by the skin's bone index
				std::map<std::size_t, bool> placed;
				std::vector<std::array<std::pair<std::size_t, float>, 4>> influences;  // each vertex's bones and weights
				// Khajiit heads test alpha for their fur's edges
				if (alpha >= 0) {
					if (typeName(alpha) != "NiAlphaProperty") {
						return;
					}
					r.Seek(starts[alpha]);
					r.Get<std::uint32_t>();
					r.Skip(std::size_t(r.Get<std::uint32_t>()) * 4);
					r.Skip(4);  // controller
					const auto alphaFlags = r.Get<std::uint16_t>();
					const auto threshold = r.Get<std::uint8_t>();
					if (!r.Ok() || (alphaFlags & 1) || !(alphaFlags & 0x200)) {
						return;
					}
					shape.alphaTest = threshold / 255.f;
					r.Seek(dataAt);
				}
				bool bNormals = false;
				const std::size_t stride = static_cast<std::size_t>(desc & 0xF) * 4;
				std::size_t after = dataAt;
				if (dataSize > 0) {
					const auto* data = r.Span(count * stride + tris * 6);
					if (!data || stride == 0) {
						return;
					}
					shape.vertices = Unpack(data, desc, stride, count, bNormals);
					const char* triangles = data + count * stride;
					shape.indices.resize(tris * 3);
					for (std::size_t i = 0; i < shape.indices.size(); ++i) {
						std::uint16_t index;
						std::memcpy(&index, triangles + i * 2, 2);
						shape.indices[i] = index;
					}
					after += count * stride + tris * 6;
				} else if (typeName(skin) == "NiSkinInstance" || typeName(skin) == "BSDismemberSkinInstance") {
					// A skinned shape's vertices sit in its partition: one buffer, and each partition's triangles through its vertex map
					r.at = starts[skin];
					const auto skinData = r.Get<std::int32_t>();
					const auto partition = r.Get<std::int32_t>();
					r.Get<std::int32_t>();  // skeleton root
					std::vector<std::int32_t> boneRefs((std::min)(r.Get<std::uint32_t>(), blocks));
					for (auto& bone : boneRefs) {
						bone = r.Get<std::int32_t>();
					}
					// A vertex is in each of its bones' space, its own transform unused: the bone's place in the skeleton, else in the file
					if (r.Ok() && typeName(skinData) == "NiSkinData") {
						r.at = starts[skinData] + 52;  // the skin's transform
						const auto boneCount = r.Get<std::uint32_t>();
						const bool bWeights = r.Get<std::uint8_t>();
						for (std::uint32_t b = 0; b < boneCount && b < boneRefs.size() && r.Ok(); ++b) {
							float m[9], t[3];
							for (auto& v : m) {
								v = r.Get<float>();
							}
							for (auto& v : t) {
								v = r.Get<float>();
							}
							const float scale = r.Get<float>();
							r.Skip(16);  // bounding sphere
							r.Skip(bWeights ? std::size_t(r.Get<std::uint16_t>()) * 6 : 2);
							const auto name = names.find(boneRefs[b]);
							const auto skeleton = name != names.end() ? a_skeleton.find(name->second) : a_skeleton.end();
							const auto node = nodes.find(boneRefs[b]);
							if (skeleton == a_skeleton.end() && node == nodes.end()) {
								continue;
							}
							const auto toBone = XMMATRIX(m[0] * scale, m[3] * scale, m[6] * scale, 0.f, m[1] * scale, m[4] * scale, m[7] * scale, 0.f, m[2] * scale, m[5] * scale, m[8] * scale, 0.f, t[0], t[1], t[2], 1.f);
							XMStoreFloat4x4(&bones[b], toBone * XMLoadFloat4x4(skeleton != a_skeleton.end() ? &skeleton->second : &node->second));
							placed[b] = true;
						}
					}
					if (typeName(partition) != "NiSkinPartition") {
						return;
					}
					r.at = starts[partition];
					const auto parts = r.Get<std::uint32_t>();
					const auto bytes = r.Get<std::uint32_t>();
					const auto size = r.Get<std::uint32_t>();
					const auto partDesc = r.Get<std::uint64_t>();
					const auto* data = r.Span(bytes);
					if (!data || size == 0) {
						return;
					}
					shape.vertices = Unpack(data, partDesc, size, bytes / size, bNormals);
					influences.assign(shape.vertices.size(), {});
					r.Skip(bytes);
					for (std::uint32_t p = 0; p < parts && r.Ok(); ++p) {
						const std::size_t vertices = r.Get<std::uint16_t>();
						const std::size_t triangles = r.Get<std::uint16_t>();
						const std::size_t boneCount = r.Get<std::uint16_t>();
						const std::size_t strips = r.Get<std::uint16_t>();
						const std::size_t weights = r.Get<std::uint16_t>();
						std::vector<std::uint16_t> partBones(boneCount);
						for (auto& bone : partBones) {
							bone = r.Get<std::uint16_t>();
						}
						std::vector<std::uint16_t> map;
						if (r.Get<std::uint8_t>()) {
							map.resize(vertices);
							for (auto& v : map) {
								v = r.Get<std::uint16_t>();
							}
						}
						std::vector<float> weighting;
						if (r.Get<std::uint8_t>()) {
							weighting.resize(vertices * weights);
							for (auto& w : weighting) {
								w = r.Get<float>();
							}
						}
						std::vector<std::size_t> lengths(strips);
						for (auto& length : lengths) {
							length = r.Get<std::uint16_t>();
						}
						std::vector<std::uint16_t> local;
						if (r.Get<std::uint8_t>()) {
							if (strips == 0) {
								local.resize(triangles * 3);
								for (auto& v : local) {
									v = r.Get<std::uint16_t>();
								}
							}
							for (const auto length : lengths) {
								std::vector<std::uint16_t> strip(length);
								for (auto& v : strip) {
									v = r.Get<std::uint16_t>();
								}
								for (std::size_t i = 2; i < length; ++i) {
									if (strip[i - 2] != strip[i - 1] && strip[i - 1] != strip[i] && strip[i - 2] != strip[i]) {
										local.insert(local.end(), { strip[i - 2], strip[i - 1], strip[i] });
									}
								}
							}
						}
						std::vector<std::uint8_t> boneIndices;
						if (r.Get<std::uint8_t>()) {
							boneIndices.resize(vertices * weights);
							for (auto& index : boneIndices) {
								index = r.Get<std::uint8_t>();
							}
						}
						if (!weighting.empty() && !boneIndices.empty()) {
							for (std::size_t v = 0; v < vertices; ++v) {
								const std::size_t at = map.empty() ? v : map[v];
								for (std::size_t k = 0; k < weights && k < 4 && at < influences.size(); ++k) {
									if (const auto index = boneIndices[v * weights + k]; index < partBones.size()) {
										influences[at][k] = { partBones[index], weighting[v * weights + k] };
									}
								}
							}
						}
						r.Skip(2 + 8);  // LOD level and global buffer, then the partition's vertex desc
						std::vector<std::uint16_t> global(triangles * 3);
						for (auto& v : global) {
							v = r.Get<std::uint16_t>();
						}
						if (!map.empty() && std::ranges::all_of(local, [&](std::uint16_t a_index) { return a_index < map.size(); })) {
							for (const auto index : local) {
								shape.indices.push_back(map[index]);
							}
						} else {
							shape.indices.insert(shape.indices.end(), global.begin(), global.end());
						}
					}
					if (!r.Ok()) {
						return;
					}
				} else {
					return;
				}
				// A face's morphed positions over its packed ones
				if (typeName(static_cast<std::int32_t>(a_block)) == "BSDynamicTriShape") {
					r.at = after;
					if (const auto particles = r.Get<std::uint32_t>(); particles > 0) {
						r.Skip(count * 12 + tris * 6);
					}
					const auto dynamic = r.Get<std::uint32_t>() / 16;
					if (const auto* data = r.Span(std::size_t(dynamic) * 16); data && dynamic == shape.vertices.size()) {
						for (std::size_t i = 0; i < dynamic; ++i) {
							std::memcpy(&shape.vertices[i].position, data + i * 16, 12);
						}
					}
				}
				if (std::ranges::any_of(shape.indices, [&](std::uint32_t a_index) { return a_index >= shape.vertices.size(); }) || shape.indices.empty()) {
					return;
				}

				// Its shader: model space normals, its shine, and the maps its texture set names
				r.Seek(starts[shader]);
				const auto type = r.Get<std::uint32_t>();
				r.Get<std::uint32_t>();
				r.Skip(std::size_t(r.Get<std::uint32_t>()) * 4);
				r.Skip(4);  // controller
				const auto flags1 = r.Get<std::uint32_t>();
				shape.bModelSpace = flags1 & (1u << 12);
				shape.bSoftLighting = r.Get<std::uint32_t>() & (1u << 25);
				r.Skip(16);  // UV offset and scale
				const auto set = r.Get<std::int32_t>();
				r.Skip(12 + 4 + 4 + 4 + 4);  // emissive colour and multiple, clamp mode, alpha, refraction
				shape.glossiness = r.Get<float>();
				shape.specularColor = { r.Get<float>(), r.Get<float>(), r.Get<float>() };
				shape.specularStrength = r.Get<float>();
				shape.rolloff = r.Get<float>();  // lighting effect 1, the subsurface rolloff
				// A skin tint shape without the tint flag keeps its own texture, as 3BA's genitals do
				if (!r.Ok() || std::ranges::find(a_shaders, type) == a_shaders.end() || (type == 5 && !(flags1 & (1u << 21)))) {
					return;
				}
				if (typeName(set) == "BSShaderTextureSet") {
					r.at = starts[set];
					std::vector<std::string> textures((std::min)(r.Get<std::uint32_t>(), 16u));
					for (auto& texture : textures) {
						texture = r.Sized();
					}
					// TX00 diffuse, TX01 normal, TX07 specular, TX02 subsurface
					for (const auto [map, slot] : { std::pair{ 0, 0 }, std::pair{ 1, 1 }, std::pair{ 2, 7 }, std::pair{ 3, 2 } }) {
						if (static_cast<std::size_t>(slot) < textures.size()) {
							shape.maps[map] = textures[slot];
						}
					}
				}

				// Into the actor's space; normals of its own where the mesh has none
				const auto placeOf = [&](std::size_t a_vertex) {
					if (a_vertex < influences.size()) {
						XMMATRIX blend{};
						float total = 0.f;
						for (const auto [bone, weight] : influences[a_vertex]) {
							if (weight > 0.f && placed[bone]) {
								blend += XMLoadFloat4x4(&bones[bone]) * weight;
								total += weight;
							}
						}
						if (total > 0.f) {
							return blend / total;
						}
					}
					return world;
				};
				for (std::size_t i = 0; i < shape.vertices.size(); ++i) {
					XMStoreFloat3(&shape.vertices[i].position, XMVector3TransformCoord(XMLoadFloat3(&shape.vertices[i].position), placeOf(i)));
				}
				if (!bNormals) {
					std::vector<XMVECTOR> sums(shape.vertices.size(), XMVectorZero());
					for (std::size_t i = 0; i + 2 < shape.indices.size(); i += 3) {
						const auto a = XMLoadFloat3(&shape.vertices[shape.indices[i]].position);
						const auto b = XMLoadFloat3(&shape.vertices[shape.indices[i + 1]].position);
						const auto c = XMLoadFloat3(&shape.vertices[shape.indices[i + 2]].position);
						const auto face = XMVector3Cross(b - a, c - a);
						for (std::size_t k = 0; k < 3; ++k) {
							sums[shape.indices[i + k]] += face;
						}
					}
					for (std::size_t i = 0; i < sums.size(); ++i) {
						XMStoreFloat3(&shape.vertices[i].normal, XMVector3Normalize(sums[i]));
					}
				} else {
					for (std::size_t i = 0; i < shape.vertices.size(); ++i) {
						XMStoreFloat3(&shape.vertices[i].normal, XMVector3Normalize(XMVector3TransformNormal(XMLoadFloat3(&shape.vertices[i].normal), placeOf(i))));
					}
				}
				out.push_back(std::move(shape));
			};

			// From the root down through every node's children, the shapes read once every bone is placed
			std::set<std::uint32_t> seen;
			std::vector<std::pair<std::uint32_t, XMFLOAT4X4>> shapes;
			const auto walk = [&](auto&& a_self, std::uint32_t a_block, const XMMATRIX& a_parent) -> void {
				if (a_block >= blocks || !seen.insert(a_block).second) {
					return;
				}
				const auto type = typeName(static_cast<std::int32_t>(a_block));
				if (type == "BSTriShape" || type == "BSDynamicTriShape") {
					XMStoreFloat4x4(&shapes.emplace_back(a_block, XMFLOAT4X4{}).second, a_parent);
					return;
				}
				if (!type.ends_with("Node")) {
					return;
				}
				r.Seek(starts[a_block]);
				if (const auto name = r.Get<std::uint32_t>(); name < strings.size()) {
					names[static_cast<std::int32_t>(a_block)] = strings[name];
				}
				r.Seek(starts[a_block]);
				const auto world = readObject() * a_parent;
				XMStoreFloat4x4(&nodes[static_cast<std::int32_t>(a_block)], world);
				if (a_nodes && names.contains(static_cast<std::int32_t>(a_block))) {
					XMStoreFloat4x4(&(*a_nodes)[names[static_cast<std::int32_t>(a_block)]], world);
				}
				std::vector<std::int32_t> children(r.Ok() ? (std::min)(r.Get<std::uint32_t>(), blocks) : 0);
				for (auto& child : children) {
					child = r.Get<std::int32_t>();
				}
				if (!r.Ok()) {
					return;
				}
				for (const auto child : children) {
					if (child >= 0) {
						a_self(a_self, static_cast<std::uint32_t>(child), world);
					}
				}
			};
			if (blocks > 0) {
				walk(walk, 0, XMMatrixIdentity());
			}
			for (const auto& [block, parent] : shapes) {
				readShape(block, XMLoadFloat4x4(&parent));
			}
			return out;
		}

		constexpr char kShader[] = R"(
cbuffer View : register(b0)
{
	float4x4 viewProjection;
	float3 light;
	float pad0;
	float3 eye;
	float pad1;
};
cbuffer Material : register(b1)
{
	float3 specularColor;
	float glossiness;
	float specularStrength;
	uint flags;  // 1 diffuse, 2 normal, 4 specular, 8 model space normals, 16 subsurface
	float rolloff;
	float alphaTest;  // below zero none
};
struct In
{
	float3 position : POSITION;
	float3 normal : NORMAL;
	float2 uv : TEXCOORD;
};
struct Out
{
	float4 position : SV_Position;
	float3 world : POSITION;
	float3 normal : NORMAL;
	float2 uv : TEXCOORD;
};
Out VS(In i)
{
	Out o;
	o.position = mul(float4(i.position, 1), viewProjection);
	o.world = i.position;
	o.normal = i.normal;
	o.uv = i.uv;
	return o;
}
Texture2D diffuseMap : register(t0);
Texture2D normalMap : register(t1);
Texture2D specularMap : register(t2);
Texture2D subsurfaceMap : register(t3);
SamplerState linearWrap : register(s0);
float4 PS(Out i) : SV_Target
{
	float3 v = normalize(eye - i.world);
	float3 n = normalize(i.normal);
	if (alphaTest >= 0 && diffuseMap.Sample(linearWrap, i.uv).a < alphaTest)
		discard;
	if (dot(n, v) < 0)
		n = -n;
	float gloss = 1;
	if (flags & 2) {
		float4 c = normalMap.Sample(linearWrap, i.uv);
		if (flags & 8) {
			n = normalize(c.xzy * 2 - 1);
		} else {
			// Tangent space, its frame from the screen derivatives: the skin's shapes carry no tangents
			float3 dp1 = ddx(i.world), dp2 = ddy(i.world);
			float2 duv1 = ddx(i.uv), duv2 = ddy(i.uv);
			float3 dp2perp = cross(dp2, n), dp1perp = cross(n, dp1);
			float3 t = dp2perp * duv1.x + dp1perp * duv2.x;
			float3 b = dp2perp * duv1.y + dp1perp * duv2.y;
			float scale = rsqrt(max(max(dot(t, t), dot(b, b)), 1e-20));
			float3 m = c.xyz * 2 - 1;
			n = normalize(t * scale * m.x + b * scale * m.y + n * m.z);
			gloss = c.w;
		}
	}
	float3 albedo = (flags & 1) ? diffuseMap.Sample(linearWrap, i.uv).rgb : 0.7;
	float nl = dot(n, light);
	float3 lit = 0.45 + 0.7 * saturate(nl);
	// Soft lighting: the subsurface colour, wrapped past the light's edge by the rolloff
	if (flags & 16)
		lit += 0.7 * saturate((rolloff + nl) / (1 + rolloff)) * subsurfaceMap.Sample(linearWrap, i.uv).rgb;
	float3 color = albedo * lit;
	if (flags & 4) {
		float mask = (flags & 8) ? specularMap.Sample(linearWrap, i.uv).x : gloss;
		float3 h = normalize(light + v);
		color += specularColor * specularStrength * mask * pow(saturate(dot(n, h)), max(glossiness, 1));
	}
	return float4(color, 1);
}
)";

		struct ViewConstants
		{
			XMFLOAT4X4 viewProjection;
			XMFLOAT3 light;
			float pad0;
			XMFLOAT3 eye;
			float pad1;
		};

		struct MaterialConstants
		{
			XMFLOAT3 specularColor;
			float glossiness;
			float specularStrength;
			std::uint32_t flags;
			float rolloff;
			float alphaTest;
		};

		struct Drawn
		{
			ComPtr<ID3D11Buffer> vertices;
			ComPtr<ID3D11Buffer> indices;
			UINT count = 0;
			std::array<ComPtr<ID3D11ShaderResourceView>, 4> maps;
			bool bModelSpace = false;
			bool bSoftLighting = false;
			float rolloff = 0.f;
			float glossiness = 1.f;
			XMFLOAT3 specularColor{};
			float specularStrength = 0.f;
			float alphaTest = -1.f;
		};

		enum : int
		{
			kIdDiffuse = 1,
			kIdNormal,
			kIdSpecular,
			kIdSubsurface
		};

		struct State
		{
			HWND view = nullptr;
			std::array<HWND, 4> toggles{};  // the map chips, floating on the view
			std::array<bool, 4> bShown{ true, true, true, true };
			ComPtr<ID3D11Device> device;
			ComPtr<ID3D11DeviceContext> context;
			ComPtr<IDXGISwapChain> swap;
			ComPtr<ID3D11RenderTargetView> target;
			ComPtr<ID3D11DepthStencilView> depth;
			ComPtr<ID3D11VertexShader> vs;
			ComPtr<ID3D11PixelShader> ps;
			ComPtr<ID3D11InputLayout> layout;
			ComPtr<ID3D11Buffer> viewConstants;
			ComPtr<ID3D11Buffer> materialConstants;
			ComPtr<ID3D11SamplerState> sampler;
			ComPtr<ID3D11RasterizerState> raster;
			std::vector<Drawn> drawn;
			XMFLOAT3 centre{};
			float radius = 1.f;
			float yaw = 0.f;
			float pitch = 0.f;
			float zoom = 1.f;
			POINT drag{};
			bool bDragging = false;
		};
		State g_state;

		bool Ready() { return g_state.device && g_state.swap && g_state.vs && g_state.ps; }

		void MakeTargets(UINT a_width, UINT a_height)
		{
			g_state.target.Reset();
			g_state.depth.Reset();
			g_state.context->OMSetRenderTargets(0, nullptr, nullptr);
			if (FAILED(g_state.swap->ResizeBuffers(0, a_width, a_height, DXGI_FORMAT_UNKNOWN, 0))) {
				return;
			}
			ComPtr<ID3D11Texture2D> back;
			g_state.swap->GetBuffer(0, IID_PPV_ARGS(&back));
			g_state.device->CreateRenderTargetView(back.Get(), nullptr, &g_state.target);
			D3D11_TEXTURE2D_DESC desc{ a_width, a_height, 1, 1, DXGI_FORMAT_D24_UNORM_S8_UINT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL };
			ComPtr<ID3D11Texture2D> depth;
			if (SUCCEEDED(g_state.device->CreateTexture2D(&desc, nullptr, &depth))) {
				g_state.device->CreateDepthStencilView(depth.Get(), nullptr, &g_state.depth);
			}
		}

		void Setup()
		{
			DXGI_SWAP_CHAIN_DESC desc{};
			desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
			desc.SampleDesc.Count = 1;
			desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			desc.BufferCount = 1;
			desc.OutputWindow = g_state.view;
			desc.Windowed = TRUE;
			desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
			for (const auto driver : { D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP }) {
				if (SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, driver, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &desc, &g_state.swap, &g_state.device, nullptr, &g_state.context))) {
					break;
				}
			}
			if (!g_state.device) {
				return;
			}
			ComPtr<ID3DBlob> vs, ps;
			if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, nullptr, nullptr, nullptr, "VS", "vs_4_0", 0, 0, &vs, nullptr)) ||
				FAILED(D3DCompile(kShader, sizeof(kShader) - 1, nullptr, nullptr, nullptr, "PS", "ps_4_0", 0, 0, &ps, nullptr))) {
				return;
			}
			g_state.device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &g_state.vs);
			g_state.device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &g_state.ps);
			const D3D11_INPUT_ELEMENT_DESC elements[]{
				{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Vertex, position), D3D11_INPUT_PER_VERTEX_DATA, 0 },
				{ "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Vertex, normal), D3D11_INPUT_PER_VERTEX_DATA, 0 },
				{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(Vertex, uv), D3D11_INPUT_PER_VERTEX_DATA, 0 },
			};
			g_state.device->CreateInputLayout(elements, 3, vs->GetBufferPointer(), vs->GetBufferSize(), &g_state.layout);
			const D3D11_BUFFER_DESC view{ sizeof(ViewConstants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
			g_state.device->CreateBuffer(&view, nullptr, &g_state.viewConstants);
			const D3D11_BUFFER_DESC material{ sizeof(MaterialConstants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
			g_state.device->CreateBuffer(&material, nullptr, &g_state.materialConstants);
			D3D11_SAMPLER_DESC sampler{};
			sampler.Filter = D3D11_FILTER_ANISOTROPIC;
			sampler.MaxAnisotropy = 8;
			sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
			sampler.MaxLOD = D3D11_FLOAT32_MAX;
			g_state.device->CreateSamplerState(&sampler, &g_state.sampler);
			D3D11_RASTERIZER_DESC raster{};
			raster.FillMode = D3D11_FILL_SOLID;
			raster.CullMode = D3D11_CULL_NONE;
			raster.DepthClipEnable = TRUE;
			g_state.device->CreateRasterizerState(&raster, &g_state.raster);
		}

		void Render()
		{
			if (!Ready() || !g_state.target) {
				return;
			}
			RECT client;
			GetClientRect(g_state.view, &client);
			const float width = static_cast<float>((std::max)(client.right, LONG(1)));
			const float height = static_cast<float>((std::max)(client.bottom, LONG(1)));
			auto* context = g_state.context.Get();
			const float clear[4]{ 0.16f, 0.16f, 0.17f, 1.f };
			context->ClearRenderTargetView(g_state.target.Get(), clear);
			if (g_state.depth) {
				context->ClearDepthStencilView(g_state.depth.Get(), D3D11_CLEAR_DEPTH, 1.f, 0);
			}
			if (!g_state.drawn.empty()) {
				// Skyrim's actors stand on z, facing +y: the camera circles them, starting in front
				constexpr float kFov = 0.6f;
				const float distance = g_state.radius / std::sin(kFov / 2.f) * g_state.zoom;
				const auto centre = XMLoadFloat3(&g_state.centre);
				const auto towards = XMVectorSet(std::sin(g_state.yaw) * std::cos(g_state.pitch), std::cos(g_state.yaw) * std::cos(g_state.pitch), std::sin(g_state.pitch), 0.f);
				const auto eye = centre + towards * distance;
				const auto view = XMMatrixLookAtRH(eye, centre, XMVectorSet(0.f, 0.f, 1.f, 0.f));
				const auto projection = XMMatrixPerspectiveFovRH(kFov, width / height, distance * 0.01f, distance + g_state.radius * 2.f);
				ViewConstants constants{};
				XMStoreFloat4x4(&constants.viewProjection, XMMatrixTranspose(view * projection));
				XMStoreFloat3(&constants.light, XMVector3Normalize(towards + XMVectorSet(0.f, 0.f, 0.2f, 0.f)));
				XMStoreFloat3(&constants.eye, eye);
				context->UpdateSubresource(g_state.viewConstants.Get(), 0, nullptr, &constants, 0, 0);

				const D3D11_VIEWPORT viewport{ 0.f, 0.f, width, height, 0.f, 1.f };
				context->RSSetViewports(1, &viewport);
				context->RSSetState(g_state.raster.Get());
				context->OMSetRenderTargets(1, g_state.target.GetAddressOf(), g_state.depth.Get());
				context->IASetInputLayout(g_state.layout.Get());
				context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				context->VSSetShader(g_state.vs.Get(), nullptr, 0);
				context->VSSetConstantBuffers(0, 1, g_state.viewConstants.GetAddressOf());
				context->PSSetShader(g_state.ps.Get(), nullptr, 0);
				ID3D11Buffer* buffers[]{ g_state.viewConstants.Get(), g_state.materialConstants.Get() };
				context->PSSetConstantBuffers(0, 2, buffers);
				context->PSSetSamplers(0, 1, g_state.sampler.GetAddressOf());
				for (const auto& drawn : g_state.drawn) {
					const UINT stride = sizeof(Vertex), offset = 0;
					context->IASetVertexBuffers(0, 1, drawn.vertices.GetAddressOf(), &stride, &offset);
					context->IASetIndexBuffer(drawn.indices.Get(), DXGI_FORMAT_R32_UINT, 0);
					// A map is used when shown and present; a tangent space shape's shine is in its normal map
					const bool bDiffuse = g_state.bShown[0] && drawn.maps[0];
					const bool bNormal = g_state.bShown[1] && drawn.maps[1];
					const bool bSpecular = g_state.bShown[2] && (drawn.bModelSpace ? drawn.maps[2] != nullptr : bNormal);
					const bool bSubsurface = g_state.bShown[3] && drawn.bSoftLighting && drawn.maps[3];
					MaterialConstants material{ drawn.specularColor, drawn.glossiness, drawn.specularStrength,
						(bDiffuse ? 1u : 0u) | (bNormal ? 2u : 0u) | (bSpecular ? 4u : 0u) | (drawn.bModelSpace ? 8u : 0u) | (bSubsurface ? 16u : 0u), drawn.rolloff, drawn.maps[0] ? drawn.alphaTest : -1.f };
					context->UpdateSubresource(g_state.materialConstants.Get(), 0, nullptr, &material, 0, 0);
					ID3D11ShaderResourceView* maps[]{ drawn.maps[0].Get(), drawn.maps[1].Get(), drawn.maps[2].Get(), drawn.maps[3].Get() };
					context->PSSetShaderResources(0, 4, maps);
					context->DrawIndexed(drawn.count, 0, 0);
				}
			}
			g_state.swap->Present(1, 0);
		}

		// The view's background, for the chips' corners
		constexpr COLORREF kBackground = RGB(41, 41, 43);

		// The chips in a row at the view's top left, each as wide as its label and a pill's round ends
		void LayChips()
		{
			const int dpi = static_cast<int>(GetDpiForWindow(g_state.view));
			const int height = MulDiv(22, dpi, 96);
			const int gap = MulDiv(6, dpi, 96);
			const int margin = MulDiv(8, dpi, 96);
			const auto dc = GetDC(g_state.view);
			int x = margin;
			for (const auto toggle : g_state.toggles) {
				const auto old = SelectObject(dc, GetWindowFont(toggle));
				wchar_t label[32];
				const int length = GetWindowTextW(toggle, label, 32);
				SIZE text{};
				GetTextExtentPoint32W(dc, label, length, &text);
				SelectObject(dc, old);
				const int width = text.cx + height;
				MoveWindow(toggle, x, margin, width, height, TRUE);
				x += width + gap;
			}
			ReleaseDC(g_state.view, dc);
		}

		// A grey pill: lighter with white text when on, dark with dim text when off
		void DrawChip(const DRAWITEMSTRUCT& a_item, bool a_bOn)
		{
			const auto dc = a_item.hDC;
			const auto rect = a_item.rcItem;
			const auto background = CreateSolidBrush(kBackground);
			FillRect(dc, &rect, background);
			DeleteObject(background);
			const auto brush = CreateSolidBrush(a_bOn ? RGB(105, 105, 112) : RGB(56, 56, 60));
			const auto pen = CreatePen(PS_SOLID, 1, a_bOn ? RGB(125, 125, 132) : RGB(78, 78, 84));
			const auto oldBrush = SelectObject(dc, brush);
			const auto oldPen = SelectObject(dc, pen);
			const int round = rect.bottom - rect.top;
			RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, round, round);
			SelectObject(dc, oldPen);
			SelectObject(dc, oldBrush);
			DeleteObject(pen);
			DeleteObject(brush);
			wchar_t label[32];
			const int length = GetWindowTextW(a_item.hwndItem, label, 32);
			const auto oldFont = SelectObject(dc, GetWindowFont(a_item.hwndItem));
			SetBkMode(dc, TRANSPARENT);
			SetTextColor(dc, a_bOn ? RGB(245, 245, 245) : RGB(150, 150, 156));
			auto text = rect;
			DrawTextW(dc, label, length, &text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
			SelectObject(dc, oldFont);
		}

		LRESULT CALLBACK ViewProc(HWND a_hwnd, UINT a_msg, WPARAM a_wParam, LPARAM a_lParam)
		{
			switch (a_msg) {
			case WM_SIZE:
				LayChips();
				if (Ready() && LOWORD(a_lParam) > 0 && HIWORD(a_lParam) > 0) {
					MakeTargets(LOWORD(a_lParam), HIWORD(a_lParam));
					InvalidateRect(a_hwnd, nullptr, FALSE);
				}
				return 0;
			case WM_ERASEBKGND:
				return 1;
			case WM_PAINT:
				{
					PAINTSTRUCT paint;
					BeginPaint(a_hwnd, &paint);
					Render();
					EndPaint(a_hwnd, &paint);
					return 0;
				}
			case WM_DRAWITEM:
				if (const auto* item = reinterpret_cast<const DRAWITEMSTRUCT*>(a_lParam); item->CtlID >= kIdDiffuse && item->CtlID <= kIdSubsurface) {
					DrawChip(*item, g_state.bShown[item->CtlID - kIdDiffuse]);
					return TRUE;
				}
				break;
			case WM_COMMAND:
				if (const int id = LOWORD(a_wParam); id >= kIdDiffuse && id <= kIdSubsurface && HIWORD(a_wParam) == BN_CLICKED) {
					auto& bShown = g_state.bShown[static_cast<std::size_t>(id - kIdDiffuse)];
					bShown = !bShown;
					InvalidateRect(g_state.toggles[static_cast<std::size_t>(id - kIdDiffuse)], nullptr, FALSE);
					InvalidateRect(a_hwnd, nullptr, FALSE);
					return 0;
				}
				break;
			case WM_LBUTTONDOWN:
				SetFocus(a_hwnd);
				SetCapture(a_hwnd);
				g_state.bDragging = true;
				g_state.drag = { GET_X_LPARAM(a_lParam), GET_Y_LPARAM(a_lParam) };
				return 0;
			case WM_MOUSEMOVE:
				if (g_state.bDragging) {
					const POINT at{ GET_X_LPARAM(a_lParam), GET_Y_LPARAM(a_lParam) };
					g_state.yaw -= (at.x - g_state.drag.x) * 0.01f;
					g_state.pitch = std::clamp(g_state.pitch + (at.y - g_state.drag.y) * 0.01f, -1.5f, 1.5f);
					g_state.drag = at;
					InvalidateRect(a_hwnd, nullptr, FALSE);
				}
				return 0;
			case WM_LBUTTONUP:
			case WM_CAPTURECHANGED:
				if (g_state.bDragging) {
					g_state.bDragging = false;
					ReleaseCapture();
				}
				return 0;
			case WM_MOUSEWHEEL:
				g_state.zoom = std::clamp(g_state.zoom * std::pow(0.9f, GET_WHEEL_DELTA_WPARAM(a_wParam) / 120.f), 0.1f, 4.f);
				InvalidateRect(a_hwnd, nullptr, FALSE);
				return 0;
			}
			return DefWindowProcW(a_hwnd, a_msg, a_wParam, a_lParam);
		}
	}

	HWND Create(HWND a_parent)
	{
		const auto instance = GetModuleHandleW(nullptr);
		WNDCLASSEXW view{ sizeof(view) };
		view.lpfnWndProc = ViewProc;
		view.hInstance = instance;
		view.hCursor = LoadCursorW(nullptr, IDC_SIZEALL);
		view.lpszClassName = L"DCMFSkinPreview";
		RegisterClassExW(&view);
		// Clipping its children keeps the chips over what the swap chain presents
		g_state.view = CreateWindowExW(WS_EX_CLIENTEDGE | WS_EX_CONTROLPARENT, view.lpszClassName, L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0, 1, 1, a_parent, nullptr, instance, nullptr);
		const std::array<const wchar_t*, 4> labels{ L"Diffuse", L"Normal", L"Specular", L"Subsurface" };
		for (std::size_t i = 0; i < labels.size(); ++i) {
			g_state.toggles[i] = CreateWindowExW(0, WC_BUTTONW, labels[i], WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 0, 0, g_state.view,
				reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdDiffuse + static_cast<int>(i))), instance, nullptr);
		}
		Setup();
		return g_state.view;
	}

	void Show(const std::vector<Mesh>& a_meshes, const Texture& a_texture)
	{
		g_state.drawn.clear();
		if (!Ready()) {
			return;
		}
		XMVECTOR low = XMVectorReplicate(std::numeric_limits<float>::max());
		XMVECTOR high = XMVectorReplicate(std::numeric_limits<float>::lowest());
		for (std::size_t m = 0; m < a_meshes.size(); ++m) {
			Bones skeleton;
			if (!a_meshes[m].skeleton.empty()) {
				ReadNif(a_meshes[m].skeleton, {}, {}, &skeleton);
			}
			for (const auto& shape : ReadNif(a_meshes[m].nif, skeleton, a_meshes[m].shaders)) {
				Drawn drawn;
				const D3D11_BUFFER_DESC vertices{ static_cast<UINT>(shape.vertices.size() * sizeof(Vertex)), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER };
				const D3D11_SUBRESOURCE_DATA vertexData{ shape.vertices.data() };
				const D3D11_BUFFER_DESC indices{ static_cast<UINT>(shape.indices.size() * 4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER };
				const D3D11_SUBRESOURCE_DATA indexData{ shape.indices.data() };
				if (FAILED(g_state.device->CreateBuffer(&vertices, &vertexData, &drawn.vertices)) || FAILED(g_state.device->CreateBuffer(&indices, &indexData, &drawn.indices))) {
					continue;
				}
				drawn.count = static_cast<UINT>(shape.indices.size());
				for (int map = 0; map < 4; ++map) {
					if (const auto bytes = a_texture(m, map, shape.maps[static_cast<std::size_t>(map)]); bytes && !bytes->empty()) {
						CreateDDSTextureFromMemory(g_state.device.Get(), reinterpret_cast<const std::uint8_t*>(bytes->data()), bytes->size(), nullptr, &drawn.maps[static_cast<std::size_t>(map)]);
					}
				}
				drawn.bModelSpace = shape.bModelSpace;
				drawn.bSoftLighting = shape.bSoftLighting;
				drawn.rolloff = shape.rolloff;
				drawn.alphaTest = shape.alphaTest;
				drawn.glossiness = shape.glossiness;
				drawn.specularColor = shape.specularColor;
				drawn.specularStrength = shape.specularStrength;
				for (const auto& vertex : shape.vertices) {
					const auto at = XMLoadFloat3(&vertex.position);
					low = XMVectorMin(low, at);
					high = XMVectorMax(high, at);
				}
				g_state.drawn.push_back(std::move(drawn));
			}
		}
		if (!g_state.drawn.empty()) {
			XMStoreFloat3(&g_state.centre, (low + high) * 0.5f);
			g_state.radius = (std::max)(XMVectorGetX(XMVector3Length(high - low)) * 0.5f, 1.f);
		}
		InvalidateRect(g_state.view, nullptr, FALSE);
	}
}
