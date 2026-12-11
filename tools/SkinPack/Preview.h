#pragma once

#include <Windows.h>

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Preview
{
	// A skin shape's map, asked with its mesh's index, the map (0 diffuse, 1 normal, 2 specular, 3 subsurface) and the path its texture set names there; none leaves it out
	using Texture = std::function<std::optional<std::vector<char>>(std::size_t, int, const std::string&)>;

	// The view, its map chips floating at its top left
	HWND Create(HWND a_parent);

	struct Mesh
	{
		std::vector<char> nif;
		std::vector<char> skeleton;      // its race's, its bones placing a skinned shape; empty, the mesh's own nodes do
		std::vector<std::uint32_t> shaders;  // the lighting shader types its skin shapes have; a skin tint one also needs the tint flag
	};

	// Each mesh's skin shapes, turned with the mouse: drag to rotate, wheel to zoom; no meshes clears it
	void Show(const std::vector<Mesh>& a_meshes, const Texture& a_texture);
}
