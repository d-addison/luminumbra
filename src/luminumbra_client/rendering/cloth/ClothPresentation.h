#pragma once

#include "ClothSolver.h"

#include <glm/mat4x4.hpp>
#include <glm/vec4.hpp>

namespace luminumbra::animation {
struct SkinnedMeshAsset;
}

namespace Luminumbra {
class JobSystem;
}

namespace Luminumbra::Rendering::Cloth {

class Skin;
using SkinPtr = std::shared_ptr<const Skin>;

// During mesh preparation retain only sampled LMS2 vertices, morph positions and endpoints.
[[nodiscard]] SkinPtr
BindSkin(Asset::Ptr asset, const luminumbra::animation::SkinnedMeshAsset& mesh, std::string& error);

struct Settings {
    bool enabled = false;
};

// Use the full palette and model from the shared body frame, before view-dependent range
// hiding or joint reduction. Palette storage is borrowed only until advance returns.
struct SkinFrame {
    Frame frame;
    std::span<const float> palette;
    glm::mat4 model{1};
    glm::vec4 morph{0};
};

struct Deformation {
    Result result = Result::Skinned;
    std::span<const Binding> bindings;
    std::span<const glm::vec3> deltas;
    std::uint32_t vertices = 0;
    bool refitted = false;

    // Apply once to a fresh copy of the world-space skinned positions. The same buffer
    // can then serve every view. A skipped or rejected solve leaves the skin untouched.
    [[nodiscard]] bool apply(std::span<glm::vec3> positions) const noexcept;
};

class Presentation {
public:
    Presentation() = default;
    Presentation(const Presentation&) = delete;
    Presentation& operator=(const Presentation&) = delete;

    // Add instances during residency setup. Layered surfaces can share an immutable skin.
    std::size_t add(SkinPtr skin);
    // Retire one slot via swap-remove, immediately releasing its storage while preserving
    // surviving instances. When moved_from is non-null, writes the previous index of the
    // instance now occupying slot (equal to slot when removing the final slot).
    bool remove(std::size_t slot, std::size_t* moved_from = nullptr) noexcept;
    [[nodiscard]] std::size_t size() const noexcept {
        return m_instances.size();
    }
    [[nodiscard]] bool
    advance(Settings settings, std::span<const SkinFrame> frames, JobSystem* jobs = nullptr);
    // Views into this presentation are valid until the next advance.
    [[nodiscard]] Deformation output(std::size_t slot) const noexcept;
    [[nodiscard]] std::size_t jobs_submitted() const noexcept {
        return m_submitted;
    }

private:
    struct Instance;
    std::vector<std::shared_ptr<Instance>> m_instances;
    std::vector<std::size_t> m_active;
    std::size_t m_submitted = 0;
};
} // namespace Luminumbra::Rendering::Cloth
