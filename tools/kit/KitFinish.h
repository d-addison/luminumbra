#pragma once

struct cgltf_data;

namespace Luminumbra::Kit {
// Run after the same storage and index checks used by geometry import.
bool ValidateKitMaterials(const cgltf_data& data);
} // namespace Luminumbra::Kit
