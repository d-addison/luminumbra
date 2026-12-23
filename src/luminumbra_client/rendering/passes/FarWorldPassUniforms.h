#pragma once

#include "../FarWorldSelection.h"

#include "../rhi/FarDraw.h"

namespace Luminumbra::Rendering {

class Shader;

// Fixed location storage owned by GBufferPass. Recache only on a changed Shader
// generation; ordinary frame/tile uploads do not look up locations or allocate.
// The Shader owner must outlive this observer (or detach it with Cache(0)).
class FarWorldPassUniforms {
public:
    void Cache(std::nullptr_t) noexcept;
    void Cache(const Shader& shader) noexcept;
    void Reset() noexcept;
    void Begin() noexcept;
    void UseInstanceOrigin(bool enabled) noexcept;
    bool Prepare(const FarWorldDrawCommand& command) noexcept;
    bool SupportsRecords() const noexcept;

private:
    void Refresh() const noexcept;
    const Shader* shader_ = nullptr;
    mutable std::uint64_t generation_ = 0;
    mutable Rhi::FarParameters parameters_;
};

class FarWorldPassUniformScope {
public:
    explicit FarWorldPassUniformScope(FarWorldPassUniforms& uniforms) noexcept
        : uniforms_(uniforms) {
        uniforms_.Begin();
    }
    ~FarWorldPassUniformScope() {
        uniforms_.Reset();
    }
    FarWorldPassUniformScope(const FarWorldPassUniformScope&) = delete;
    FarWorldPassUniformScope& operator=(const FarWorldPassUniformScope&) = delete;

private:
    FarWorldPassUniforms& uniforms_;
};
} // namespace Luminumbra::Rendering
