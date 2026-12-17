#pragma once

namespace Luminumbra::Rendering::Rhi {

// Preserve the comparison even with testing disabled. External hosts can
// enter with any depth function, including ones the scene never draws with.
enum class DepthCompare {
    Never,
    Less,
    Equal,
    LessEqual,
    Greater,
    NotEqual,
    GreaterEqual,
    Always
};
enum class ClipOrigin {
    LowerLeft,
    UpperLeft
};
enum class ClipDepth {
    NegativeOneToOne,
    ZeroToOne
};
enum class CullFace {
    Front,
    Back,
    Both
};

struct DepthState {
    DepthCompare function = DepthCompare::Less;
    bool write_mask = true;
    bool test_enabled = false;

    static DepthState QueryExternal();
    void Restore() const noexcept;
};

struct RasterState {
    DepthState depth{};
    ClipOrigin clip_origin = ClipOrigin::LowerLeft;
    ClipDepth clip_depth = ClipDepth::NegativeOneToOne;
    double clear_depth = 1.0;
    CullFace cull_face = CullFace::Back;
    bool cull_enabled = false;

    static RasterState QueryExternal();
    bool valid() const noexcept;
    void Restore() const noexcept;
};
} // namespace Luminumbra::Rendering::Rhi
