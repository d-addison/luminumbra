#include "WorldLoadingVisualizer.h"
#include "Camera.h"
#include "core/Log.h"
#include "luminumbra_client/core/PresentationClock.h"
#include "luminumbra_common/world/Chunk.h"
#include "rhi/DebugGroups.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <glm/gtc/matrix_transform.hpp>
#include <imgui.h>

namespace Luminumbra::Client {

WorldLoadingVisualizer::WorldLoadingVisualizer() = default;

WorldLoadingVisualizer::~WorldLoadingVisualizer() = default;

void WorldLoadingVisualizer::Startup(const std::filesystem::path& root_path, int, int) {
    if (!m_loading.startup(root_path)) {
        LUMINUMBRA_CORE_WARN("World loading visualizer initialization failed.");
        return;
    }
    m_instance_buffer_dirty = true;
    m_camera = std::make_unique<Rendering::Camera>(Vec3(0, 80, m_camera_distance));
    m_camera->Pitch = -20.0f;
    m_camera->updateCameraVectors();

    LUMINUMBRA_CORE_INFO("World Loading Visualizer Initialized.");
}

void WorldLoadingVisualizer::Shutdown() {
    m_is_active = false;
    m_loading.shutdown();
    m_camera.reset();
}

void WorldLoadingVisualizer::BeginVisualization(const std::vector<IVec3>& initial_chunks) {
    m_is_active = true;
    m_instance_data.clear();
    m_chunk_to_instance_map.clear();
    m_instance_data.reserve(initial_chunks.size());

    for (const auto& coords : initial_chunks) {
        Vec3 center_pos = (Vec3(coords) + 0.5f) * Vec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
        Mat4 transform = glm::translate(Mat4(1.0f), center_pos);

        m_chunk_to_instance_map[Chunk::calculate_id(coords)] = m_instance_data.size();
        m_instance_data.push_back(
            {transform, Vec4(0.1f, 0.1f, 0.1f, 0.0f)}); // Start dim and not pulsing
    }

    m_instance_buffer_dirty = true;
    LUMINUMBRA_CORE_INFO("Starting world loading visualization with {} chunks.",
                         initial_chunks.size());
}

void WorldLoadingVisualizer::UpdateChunkState(const IVec3& chunk_coords,
                                              ChunkLoadVisualState state) {
    const auto found = m_chunk_to_instance_map.find(Chunk::calculate_id(chunk_coords));
    if (found == m_chunk_to_instance_map.end() || state != ChunkLoadVisualState::DISPATCHED)
        return;
    auto& color = m_instance_data[found->second].color;
    const Vec4 dispatched(0.2f, 0.8f, 1.0f, 1.0f);
    if (color != dispatched) {
        color = dispatched;
        m_instance_buffer_dirty = true;
    }
}

void WorldLoadingVisualizer::EndVisualization() {
    m_is_active = false;
    LUMINUMBRA_CORE_INFO("Ending world loading visualization.");
}

void WorldLoadingVisualizer::UpdateAndRender(float delta_time,
                                             const std::string& status_text,
                                             float progress,
                                             int dispatched_chunks,
                                             std::size_t total_chunks) {
    Rendering::Rhi::ScopedDebugGroup group("world_loading");
    if (!m_is_active)
        return;

    if (m_camera) {
        if (const auto& seconds = presentation_clock().capture_seconds(); seconds.has_value())
            m_camera_angle = static_cast<float>(std::fmod(15.0 * seconds.value(), 360.0));
        else
            m_camera_angle += 15.0f * delta_time; // degrees per second
        if (m_camera_angle > 360.0f)
            m_camera_angle -= 360.0f;
        const double rad = glm::radians(m_camera_angle);
        m_camera->Position = Vec3(static_cast<float>(std::sin(rad) * m_camera_distance),
                                  80.0f,
                                  static_cast<float>(std::cos(rad) * m_camera_distance));
        m_camera->Front = glm::normalize(Vec3(0, 40, 0) - m_camera->Position);
        m_camera->updateCameraVectors();

        if (m_instance_buffer_dirty)
            m_instance_buffer_dirty = !m_loading.upload(m_instance_data);
        m_loading.draw(*m_camera, static_cast<float>(presentation_clock().now(glfwGetTime)));
    }

    DrawLoadingOverlay(status_text, progress, dispatched_chunks, total_chunks);
}

bool DrawLoadingOverlay(const std::string& status_text,
                        float progress,
                        int dispatched_chunks,
                        std::size_t total_chunks,
                        const char* progress_unit) {
    if (ImGui::GetCurrentContext() == nullptr) {
        return false;
    }

    const auto size = ImGui::GetIO().DisplaySize;
    const float width = std::min(size.x * 0.84f, 34.0f * ImGui::GetFontSize());
    ImGui::SetNextWindowPos({size.x * 0.5f, size.y * 0.85f}, ImGuiCond_Always, {0.5f, 0.5f});
    ImGui::SetNextWindowSize({width, 0.0f});
    ImGui::Begin("Loading",
                 nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove);
    // Keep activity visible during a single long stage without inventing progress.
    const int dots = static_cast<int>(std::fmod(ImGui::GetTime() * 2.0, 4.0));
    ImGui::TextColored(
        ImGui::GetStyleColorVec4(ImGuiCol_PlotLinesHovered), "World entry%.*s", dots, "...");
    const auto percent =
        std::to_string(static_cast<int>(std::clamp(progress, 0.0f, 1.0f) * 100.0f)) + "%";
    ImGui::SameLine(width - ImGui::GetStyle().WindowPadding.x -
                    ImGui::CalcTextSize(percent.c_str()).x);
    ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_PlotLines), "%s", percent.c_str());
    ImGui::ProgressBar(progress, {-1, 8}, "");
    ImGui::TextWrapped("%s", status_text.c_str());
    ImGui::TextDisabled("%d / %zu %s", dispatched_chunks, total_chunks, progress_unit);
    ImGui::End();

    return true;
}

} // namespace Luminumbra::Client
