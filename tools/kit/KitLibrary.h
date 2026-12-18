#pragma once

#include <cstddef>
#include <string>
#include <vector>

struct cgltf_data;

namespace Luminumbra::Kit {
struct LibraryOptions {
    std::string directory, pin, registry;
};

struct LibraryImport {
    struct Reference {
        std::string id, strip;
    };
    struct Range {
        size_t material, count;
    };
    std::vector<Reference> references;
    std::vector<Range> ranges;

    bool Validate(const cgltf_data& data, bool kit, const LibraryOptions& options);
    bool Write(const std::string& mesh, const std::string& pin, size_t indexCount) const;
};
} // namespace Luminumbra::Kit
