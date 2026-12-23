#include "FarWorldPassUniforms.h"
#include "../Shader.h"

namespace Luminumbra::Rendering {
void FarWorldPassUniforms::Cache(std::nullptr_t) noexcept {
    shader_ = nullptr;
    parameters_ = {};
}
void FarWorldPassUniforms::Cache(const Shader& shader) noexcept {
    shader_ = &shader;
    generation_ = shader.ProgramGeneration();
    parameters_.CacheLocations(shader.handle());
    Reset();
}
void FarWorldPassUniforms::Refresh() const noexcept {
    if (shader_ && generation_ != shader_->ProgramGeneration()) {
        generation_ = shader_->ProgramGeneration();
        parameters_.CacheLocations(shader_->handle());
    }
}
void FarWorldPassUniforms::Reset() noexcept {
    Refresh();
    parameters_.Reset();
}
void FarWorldPassUniforms::UseInstanceOrigin(bool enabled) noexcept {
    Refresh();
    parameters_.UseInstanceOrigin(enabled);
}
void FarWorldPassUniforms::Begin() noexcept {
    Refresh();
    parameters_.Begin();
}
bool FarWorldPassUniforms::Prepare(const FarWorldDrawCommand& command) noexcept {
    Refresh();
    return parameters_.Prepare(command);
}
bool FarWorldPassUniforms::SupportsRecords() const noexcept {
    Refresh();
    return parameters_.SupportsRecords();
}
} // namespace Luminumbra::Rendering
