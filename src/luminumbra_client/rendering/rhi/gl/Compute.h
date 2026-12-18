#pragma once

#include "../Compute.h"

namespace Luminumbra::Rendering::Rhi::Gl {
struct ComputeBindings {
    ComputeLayout layout;
    std::vector<int> sampler_locations;
    std::vector<int> level_locations;
    std::vector<int> constant_locations;
};
const ComputeBindings* compute_bindings(ProgramHandle program);
bool dispatch(const ComputeDispatch& command);
// Resolve only storage whose latest dispatch made every requested consumer visible.
u32 transitioned_buffer(BufferHandle, BufferUsage, NextUse required, std::size_t bytes);
u32 image_name(TextureHandle handle);
u32 sampled_image_name(TextureHandle handle, ViewDimension dimension);
} // namespace Luminumbra::Rendering::Rhi::Gl
