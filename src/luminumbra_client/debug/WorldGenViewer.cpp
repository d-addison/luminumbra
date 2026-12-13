#include "debug/WorldGenViewer.h"
#include "core/Log.h"
#include "core/StrictNumeric.h"
#include "core/SystemConfig.h"
#include "debug/PresetParameters.h"
#include "debug/widgets/ParameterPanel.h"
#include "luminumbra_common/persistence/SavedInputLimits.h"
#include "luminumbra_common/persistence/SavedJsonAdmission.h"
#include "luminumbra_common/world/LayerGraph.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"
#include "rendering/RenderPipeline.h"
#include <algorithm>
#include <cstddef>
#include <glm/glm.hpp>
#include <imgui.h>
#include <nlohmann/json.hpp>
#include <string>

namespace Luminumbra::Client {

const char* WorldGenViewer::LayerArtifactSchema() {
    return "luminumbra.worldgen_layers.v1";
}

void WorldGenViewer::SelectPreset(const std::string& filename) {
    try {
        nlohmann::json source;
        bool missing = false;
        if (!Persistence::ReadSavedJson(m_root / "worlds/atlas/presets" / filename,
                                        Persistence::SavedInputLimits::kPresetBytes,
                                        source,
                                        missing,
                                        false) ||
            missing) {
            m_error = "Cannot read preset " + filename;
            return;
        }
        auto resolved = world::ResolveEffectivePreset(source, world::TerrainPresetUse::NewWorld);
        const auto loaded = world::LoadTerrainPresetFromJson(resolved, m_root / "data", filename);
        if (!loaded.ok) {
            m_error = loaded.errors.empty() ? "Invalid preset" : loaded.errors.front();
            return;
        }
        Debug::ParameterDraft draft;
        for (const auto& field : Debug::PresetParameters(resolved.at("generation_params")))
            draft.Add(field);
        m_draft = std::move(draft);
        m_original = resolved.at("generation_params");
        m_preset = std::move(resolved);
        m_filename = filename;
        m_params = loaded.params;
        m_history = {};
        m_dirty = false;
        m_error.clear();
        m_export.clear();
        m_paramsChanged = true;
    } catch (const std::exception& error) {
        m_error = error.what();
    }
}

void WorldGenViewer::Preview() {
    try {
        auto candidate = m_preset;
        for (const auto& [path, value] : m_draft.values)
            Debug::WritePresetParameter(candidate.at("generation_params"), path, value);
        const auto parsed =
            world::LoadTerrainPresetFromJson(candidate, m_root / "data", m_filename);
        if (!parsed.ok) {
            m_error = parsed.errors.empty() ? "Invalid candidate" : parsed.errors.front();
            return;
        }
        m_preset = std::move(candidate);
        m_params = parsed.params;
        m_error.clear();
        m_dirty = false;
        m_paramsChanged = true;
    } catch (const std::exception& error) {
        m_error = error.what();
    }
}

WorldGenViewer::WorldGenViewer(std::filesystem::path root)
    : m_root(std::move(root)) {
    snprintf(m_seed_buf, sizeof(m_seed_buf), "%d", m_seed);
    std::error_code ec;
    for (std::filesystem::directory_iterator it(m_root / "worlds/atlas/presets", ec), end;
         !ec && it != end;
         it.increment(ec)) {
        if (it->path().extension() == ".json")
            m_presets.push_back(it->path().filename().string());
    }
    std::sort(m_presets.begin(), m_presets.end());
    SelectPreset("default.json");
    m_pixelBuffer.resize(static_cast<std::size_t>(m_textureSize) *
                         static_cast<std::size_t>(m_textureSize) * 3u);
    glGenTextures(1, &m_textureID);
    glBindTexture(GL_TEXTURE_2D, m_textureID);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D,
                 0,
                 GL_RGB,
                 m_textureSize,
                 m_textureSize,
                 0,
                 GL_RGB,
                 GL_UNSIGNED_BYTE,
                 nullptr);
    glBindTexture(GL_TEXTURE_2D, 0);
}

WorldGenViewer::~WorldGenViewer() {
    if (m_textureID) {
        glDeleteTextures(1, &m_textureID);
    }
}

void WorldGenViewer::RecreateWorldSystem() {
    m_viewerWorldSystem =
        std::make_unique<Systems::SHIELD_WorldSystem>(nullptr, nullptr, m_params, m_seed);
}

void WorldGenViewer::DrawContents(Systems::SHIELD_WorldSystem* main_world_system,
                                  Rendering::RenderPipeline& pipeline,
                                  std::array<char, 256>& filter) {
    if (ImGui::BeginCombo("Terrain preset", m_filename.c_str())) {
        for (const auto& name : m_presets)
            if (ImGui::Selectable(name.c_str(), name == m_filename))
                SelectPreset(name);
        ImGui::EndCombo();
    }
    if (!m_error.empty())
        ImGui::TextWrapped("%s", m_error.c_str());
    if (m_filename.empty())
        return;
    // Re-create the world system if parameters have changed, then regenerate the texture.
    if (m_paramsChanged) {
        RecreateWorldSystem();
        RegenerateTexture();
        m_paramsChanged = false;
    }

    // --- Preview Section ---
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, 0));
    const float side = std::min(360.0f, ImGui::GetContentRegionAvail().x);
    ImGui::Image(static_cast<ImTextureID>(m_textureID), ImVec2(side, side));
    ImGui::PopStyleVar();
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("SDF Slice Preview\nSolid (Green), Air (Blue), Surface (White)");
    }
    ImGui::Text("Slice at Y: %.1f, Zoom: %.2fx", m_sliceY, m_zoom);
    if (ImGui::SliderFloat("Y Slice Level", &m_sliceY, -128.0f, 256.0f))
        RegenerateTexture();
    if (ImGui::SliderFloat("Zoom", &m_zoom, 0.05f, 5.0f))
        RegenerateTexture();

    // --- Parameter Section ---
    if (ImGui::CollapsingHeader("Generator Settings", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (ImGui::InputText(
                "Seed", m_seed_buf, sizeof(m_seed_buf), ImGuiInputTextFlags_CharsDecimal) &&
            Core::ParseNumber(m_seed_buf, m_seed)) {
            m_paramsChanged = true;
        }

        int checked_seed = 0;
        const bool invalid_seed = !Core::ParseNumber(m_seed_buf, checked_seed);
        if (invalid_seed)
            ImGui::TextDisabled("Enter a signed 32-bit seed");
        if (ImGui::Button("Regenerate preview"))
            Preview();
        if (m_dirty)
            ImGui::TextDisabled("Pending edits. Regenerate to validate and preview.");
        ImGui::BeginDisabled(m_dirty || invalid_seed || !m_error.empty() || m_paramsChanged);
        if (ImGui::Button("Export changed preset values"))
            m_export = Debug::ExportDraft(
                luminumbra::core::SystemConfig::DefaultUserOverlayPath(),
                "preset-changes.json",
                {{"base", m_filename},
                 {"seed", m_seed},
                 {"generation_params",
                  nlohmann::json::diff(m_original, m_preset.at("generation_params"))}});
        ImGui::TextWrapped("%s", m_export.c_str());
        ImGui::BeginDisabled(!main_world_system);
        if (ImGui::Button("Apply & Regenerate")) {
            if (main_world_system) {
                LUMINUMBRA_CORE_INFO("Applying new generator settings to the world.");
                pipeline.prepare_world_swap();
                main_world_system->set_params(m_params);
                main_world_system->set_seed(m_seed);
                main_world_system->regenerate_all_chunks(nullptr); // Pass physics system if needed
                // The swap retires old far terrain even when settings are unchanged;
                // restore the live world's waterfall geometry and spray afterward.
                pipeline.prepare_waterfalls(*main_world_system);
            }
        }
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        if (!main_world_system)
            ImGui::TextDisabled("Live application requires an ordinary local world");
    }

    const char* layers[] = {"Final density",
                            "Base elevation",
                            "Island mask",
                            "Cave density",
                            "Terrain density",
                            "Cave sign changes"};
    if (ImGui::Combo("Slice layer", &m_layer, layers, 6))
        RegenerateTexture();
    ImGui::InputText("Filter fields", filter.data(), filter.size());
    ImGui::SameLine();
    if (ImGui::SmallButton("Clear"))
        filter.front() = 0;
    if (Debug::DrawParameters(m_draft.fields, m_draft.Access(), m_history, filter.data()))
        m_dirty = true;

    //  the constrained layer-graph authoring panel, behind the
    // --worldgen-graph flag (m_graphEnabled). Renders the fixed pipeline stages as
    // ImGui cards (edges implicit/fixed in v1) over a preset JSON derived from the
    // viewer's current params. Read-only view in v1.
    if (m_graphEnabled) {
        RenderLayerGraphPanel();
    }
}

void WorldGenViewer::RenderLayerGraphPanel() {
    if (!ImGui::CollapsingHeader("Layer Graph (constrained)", ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }
    using namespace Luminumbra::world;

    const auto& preset = m_preset;
    const auto& gp = preset.at("generation_params");
    const LayerGraph graph = LayerGraphFromPreset(preset);

    ImGui::TextDisabled("Schema: %s  |  fixed topology, edges implicit", LayerGraphSchema());
    ImGui::Text("Pipeline order (base FBM ->... -> materials):");

    // One ImGui "card" per stage, drawn top-to-bottom in the fixed edge order.
    bool first = true;
    for (const LayerNode& n : graph.nodes) {
        if (!first) {
            // A fixed downward edge marker between consecutive stage cards.
            ImGui::Indent(12.0f);
            ImGui::TextDisabled("|");
            ImGui::TextDisabled("v");
            ImGui::Unindent(12.0f);
        }
        first = false;

        ImGui::PushID(LayerStageId(n.stage));
        ImGui::BeginChild(LayerStageId(n.stage),
                          ImVec2(0, 0),
                          ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border);
        ImGui::TextColored(n.present ? ImVec4(0.7f, 0.9f, 1.0f, 1.0f)
                                     : ImVec4(0.5f, 0.5f, 0.5f, 1.0f),
                           "%s",
                           LayerStageLabel(n.stage));
        if (!n.present) {
            ImGui::TextDisabled("  (inactive in this preset)");
        } else if (n.params.is_object()) {
            for (auto it = n.params.begin(); it != n.params.end(); ++it) {
                // Compact one-line readout of each scalar in the stage slice.
                ImGui::BulletText("%s = %s", it.key().c_str(), it.value().dump().c_str());
            }
        }
        ImGui::EndChild();
        ImGui::PopID();
    }

    // The bit-exact round-trip the determinism test pins, surfaced live so the
    // authoring tool proves Compile(graph) == the source params at a glance.
    const nlohmann::json compiled = CompileLayerGraph(graph);
    const bool bit_exact = (compiled == gp);
    ImGui::Separator();
    ImGui::TextColored(bit_exact ? ImVec4(0.5f, 1.0f, 0.5f, 1.0f) : ImVec4(1.0f, 0.4f, 0.4f, 1.0f),
                       "compile(graph) %s bit-exact to generation_params",
                       bit_exact ? "==" : "!=");
}

void WorldGenViewer::RegenerateTexture() {
    if (!m_viewerWorldSystem)
        return;

    for (int y = 0; y < m_textureSize; ++y) {
        for (int x = 0; x < m_textureSize; ++x) {
            // Map pixel coordinates to world coordinates for sampling
            float worldX =
                (static_cast<float>(x) - static_cast<float>(m_textureSize) / 2.0f) * m_zoom +
                m_offsetX;
            float worldZ =
                (static_cast<float>(y) - static_cast<float>(m_textureSize) / 2.0f) * m_zoom +
                m_offsetZ;
            Vec3 world_pos(worldX, m_sliceY, worldZ);

            const Systems::WorldGenLayerSample sample =
                m_viewerWorldSystem->SampleWorldGenLayers(world_pos);
            float density = sample.final_density;
            switch (m_layer) {
                case 1:
                    density = m_sliceY - sample.base_height;
                    break;
                case 2:
                    density = (sample.island_mask - 0.5f) * 64;
                    break;
                case 3:
                    density = sample.cave_density;
                    break;
                case 4:
                    density = sample.terrain_density;
                    break;
                case 5:
                    density =
                        (sample.terrain_density <= 0) != (sample.final_density <= 0) ? 0.0f : 1.0f;
                    break;
                default:
                    break;
            }

            // Color the pixel based on density
            uint8_t r = 0, g = 0, b = 0;
            if (density <= 0) { // Solid ground
                g = static_cast<uint8_t>(glm::clamp(150.0 + density * 5.0, 0.0, 255.0));
            } else { // Air
                b = static_cast<uint8_t>(glm::clamp(50.0 + density * 10.0, 0.0, 255.0));
            }
            // Highlight the zero-crossing (the surface) in white for clarity
            if (std::abs(density) < 0.5f) {
                r = 255;
                g = 255;
                b = 255;
            }

            // Write to the pixel buffer
            const auto index = static_cast<std::size_t>((y * m_textureSize + x) * 3);
            m_pixelBuffer[index] = r;
            m_pixelBuffer[index + 1] = g;
            m_pixelBuffer[index + 2] = b;
        }
    }

    // Upload the new pixel data to the GPU texture
    glBindTexture(GL_TEXTURE_2D, m_textureID);
    glTexSubImage2D(GL_TEXTURE_2D,
                    0,
                    0,
                    0,
                    m_textureSize,
                    m_textureSize,
                    GL_RGB,
                    GL_UNSIGNED_BYTE,
                    m_pixelBuffer.data());
    glBindTexture(GL_TEXTURE_2D, 0);
}

} // namespace Luminumbra::Client
