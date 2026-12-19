#pragma once

#include <cstdint>
#include <vector>

struct cgltf_data;

namespace Luminumbra::Kit {
// Called before loading buffers. On success the parsed data may borrow storage
// until cgltf_free, just as it borrows the input bytes of cgltf_parse.
bool PrepareGeometry(cgltf_data*& data, std::vector<std::uint8_t>& storage);
bool TranscodeGeometry(const char* input, const char* output, bool encode);
} // namespace Luminumbra::Kit
