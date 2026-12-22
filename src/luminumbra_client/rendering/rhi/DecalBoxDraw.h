#pragma once

#include "../DrawHistory.h"
#include "../GBuffer.h"

#include <array>
#include <cstdint>
#include <memory>
#include <span>

namespace Luminumbra::Rendering::Rhi {

// Instances per draw call. The shader declares the same constant for its uniform block.
inline constexpr std::uint32_t kDecalBatchSize = 64;

// One oriented-box decal in G-buffer view space. The layout is the std140 block of
// decal_box.vert and decal_box.frag; the static assertions below pin it.
struct DecalBoxInstance {
    std::array<float, 16> view_to_box{};
    std::array<float, 16> box_to_view{};
    std::array<float, 4> atlas_rect{};   // u0, v0, u1, v1
    std::array<float, 4> tint_opacity{}; // linear tint rgb, opacity
    std::array<float, 4> shape{};        // normal strength, roughness delta, edge fade, unused
    std::array<float, 4> angle{};        // cos(fade start), cos(fade end), unused, unused
    std::array<std::uint32_t, 4> ids{};  // receiver class mask, unused...
};
static_assert(sizeof(DecalBoxInstance) == 208, "std140 layout of the decal instance block");
static_assert(sizeof(DecalBoxInstance) * kDecalBatchSize <= 16384,
              "a decal batch must fit the minimum guaranteed uniform block size");

// The three blended draws a batch needs. Colour carries albedo and the reoriented normal;
// the two roughness draws add and subtract the signed roughness delta, which a single unsigned
// blend cannot express.
enum class DecalBoxPass : std::uint32_t {
    Colour = 0,
    RoughnessPlus = 1,
    RoughnessMinus = 2,
};

inline constexpr std::uint32_t kDecalReceiverTableSize = 256;

// All GL for the box decal pass. The pass owns the shader and sets its uniforms; this class owns
// the generated-box vertex array, the instance block, the atlas, the material-id receiver table
// and the one-per-frame copy of the normal attachment, and it brackets the frame state.
class DecalBoxDraw {
public:
    static constexpr HistoryClass history_class = HistoryClass::Other;

    DecalBoxDraw();
    ~DecalBoxDraw();
    DecalBoxDraw(const DecalBoxDraw&) = delete;
    DecalBoxDraw& operator=(const DecalBoxDraw&) = delete;

    void init_buffers();
    void destroy_buffers();
    [[nodiscard]] bool ready() const;

    // RGBA8, linear. Replaces the atlas; a size change reallocates.
    void
    upload_atlas(std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> rgba);
    // Receiver class mask per G-buffer material id (attachment 1 alpha times 255).
    void upload_receiver_table(std::span<const std::uint16_t> masks);

    // Binds the G-buffer framebuffer, copies the normal attachment and sets the draw state. The
    // texture units are fixed: 0 position, 1 depth, 2 normal copy, 3 authored, 4 atlas, 5 table.
    // Returns false (and changes nothing) when the resources are not ready.
    [[nodiscard]] bool begin(const GBuffer& gbuffer, std::uint32_t width, std::uint32_t height);
    // Uploads one batch of at most kDecalBatchSize instances and draws it for `pass`.
    void draw(std::span<const DecalBoxInstance> batch, DecalBoxPass pass);
    // Restores the default blend, mask, depth and framebuffer state.
    void end();

private:
    struct Storage;
    std::unique_ptr<Storage> storage_;
};

} // namespace Luminumbra::Rendering::Rhi
