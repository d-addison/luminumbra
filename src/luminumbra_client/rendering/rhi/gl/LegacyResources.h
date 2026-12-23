#pragma once

#include "../../RenderResourceHandles.h"

namespace Luminumbra::Rendering {
// Direct GL diagnostics still compare reflected shapes with native type codes.
enum class SamplerType;
bool operator==(SamplerType type, u32 legacy_type);

namespace Rhi::Gl {
u32 program_name(ProgramHandle program);
u32 query_name(TimestampHandle query);
u32 available_video_memory_kib();
void clear_array_level(int level, u32 format);
float query_max_texture_anisotropy(float cap);
void set_bound_texture_array_anisotropy(float anisotropy);
} // namespace Rhi::Gl

} // namespace Luminumbra::Rendering
