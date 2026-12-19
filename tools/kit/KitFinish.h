#pragma once

#include <string>

struct cgltf_data;

namespace Luminumbra::Kit {
// Run after the same storage and index checks used by geometry import.
bool ValidateKitMaterials(const cgltf_data& data);
// A nonempty output requests the validated per-material table in GLB index order.
bool CompileKitMaterials(const cgltf_data& data, const std::string& output);
} // namespace Luminumbra::Kit
