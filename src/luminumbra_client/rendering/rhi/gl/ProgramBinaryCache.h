#pragma once

#include "../../AttributedGl.h"
#include "../../ProgramBinaryCache.h"

namespace Luminumbra::Rendering::Rhi::Gl {

namespace BinaryCache = ProgramBinaryCache;

struct BinaryCacheContext {
    BinaryCache::DriverIdentity driver;
    std::filesystem::path directory;
    BinaryCache::Key key;
};

std::optional<BinaryCacheContext>
PrepareBinaryCache(BinaryCache::StageDomain domain,
                   std::string_view vertex_source,
                   std::string_view fragment_source,
                   std::span<const std::string> feedback_varyings) noexcept;
AttributedGl::Program LoadProgramBinary(const BinaryCacheContext& cache) noexcept;
void StoreProgramBinary(const BinaryCacheContext& cache, AttributedGl::Program program) noexcept;

} // namespace Luminumbra::Rendering::Rhi::Gl
