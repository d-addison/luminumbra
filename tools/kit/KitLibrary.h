#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <vector>

struct cgltf_data;

namespace Luminumbra::Kit {
struct LodPrimitive;

struct LibraryOptions {
    std::string directory, pin, registry;
};

struct LibraryImport {
    struct Reference {
        std::string id, strip;
    };
    std::vector<Reference> references;

    bool Validate(const cgltf_data& data, bool kit, const LibraryOptions& options);
    bool Write(const std::string& mesh,
               const std::string& pin,
               std::span<const LodPrimitive> draws,
               size_t indexCount) const;
};
} // namespace Luminumbra::Kit
