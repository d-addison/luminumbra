#include "app/KitBrowserPanel.h"
#include "app/KitPreviewPlan.h"

#include "core/Environment.h"
#include "core/Log.h"
#include "rendering/Camera.h"
#include "rendering/RenderPipeline.h"

#include <cinttypes>
#include <cmath>
#include <imgui.h>
#include <utility>

namespace Luminumbra::Client::App {
namespace {
void DrawBounds(const KitPreview& frame, const glm::dmat4& viewProjection) {
    auto* draw = ImGui::GetBackgroundDrawList();
    const auto size = ImGui::GetIO().DisplaySize;
    const auto project = [&](glm::dvec3 world) -> std::optional<ImVec2> {
        const auto clip = viewProjection * glm::dvec4(world, 1);
        if (clip.w <= 0 || clip.z < 0 || clip.z > clip.w)
            return std::nullopt;
        return ImVec2{size.x * static_cast<float>(0.5 + 0.5 * clip.x / clip.w),
                      size.y * static_cast<float>(0.5 - 0.5 * clip.y / clip.w)};
    };
    std::array<std::optional<ImVec2>, 8> corners{};
    for (std::size_t mask = 0; mask < corners.size(); ++mask) {
        glm::dvec3 point;
        for (std::size_t axis = 0; axis < 3; ++axis)
            point[static_cast<int>(axis)] =
                (mask & (1u << axis)) ? frame.bounds.maximum[axis] : frame.bounds.minimum[axis];
        corners[mask] = project(point);
        for (auto bit : {1u, 2u, 4u}) {
            const auto& a = corners[mask];
            const auto& b = corners[mask ^ bit];
            if ((mask & bit) && a && b)
                draw->AddLine(*a, *b, IM_COL32(69, 223, 255, 240), 1.5f);
        }
    }
    if (const auto pivot = project(frame.pivot)) {
        draw->AddCircleFilled(*pivot, 5, IM_COL32(255, 170, 31, 255));
        draw->AddCircle(*pivot, 6, IM_COL32(10, 10, 10, 255));
    }
}
} // namespace

KitBrowserPanel::KitBrowserPanel(std::filesystem::path path, KitBrowser::Placement place)
    : root(std::move(path))
    , browser(std::move(place)) {}

DeveloperWidgetService KitBrowserPanel::Widget(Debug::AvailabilityFn available) {
    return {{},
            [this, world = std::move(available)](Debug::DeveloperFrameAdapter&) {
                Draw(world ? world() : Debug::Availability{});
            },
            [this](bool visible) {
                if (!visible)
                    Stop();
            }};
}

void KitBrowserPanel::Load() {
    loaded = true;
    browser.Load(root / "parts-library",
                 root / "build/parts-library",
                 root / "build/kit-browser",
                 root / "data/common");
    kit.clear();
    part.clear();
    level = 0;
    message.clear();
}

std::optional<KitPlacement>
KitBrowserPanel::Part(const std::string& key, const std::string& id, const std::string& pin) {
    if (!loaded)
        Load();
    return browser.Part(key, id, pin);
}

void KitBrowserPanel::Stop() {
    browser.Clear();
    message.clear();
}

void KitBrowserPanel::Draw(const Debug::Availability& world) {
    if (ImGui::Checkbox("World preview", &worldPreview))
        Stop();
    if (worldPreview) {
        region.Draw(root);
        return;
    }
    if (!world.available) {
        ImGui::TextWrapped("Pinned part preview requires a loaded world.");
        return;
    }
    try {
        if (!loaded || ImGui::Button("Reload pinned kits"))
            Load();
        const auto& report = browser.Residency();
        const auto totals = [](const char* label, const KitTotals& value) {
            ImGui::Text("%s  %zu kits  %" PRIu64 " bytes", label, value.kits, value.bytes);
        };
        totals("Attempted", report.attempted);
        totals("Loaded", report.loaded);
        totals("Refused", report.refused);
        totals("Peak", report.peak);
        for (const auto& [key, reason] : report.diagnostics)
            ImGui::TextWrapped("%s", reason.c_str());
        if (report.attempted.kits == 0) {
            ImGui::TextWrapped(
                "Fetch a pinned bundle and run tools/assets/prepare_kit_browser.py.");
        } else if (!browser.Kits().empty()) {
            if (ImGui::BeginCombo("Bundle", kit.empty() ? "Select a bundle" : kit.c_str())) {
                for (const auto& [key, entry] : browser.Kits()) {
                    if (ImGui::Selectable(key.c_str(), kit == key)) {
                        Stop();
                        kit = key;
                        part.clear();
                        level = 0;
                    }
                }
                ImGui::EndCombo();
            }
            if (!kit.empty()) {
                const auto& bundle = browser.Kits().at(kit);
                ImGui::Text("Kit %s  /  %zu parts",
                            bundle.manifest.kitId.c_str(),
                            bundle.manifest.parts.size());
                ImGui::Text("GLBs  %" PRIu64 " bytes  /  Textures  %" PRIu64 " bytes",
                            bundle.glbBytes,
                            bundle.textureBytes);
                bool change = false;
                if (ImGui::BeginCombo("Part", part.empty() ? "Select a part" : part.c_str())) {
                    for (const auto& [id, entry] : bundle.manifest.parts) {
                        if (ImGui::Selectable(id.c_str(), part == id)) {
                            part = id;
                            level = 0;
                            change = true;
                        }
                    }
                    ImGui::EndCombo();
                }
                if (!part.empty()) {
                    const auto& entry = bundle.manifest.parts.at(part);
                    ImGui::Text("Kind  %s", entry.kind.c_str());
                    for (std::size_t i = 0; i < entry.lodGlbs.size(); ++i) {
                        const auto& name = entry.lodGlbs[i];
                        const auto label = "LOD " + std::to_string(i) + "  " + name;
                        if (ImGui::RadioButton(label.c_str(), i == level)) {
                            level = i;
                            change = true;
                        }
                        for (const auto& [slot, value] : bundle.lods.at(name).finishes) {
                            const auto color = KitBrowser::FinishColor(value);
                            ImGui::TextColored({color.r, color.g, color.b, 1},
                                               "    %s  %s",
                                               slot.c_str(),
                                               value.c_str());
                        }
                    }
                    if (change || (!browser.Active() && ImGui::Button("Preview"))) {
                        Stop();
                        browser.Select(kit, part, level);
                    }
                    if (browser.Active()) {
                        ImGui::SliderFloat("Rotation", &yaw, -180, 180, "%.1f deg");
                        ImGui::Checkbox("Finish classes", &finish);
                        ImGui::Checkbox("Bounds and pivot", &overlay);
                        if (ImGui::Button("Clear preview"))
                            Stop();
                        if (browser.CanPlace()) {
                            ImGui::SameLine();
                            if (ImGui::Button("Place"))
                                message = browser.Place()
                                              ? "Placed through the host placement path."
                                              : "Placement refused by the host. The log "
                                                "names the reason.";
                            if (browser.Active())
                                ImGui::TextWrapped("Rotation is preview only.");
                        } else if (browser.Placeable()) {
                            ImGui::TextWrapped("No placement handler is registered for kit props.");
                        }
                    }
                }
            }
        }
    } catch (const std::exception& error) {
        message = error.what();
    }
    if (!message.empty())
        ImGui::TextWrapped("%s", message.c_str());
}

void KitBrowserPanel::Restore(Rendering::RenderPipeline& renderer) {
    if (!attached)
        return;
    renderer.set_authored_static_draws({});
    renderer.set_taau_enabled(previousTaau);
    renderer.set_render_scale(previousScale);
    attached = false;
}

void KitBrowserPanel::BeginFrame(
    Rendering::RenderPipeline& renderer,
    bool visible,
    bool sceneCapture,
    const std::shared_ptr<const Rendering::StaticDrawSnapshot>& placed) {
    const auto plan = KitPreviewPlan::Begin(
        {browser.Active(), capture, sceneCapture, visible, placed != nullptr});
    if (plan.clearGround)
        ground.Import({});
    if (plan.endCapture) {
        Stop();
        capture = false;
    }
    if (plan.stopHidden)
        Stop();
    if (plan.restoreRenderer)
        Restore(renderer);
    if (plan.beginCapture) {
        if (const auto setting = Core::ReadEnvironment("LUMIN_KIT_PREVIEW")) {
            Load();
            const auto controls = browser.SelectCapture(*setting);
            yaw = controls.yaw;
            finish = controls.finish;
            capture = true;
        }
    }
}

bool KitBrowserPanel::Submit(Rendering::RenderPipeline& renderer,
                             const Rendering::Camera& camera,
                             std::shared_ptr<const Rendering::StaticDrawSnapshot> current,
                             std::shared_ptr<const Rendering::StaticDrawSnapshot> world,
                             HeldDraws* held) {
    ground.Import(std::move(current));
    const auto width = renderer.screen_width();
    const auto height = renderer.screen_height();
    if (world && (width > 4096 || height > 4096)) {
        if (!std::exchange(oversized, true))
            LUMINUMBRA_CORE_WARN("World kit parts are hidden: the viewport exceeds 4096 per axis.");
        world.reset();
    }
    const bool shown = world != nullptr;
    const bool fits = width <= 4096 && height <= 4096;
    const auto placed = [&]() -> HeldDraws::Draws {
        if (!fits || !ground.HasParts())
            return {};
        return ground.Select(renderer.lod_view(camera), camera.Position);
    };
    if (browser.Active()) {
        try {
            if (!width || !height || !fits)
                throw std::invalid_argument(
                    "Static preview requires a viewport up to 4096 per axis.");
            const glm::dmat4 view = camera.GetViewMatrix();
            const auto frame = browser.Frame(glm::inverse(view), yaw, finish);
            const auto count = frame.draws ? frame.draws->draws.size() : 0;
            if (KitPreviewPlan::EntersPreview(browser.Active(), count)) {
                auto draws = composition.Compose(world, placed(), frame.draws, held);
                // Inspect the authored image at native resolution without TAAU.
                if (!attached) {
                    previousScale = renderer.render_scale();
                    previousTaau = renderer.taau_enabled();
                    attached = true;
                }
                renderer.set_taau_enabled(false);
                if (renderer.render_scale() != 1)
                    renderer.set_render_scale(1);
                if (renderer.render_scale() != 1)
                    throw std::runtime_error("Native resolution unavailable for kit preview.");
                renderer.set_authored_static_draws(std::move(draws));
                if (overlay && !capture) {
                    const auto projection = camera.GetProjectionMatrix(static_cast<int>(width),
                                                                       static_cast<int>(height));
                    DrawBounds(frame, glm::dmat4(projection) * view);
                }
                return shown;
            }
        } catch (const std::exception& error) {
            const auto failure = KitPreviewPlan::OnPreviewFailure(capture);
            if (failure.stopBrowser)
                Stop();
            if (failure.restoreRenderer)
                Restore(renderer);
            if (failure.rethrow)
                throw;
            if (failure.showMessage)
                message = error.what();
        }
    }

    // Even on preview refusal, install this frame's complete gameplay placements.
    Restore(renderer);
    if (fits)
        world = composition.Compose(std::move(world), placed(), {}, held);
    renderer.set_authored_static_draws(std::move(world));
    return shown;
}
} // namespace Luminumbra::Client::App
