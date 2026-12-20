#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

// The file compiler and offline kit loader consume the same immutable GLB bytes.
bool CompileStaticMorph(std::span<const std::uint8_t> bytes, std::vector<std::uint8_t>& encoded);

struct cgltf_data;
using MorphMaterialCheck = std::function<bool(const cgltf_data&)>;
bool process_morph_gltf_checked(const std::string& input_path,
                                const std::string& output_path,
                                const MorphMaterialCheck& check);
