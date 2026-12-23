#pragma once

#include "debug/AuthoringParameters.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "rendering/rhi/PreviewImage.h"
#include <array>
#include <memory>
#include <string>
#include <vector>

// Forward-declare so we don't need to include ImGui here
struct ImGuiContext;

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::Rendering {
class RenderPipeline;
}

namespace Luminumbra::Client {

class WorldGenViewer {
public:
    explicit WorldGenViewer(std::filesystem::path root);
    const auto& Fields() const {
        return m_draft.fields;
    }
    ~WorldGenViewer();

    static const char* LayerArtifactSchema();

    //  enable the CONSTRAINED layer-graph authoring panel
    // (flagged via --worldgen-graph). Off by default so the normal inspector is
    // unchanged; when on, an "Layer Graph (constrained)" panel renders the fixed
    // pipeline stages as ImGui cards over the viewer's current params.
    void SetGraphEnabled(bool enabled) {
        m_graphEnabled = enabled;
    }
    bool GraphEnabled() const {
        return m_graphEnabled;
    }

    // Draw preview contents. A null live world disables the explicit application operation.
    void DrawContents(Systems::SHIELD_WorldSystem* main_world_system,
                      Rendering::RenderPipeline& pipeline,
                      std::array<char, 256>& filter);

private:
    // Regenerates the preview texture based on current parameters.
    void RegenerateTexture();

    //  renders the constrained fixed-topology layer graph as a
    // column of ImGui stage cards (edges implicit/fixed in v1) over a preset JSON
    // derived from the viewer's current params. Read-only authoring view.
    void RenderLayerGraphPanel();

    // Re-creates the internal world system when parameters change.
    void RecreateWorldSystem();

    // A separate world system instance for live editing, doesn't affect the game world.
    std::unique_ptr<Systems::SHIELD_WorldSystem> m_viewerWorldSystem;

    // Generation parameters that can be modified in the UI.
    Systems::TerrainGenParams m_params;
    void SelectPreset(const std::string& filename);
    void Preview();
    std::filesystem::path m_root;
    std::vector<std::string> m_presets;
    std::string m_filename, m_error, m_export;
    nlohmann::json m_preset, m_original;
    Debug::ParameterDraft m_draft;
    UI::Edits m_history;
    bool m_dirty = true;
    int m_seed = 1337;
    char m_seed_buf[128]; // Buffer for text input of seed

    // A "dirty" flag to trigger regeneration when a parameter is changed.
    bool m_paramsChanged = true;

    //  constrained layer-graph authoring panel toggle (set from
    // the --worldgen-graph flag). Default off — the inspector is byte-identical.
    bool m_graphEnabled = false;

    // Viewer settings
    float m_sliceY = 64.0f;
    float m_zoom = 1.0f;
    float m_offsetX = 0.0f;
    float m_offsetZ = 0.0f;
    int m_layer = 0;
    // Retained terrain slice for the debug window.
    Rendering::Rhi::PreviewImage m_image{Rendering::Rhi::PreviewUse::TerrainSlice};
    const int m_textureSize = 192;
    std::vector<unsigned char> m_pixelBuffer;
};

} // namespace Luminumbra::Client
