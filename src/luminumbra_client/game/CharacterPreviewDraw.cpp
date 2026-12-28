#include "game/CharacterPreview.h"

#include "rendering/Camera.h"
#include "rendering/RenderPipeline.h"
#include "rendering/rhi/ReadPixels.h"

#include <algorithm>
#include <cstddef>

namespace Luminumbra::Client {

bool CharacterPreview::Draw(Rendering::RenderPipeline& pipeline,
                            Systems::SHIELD_WorldSystem& world,
                            const glm::vec3& stand,
                            const glm::vec3& flat_front,
                            float seconds,
                            int frame_width,
                            int frame_height) {
    if (!Showing() || !PreviewFits(frame_width, frame_height))
        return false;
    if (!Place(stand, flat_front, seconds))
        return false;
    const PreviewShot shot = ShootFigure(stand, flat_front, HeightMeters(), frame_height);
    Rendering::Camera camera(shot.eye);
    camera.Yaw = shot.yaw_degrees;
    camera.Pitch = 0.0f;
    camera.Zoom = shot.frame_fov_degrees;
    camera.updateCameraVectors();
    // The figure has moved in Place(). The diorama's own frame follows and moves the sky and the
    // weather, so this pass takes no time: otherwise rain and clouds would go twice as fast.
    pipeline.render_frame(m_scene, world, camera, 0.0f, false);

    // The back buffer's rows come bottom first; the picture is handed on top row first.
    namespace Rhi = Rendering::Rhi;
    const auto width = static_cast<std::size_t>(kPreviewWidth);
    const auto height = static_cast<std::size_t>(kPreviewHeight);
    std::vector<unsigned char> rows(width * height * 4);
    const Rhi::Extent frame{static_cast<u32>(frame_width), static_cast<u32>(frame_height)};
    const Rhi::PixelRegion region{
        static_cast<u32>((frame_width - kPreviewWidth) / 2),
        static_cast<u32>((frame_height - kPreviewHeight) / 2),
        {static_cast<u32>(kPreviewWidth), static_cast<u32>(kPreviewHeight)}};
    if (!Rhi::read_pixels(Rhi::WindowBackBuffer{frame}, region, Rhi::PixelFormat::RGBA8, rows))
        return false;
    m_pixels.resize(rows.size());
    const std::size_t stride = width * 4;
    for (std::size_t row = 0; row < height; ++row)
        std::copy_n(
            rows.data() + (height - 1 - row) * stride, stride, m_pixels.data() + row * stride);
    // The page blends with premultiplied alpha: the picture is a whole, opaque frame.
    for (std::size_t at = 3; at < m_pixels.size(); at += 4)
        m_pixels[at] = 255;
    return true;
}

} // namespace Luminumbra::Client
