#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include "app/DebugOverlays.h"

#include "app/HudDocumentSignatures.h"
#include "app/HudGameState.h"
#include "app/NeedsPanel.h"
#include "app/PlayerChoices.h"
#include "audio/IAudioManager.h"
#include "core/Log.h"
#include "core/RuntimeScenarioConfig.h"
#include "core/StrictNumeric.h"
#include "debug/GpuInspector.h"
#include "input/GamepadInput.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/components/PlantComponents.h"
#include "luminumbra_common/core/FramePacing.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/systems/FarmingSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/BodyNeeds.h"
#include "luminumbra_common/world/GameSession.h"
#include "player/InputActions.h"
#include "rendering/Camera.h"
#include "rendering/FarWorldBudgetDisplay.h"
#include "rendering/PixelIo.h"
#include "rendering/RenderPipeline.h"
#include "rendering/Shader.h"
#include "rendering/rhi/ProgramInspection.h"
#include "ui/Rml_UIManager.h"

#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>
#include <imgui.h>

namespace Luminumbra::Client::App {

using namespace Luminumbra::Client::ScenarioHarness;

namespace {

// Compare inputs against the existing signature without constructing an owning key.
// Integer formatting needs at most digits10 + one digit + a sign (and one spare).
bool ConsumeHudSignature(std::string_view& signature, std::string_view part) {
    if (!signature.starts_with(part)) {
        return false;
    }
    signature.remove_prefix(part.size());
    return true;
}

template<std::integral T>
bool ConsumeHudSignature(std::string_view& signature, T value) {
    char digits[std::numeric_limits<T>::digits10 + 3];
    const auto result = std::to_chars(std::begin(digits), std::end(digits), value);
    return result.ec == std::errc{} &&
           ConsumeHudSignature(
               signature, std::string_view(digits, static_cast<std::size_t>(result.ptr - digits)));
}

template<typename... Parts>
bool ConsumeHudSignatureParts(std::string_view& signature, const Parts&... parts) {
    return (ConsumeHudSignature(signature, parts) && ...);
}

template<typename... Parts>
bool HudSignatureMatches(std::string_view signature, const Parts&... parts) {
    return ConsumeHudSignatureParts(signature, parts...) && signature.empty();
}

// The farming HUD. Signature-gated and render-only (reads sim state). The free camera hides
// the whole HUD, so nothing is updated behind it.
void UpdateFarmHud(ClientAppContext& app,
                   const LocalBodyHost& player,
                   Luminumbra::Rendering::Camera* camera,
                   Luminumbra::Client::Rml_UIManager* uiManager,
                   Luminumbra::world::GameSession* gameSession) {
    if (uiManager) {
        InvalidateHudSignaturesOnDocumentChange(app.hud.hudDocumentGeneration,
                                                uiManager->document_generation(),
                                                app.hud.game->farmHudSig);
    }

    //  farming HUD — seed/harvest inventory + the crop the
    // player is facing (stage + quality + a harvest hint). Shown once the
    // player is near a crop or has farmed, so it never clutters a non-farming
    // session. Signature-gated like the objective tracker; render-only (reads
    // sim state).
    if (!app.hud.freeCamera.active() && uiManager && uiManager->GetContext() && gameSession &&
        camera) {
        if (uiManager->GetContext()->GetDocument("hud")) {
            namespace FC = Luminumbra::Components;
            const auto& freg = gameSession->GetRegistry();
            const glm::vec3 ffwd =
                glm::normalize(glm::vec3(camera->Front.x, 0.0f, camera->Front.z));
            const glm::vec3 aimXZ = glm::vec3(camera->Position) + ffwd * 3.0f;
            const Luminumbra::Vec3 aimv(aimXZ.x, camera->Position.y, aimXZ.z);
            const entt::entity crop =
                luminumbra::foliage::FarmingController::NearestPlant(freg, aimv, 3.0f);
            // Show once farming is in play: a crop in reach, a seed spent /
            // harvest made, or the player has cycled the species picker (so
            // it's discoverable).
            const bool farmed =
                app.hud.game->farming.seeds != 5 || app.hud.game->farming.harvests > 0;
            const bool show =
                (crop != entt::null) || farmed || app.hud.game->farmSelectedSpecies != 0;
            static constexpr const char* kStage[] = {
                "seed", "sprout", "juvenile", "mature", "flowering", "fruiting"};
            const bool has_crop = crop != entt::null && freg.all_of<FC::PlantGrowthComponent>(crop);
            std::string_view crop_species = "crop";
            int crop_stage = 0;
            int crop_quality = 0;
            bool crop_ready = false;
            if (has_crop) {
                const auto& g = freg.get<FC::PlantGrowthComponent>(crop);
                crop_stage = g.stage < 6 ? static_cast<int>(g.stage) : 5;
                crop_quality = static_cast<int>(g.quality);
                crop_ready = g.stage >= static_cast<std::uint8_t>(FC::PlantStage::Mature);
                if (app.hud.game->farmSpecies.loaded()) {
                    for (const auto& t : app.hud.game->farmSpecies.all()) {
                        if (luminumbra::foliage::SpeciesId16(t.id) == g.species_id) {
                            crop_species = t.id;
                            break;
                        }
                    }
                }
            }
            // Species storage remains stable throughout this update.
            std::string_view selName = "wheat";
            if (app.hud.game->farmSpecies.loaded() && !app.hud.game->farmSpecies.all().empty())
                selName = app.hud.game->farmSpecies
                              .all()[static_cast<std::size_t>(app.hud.game->farmSelectedSpecies) %
                                     app.hud.game->farmSpecies.all().size()]
                              .id;
            const auto hint = show ? FarmHint(app.hud, player) : std::string();
            std::string_view crop_signature = app.hud.game->farmHudSig;
            const bool inventory_matches = ConsumeHudSignatureParts(crop_signature,
                                                                    hint,
                                                                    show ? "1" : "0",
                                                                    selName,
                                                                    " - ",
                                                                    app.hud.game->farming.seeds,
                                                                    " seeds - ",
                                                                    app.hud.game->farming.harvests,
                                                                    " harvested|");
            const bool crop_matches = has_crop
                                          ? HudSignatureMatches(crop_signature,
                                                                crop_species,
                                                                " - ",
                                                                kStage[crop_stage],
                                                                " - quality ",
                                                                crop_quality,
                                                                crop_ready ? " - ready" : "")
                                          : HudSignatureMatches(crop_signature, "no crop in reach");
            if (!inventory_matches || !crop_matches) {
                const std::string inv =
                    std::string(selName) + " - " + std::to_string(app.hud.game->farming.seeds) +
                    " seeds - " + std::to_string(app.hud.game->farming.harvests) + " harvested";
                std::string cropText = "no crop in reach";
                if (has_crop) {
                    cropText = std::string(crop_species) + " - " + kStage[crop_stage] +
                               " - quality " + std::to_string(crop_quality);
                    if (crop_ready) {
                        cropText += " - ready";
                    }
                }
                app.hud.game->farmHudSig = hint + (show ? "1" : "0") + inv + "|" + cropText;
                if (auto* e = uiManager->HostedElement("farm_hint")) {
                    e->SetInnerRML(hint);
                }
                if (auto* e = uiManager->HostedElement("farming_panel"))
                    e->SetClass("hidden", !show);
                if (auto* e = uiManager->HostedElement("farm_inv"))
                    e->SetInnerRML(inv);
                if (auto* e = uiManager->HostedElement("farm_crop"))
                    e->SetInnerRML(cropText);
            }
        }
    }
}

// Shows the prompt that play wrote this frame, or hides it.
void UpdateUsePrompt(ClientAppContext& app, Luminumbra::Client::Rml_UIManager* uiManager) {
    auto& game = *app.hud.game;
    std::string prompt = std::exchange(game.usePrompt, {});
    if (app.hud.freeCamera.active())
        prompt.clear();
    else if (PadPrompts(app.hud)) {
        // Seeds and spade stay named; going back to empty hands is said for a moment.
        const auto tool = app.hud.pad->Tool();
        if (tool != game.padToolShown) {
            game.padToolShown = tool;
            game.padToolShownUntil = glfwGetTime() + 2.0;
        }
        if (tool != Input::PadTool::Hands || glfwGetTime() < game.padToolShownUntil) {
            const auto& all = game.farmSpecies.all();
            const std::string species =
                all.empty()
                    ? std::string()
                    : all[static_cast<std::size_t>(game.farmSelectedSpecies) % all.size()].id;
            prompt = PadToolLine(
                         tool,
                         [&](InputAction action) {
                             const auto bound = PadBindingOf(app.hud.pad->Bindings(), action);
                             return bound ? PadBindingLabel(bound) : std::string();
                         },
                         species) +
                     prompt;
        }
    }
    auto* element = uiManager ? uiManager->HostedElement("use_prompt") : nullptr;
    // A reloaded page starts hidden, whatever was shown before.
    if (element &&
        (prompt != game.usePromptShown || element->IsClassSet("hidden") != prompt.empty())) {
        element->SetClass("hidden", prompt.empty());
        element->SetInnerRML(prompt);
        game.usePromptShown = std::move(prompt);
    }
}

// The needs of the player's own body, and once in every world the rule that they follow.
void UpdateNeeds(ClientAppContext& app,
                 Luminumbra::Client::Rml_UIManager* uiManager,
                 Luminumbra::Client::IAudioManager* audioManager,
                 const Luminumbra::world::GameSession* gameSession) {
    auto* panel = uiManager ? uiManager->HostedElement("needs_panel") : nullptr;
    if (!panel || !gameSession)
        return;
    auto& game = *app.hud.game;
    const auto& world = gameSession->GetMetadata().worldId;
    const auto values = app.hud.freeCamera.active()
                            ? std::nullopt
                            : Luminumbra::Client::App::ReadNeeds(*gameSession, game.needsBody);
    if (auto* const element = uiManager->HostedElement("down_notice")) {
        auto notice = Luminumbra::Client::App::DownNotice(*gameSession, game.needsBody);
        if (notice != game.downNotice) {
            element->SetClass("hidden", notice.empty());
            element->SetInnerRML(notice);
            game.downNotice = std::move(notice);
        }
    }
    const auto cue =
        Luminumbra::Client::App::UpdateNeedsPanel(*panel, game.needs, values, world, glfwGetTime());
    if (audioManager && !cue.empty())
        audioManager->PlayOneShot2D(cue);
    const auto* needs = gameSession->Needs();
    if (game.needs.Announce(world, needs && needs->survival()))
        uiManager->ShowMessage("Survival world: hunger, cold and rain wear you down sooner.");
}

void SaveFreeCameraScreenshot(ClientAppContext& app,
                              GLFWwindow* window,
                              const std::string& root_path_str,
                              Luminumbra::Client::IAudioManager* audioManager) {
    if (!app.hud.freeCamera.TakeScreenshotRequest())
        return;
    int width = 0;
    int height = 0;
    glfwGetFramebufferSize(window, &width, &height);
    std::vector<unsigned char> pixels;
    const int saved =
        ReadPhotoCapturePixels(width, height, pixels)
            ? Luminumbra::Rendering::SavePlayerScreenshot(root_path_str, width, height, pixels)
            : 0;
    if (saved <= 0) {
        LUMINUMBRA_CORE_ERROR("Screenshot could not be saved. Check the output directory.");
        return;
    }
    if (audioManager)
        audioManager->PlayOneShot2D("camera_shutter");
    LUMINUMBRA_CORE_INFO("Saved screenshots/screenshot-{}.ppm", saved);
}

} // namespace

void UpdateGameplayHud(ClientAppContext& app,
                       const LocalBodyHost& player,
                       GameState currentState,
                       GLFWwindow* window,
                       const std::string& root_path_str,
                       Luminumbra::Rendering::Camera* camera,
                       Luminumbra::Client::Rml_UIManager* uiManager,
                       Luminumbra::Client::IAudioManager* audioManager,
                       Luminumbra::world::GameSession* gameSession,
                       const ScenarioHarness::RuntimeScenarioConfig& scenario_config) {
    if (currentState != GameState::IN_GAME || scenario_config.active() || app.hud.paused)
        return;
    UpdateFarmHud(app, player, camera, uiManager, gameSession);
    UpdateUsePrompt(app, uiManager);
    UpdateNeeds(app, uiManager, audioManager, gameSession);
    SaveFreeCameraScreenshot(app, window, root_path_str, audioManager);
}

void DrawCreatureNameplates(ClientAppContext& app,
                            GLFWwindow* window,
                            Luminumbra::Rendering::Camera* camera,
                            Luminumbra::world::GameSession* gameSession) {
    //  Minecraft-style floating ID nameplates above each creature's head. Projects
    // the world position to screen via the camera and draws a label (id + sex + generation)
    // into the ImGui foreground list, so it shows in the live view AND in the demo capture
    // (this runs even during the timelapse, unlike the gated debug windows below).
    if (app.overlay.imgui_enabled && camera && gameSession) {
        int fbw = 0, fbh = 0;
        glfwGetFramebufferSize(window, &fbw, &fbh);
        if (fbw > 0 && fbh > 0) {
            const float aspect = static_cast<float>(fbw) / static_cast<float>(fbh);
            const glm::mat4 vp =
                glm::perspective(glm::radians(camera->Zoom), aspect, 0.1f, 10000.0f) *
                camera->GetViewMatrix();
            auto* dl = ImGui::GetForegroundDrawList();
            auto& reg = gameSession->GetRegistry();
            auto view = reg.view<const Luminumbra::Components::CreatureComponent,
                                 const Luminumbra::Components::TransformComponent>();
            for (auto e : view) {
                const auto& cr = view.get<const Luminumbra::Components::CreatureComponent>(e);
                const auto& tf = view.get<const Luminumbra::Components::TransformComponent>(e);
                const glm::vec4 clip =
                    vp * glm::vec4(tf.position.x, tf.position.y + 2.4f, tf.position.z, 1.0f);
                if (clip.w <= 0.05f)
                    continue; // behind the camera
                const float sx = (clip.x / clip.w * 0.5f + 0.5f) * static_cast<float>(fbw);
                const float sy = (1.0f - (clip.y / clip.w * 0.5f + 0.5f)) * static_cast<float>(fbh);
                char label[48];
                const unsigned idx = static_cast<unsigned>(entt::to_entity(e));
                if (cr.eaten) {
                    std::snprintf(label, sizeof(label), "#%u dead", idx);
                } else if (cr.is_predator) {
                    std::snprintf(label, sizeof(label), "#%u PRED", idx);
                } else if (const auto* gn =
                               reg.try_get<Luminumbra::Components::CreatureGenomeComponent>(e)) {
                    std::snprintf(label,
                                  sizeof(label),
                                  "#%u %c g%u",
                                  idx,
                                  gn->female ? 'F' : 'M',
                                  gn->generation);
                } else {
                    std::snprintf(label, sizeof(label), "#%u", idx);
                }
                const ImVec2 sz = ImGui::CalcTextSize(label);
                const ImVec2 at(sx - sz.x * 0.5f, sy - sz.y);
                dl->AddRectFilled({at.x - 4, at.y - 2},
                                  {at.x + sz.x + 4, at.y + sz.y + 2},
                                  ImGui::GetColorU32(ImGuiCol_WindowBg));
                dl->AddText(at, ImGui::GetColorU32(ImGuiCol_Text), label);
            }
        }
    }
}

void DrawFarmDiagnosticsContents(ClientAppContext& app) {
    ImGui::Text("Seeds: %d  harvests: %d  yield: %.1f",
                app.hud.game->farming.seeds,
                app.hud.game->farming.harvests,
                app.hud.game->farming.total_yield);
}

static void DrawModelDetail(const char* pass, const Rendering::ModelDetailStats& detail) {
    ImGui::Text("%s   %llu instances   %.2f tris/instance",
                pass,
                static_cast<unsigned long long>(detail.visible_instances()),
                detail.triangles_per_visible_instance());
    ImGui::TextUnformatted("  LOD0..4");
    for (const auto count : detail.lod_histogram) {
        ImGui::SameLine();
        ImGui::Text("%llu", static_cast<unsigned long long>(count));
    }
    ImGui::SameLine();
    ImGui::Text("merged %llu", static_cast<unsigned long long>(detail.merged_proxies));
}

void DrawGpuProfilerContents(Luminumbra::Rendering::RenderPipeline& renderPipeline,
                             Luminumbra::Client::Rml_UIManager* uiManager,
                             const Debug::GpuInspection& inspection) {
    const auto& gp = renderPipeline.get_last_render_pass_stats();
    const auto& over = ImGui::GetStyleColorVec4(ImGuiCol_PlotLinesHovered);
    const auto& okc = ImGui::GetStyleColorVec4(ImGuiCol_PlotLines);
    if (inspection.total_ms) {
        ImGui::TextColored(*inspection.total_ms > 3.333 ? over : okc,
                           "Selected GPU passes: %6.3f ms   (reference 3.333 ms @ 300fps)",
                           *inspection.total_ms);
    } else {
        ImGui::TextUnformatted("Selected GPU passes: unavailable");
    }
    const double ui_ms = uiManager ? uiManager->GetLastUiFrameMs() : 0.0;
    if (std::isfinite(ui_ms) && ui_ms > 0)
        ImGui::Text("UI submit (CPU, age unknown): %6.3f ms", ui_ms);
    else
        ImGui::TextUnformatted("UI submit (CPU): unavailable");
    ImGui::Separator();
    for (const auto& panel : inspection.panels) {
        if (!panel)
            continue;
        for (std::size_t i = 0; i < panel->metric_count; ++i) {
            const auto& metric = panel->metrics[i];
            if (metric.value)
                ImGui::TextColored(*metric.value > 1.0 ? over : okc,
                                   "  %-11s %7.3f ms",
                                   metric.label.data(),
                                   *metric.value);
            else
                ImGui::Text("  %s: unavailable (%s)",
                            metric.label.data(),
                            luminumbra::core::MetricAvailabilityName(metric.availability));
            ImGui::SameLine();
            ImGui::Text("%s, age %s",
                        metric.source.data(),
                        metric.age_frames ? std::to_string(*metric.age_frames).c_str() : "unknown");
        }
    }
    if (inspection.ssao_total_ms)
        ImGui::Text("  SSAO including blur: %.3f ms", *inspection.ssao_total_ms);
    else
        ImGui::TextUnformatted("  SSAO including blur: unavailable");
    ImGui::Separator();
    DrawModelDetail("Camera G-buffer", gp.model_detail.gbuffer);
    DrawModelDetail("Camera glass", gp.model_detail.glass);
    for (std::size_t i = 0; i < gp.model_detail.shadow_cascades.size(); ++i) {
        ImGui::Text("Cascade %zu", i);
        ImGui::SameLine();
        DrawModelDetail("shadow", gp.model_detail.shadow_cascades[i]);
    }
    ImGui::Separator();
    const auto& prep = gp.preparation;
    ImGui::Text("Chunk snapshots   %llu reused   %llu rebuilt",
                static_cast<unsigned long long>(prep.snapshots_reused),
                static_cast<unsigned long long>(prep.snapshots_rebuilt));
    ImGui::Text("Water lists       %llu reused   %llu rebuilt   %llu upload scans skipped",
                static_cast<unsigned long long>(prep.water_lists_reused),
                static_cast<unsigned long long>(prep.water_lists_rebuilt),
                static_cast<unsigned long long>(prep.water_scans_skipped));
    ImGui::Text("terrain: %5zu draws  %5zu chunks  %7zu tris",
                gp.terrain_draws,
                gp.terrain_visible_chunks,
                gp.terrain_indices_drawn / 3);
    ImGui::Text("far-LOD: %5zu draws  %7zu tris", gp.far_region_draws, gp.far_indices_drawn / 3);
    ImGui::Text("skinned  %5zu draws  %7zu tris", gp.skinned_draws, gp.skinned_indices_drawn / 3);
    ImGui::Text("props    %5zu draws  %7llu tris",
                gp.static_prop_draws,
                static_cast<unsigned long long>(gp.static_prop_triangles));
    const auto& fw = renderPipeline.far_world_diagnostic();
    using namespace Luminumbra::Rendering;
    const auto selection = renderPipeline.far_world_reporting_state().selection;
    ImGui::Text("far world: requested %s / effective %s / refusal %s",
                FarWorldModeName(selection.requested),
                FarWorldModeName(selection.effective),
                FarWorldRefusalName(selection.refusal));
    ImGui::Text("epoch %llu frame %llu plane %.0f numeric %d; advanced %d submitted %d",
                static_cast<unsigned long long>(fw.world_epoch),
                static_cast<unsigned long long>(fw.frame),
                static_cast<double>(fw.far_plane),
                static_cast<int>(fw.numeric),
                fw.advanced,
                fw.submission_occurred);
    const auto cave_policy_name = [](std::optional<Luminumbra::World::FarCaveMode> policy) {
        if (!policy)
            return "none";
        return *policy == Luminumbra::World::FarCaveMode::BoxFiltered ? "BoxFiltered"
                                                                      : "BandLimited";
    };
    ImGui::Text("cave policy: requested %s / bound %s",
                cave_policy_name(fw.requested_cave_policy),
                cave_policy_name(fw.bound_cave_policy));
    ImGui::Text("submission refusal: %s", FarWorldSubmissionRefusalName(fw.submission_refusal));
    if (fw.authority_kind == FarWorldAuthorityKind::Session) {
        ImGui::Text("session generation %llu serving %llu; serial %llu / target %llu ready %d",
                    static_cast<unsigned long long>(fw.bake_generation),
                    static_cast<unsigned long long>(fw.serving_committed_generation),
                    static_cast<unsigned long long>(fw.serving_serial),
                    static_cast<unsigned long long>(fw.target_serial),
                    fw.latest_target_ready);
        ImGui::Text("manifest %llu; source/capture error %d/%d; admission status %d",
                    static_cast<unsigned long long>(fw.manifest_fingerprint),
                    static_cast<int>(fw.source_failure.source),
                    static_cast<int>(fw.source_failure.capture),
                    static_cast<int>(renderPipeline.far_world_renderer().AdmissionStatus()));
        if (fw.refresh_work) {
            const auto& work = *fw.refresh_work;
            ImGui::Text("source read/copied bytes %llu/%llu decode %llu (%.3f ms)",
                        static_cast<unsigned long long>(work.source_read_bytes),
                        static_cast<unsigned long long>(work.source_copied_bytes),
                        static_cast<unsigned long long>(work.source_decode_work),
                        work.source_ms);
            ImGui::Text("capture/admission work %llu/%llu records %llu height observations %llu",
                        static_cast<unsigned long long>(work.capture_work),
                        static_cast<unsigned long long>(work.admission_work),
                        static_cast<unsigned long long>(work.admission_records),
                        static_cast<unsigned long long>(work.admission_height_observations));
        } else {
            ImGui::TextUnformatted("refresh work: unavailable");
        }
    }
    ImGui::Text("selected %d; draws %zu indices %zu; suppression %s; water capability %d",
                selection.effective == FarWorldMode::Ladder,
                fw.draws,
                fw.indices,
                selection.submit ? "None" : "SubmissionOverride",
                static_cast<int>(fw.water_capability));
    if (!fw.captured) {
        ImGui::TextUnformatted("Frame streaming work unavailable (snapshot unavailable).");
    } else if (fw.advanced && selection.effective == FarWorldMode::Ladder) {
        ImGui::Text("upload attempts %zu debit %llu success %llu horizon refusal %d",
                    fw.upload.upload_attempts,
                    static_cast<unsigned long long>(fw.upload.upload_bytes),
                    static_cast<unsigned long long>(fw.upload.successful_upload_bytes),
                    fw.upload.horizon_refused);
    } else {
        ImGui::TextUnformatted("Frame streaming work unavailable (no Ladder advancement).");
    }
    if (fw.captured && !fw.complete)
        ImGui::TextUnformatted("Incomplete snapshot: tier tile counts may be partial.");
    const auto budget_display = ProjectFarWorldBudgetDisplay(fw);
    for (std::size_t ti = 0; ti < budget_display.size(); ++ti) {
        const auto& tier_display = budget_display[ti];
        if (!tier_display.diagnostic) {
            if (!fw.captured) {
                ImGui::Text("V%zu residency, pool sample and streaming work unavailable "
                            "(snapshot unavailable).",
                            ti + 1);
            } else {
                ImGui::Text("V%zu residency, pool sample and streaming work unavailable", ti + 1);
            }
            continue;
        }
        const auto& t = *tier_display.diagnostic;
        const auto& v = t.resident;
        ImGui::Text("V%zu wanted %zu pending %zu building %zu ready %zu pairs %zu/%zu "
                    "covering %zu drawn %zu/%zu",
                    ti + 1,
                    v.wanted,
                    v.pending,
                    v.building,
                    v.ready,
                    v.uploaded_pairs,
                    v.empty_pairs,
                    v.covering,
                    t.draws,
                    t.indices);
        ImGui::Text("  water dry/wet %zu/%zu retained/submitted indices %llu/%llu",
                    v.water_known_dry_tiles,
                    v.water_wet_tiles,
                    static_cast<unsigned long long>(v.retained_water_indices),
                    static_cast<unsigned long long>(v.submitted_water_indices));
        ImGui::Text("  reject %zu budget latch %zu; range/budget/stale totals %llu/%llu/%llu",
                    v.request_rejected,
                    v.budget_evicted,
                    static_cast<unsigned long long>(t.evicted_range),
                    static_cast<unsigned long long>(t.evicted_budget),
                    static_cast<unsigned long long>(t.stale_rebuilds));
        ImGui::Text("  sampled CPU/GPU logical stores %llu/%llu; retained ready CPU/GPU %llu/%llu",
                    static_cast<unsigned long long>(v.memory.bytes_cpu),
                    static_cast<unsigned long long>(v.memory.bytes_gpu),
                    static_cast<unsigned long long>(v.ready_cpu_bytes),
                    static_cast<unsigned long long>(v.retained_gpu_bytes));
        ImGui::Text(
            "  pool limit %llu; sampled total/peak bytes %llu/%llu; admission refusals %llu",
            static_cast<unsigned long long>(v.memory.limit),
            static_cast<unsigned long long>(v.memory.bytes_total),
            static_cast<unsigned long long>(v.memory.peak_total),
            static_cast<unsigned long long>(v.memory.admission_refusals));
        if (tier_display.work) {
            const auto& work = *tier_display.work;
            ImGui::Text(
                "  frame build attempts/dispatched/completed %zu/%zu/%zu; rejected/evicted %zu/%zu",
                work.build_attempts,
                work.dispatched,
                work.completed,
                work.rejected,
                work.evicted);
            ImGui::Text(
                "  frame upload attempts/successes %zu/%zu; debited/successful bytes %llu/%llu",
                work.upload_attempts,
                work.uploaded,
                static_cast<unsigned long long>(work.upload_bytes),
                static_cast<unsigned long long>(work.successful_upload_bytes));
        } else {
            ImGui::TextUnformatted("  Frame streaming work unavailable (no Ladder advancement).");
        }
    }
    ImGui::TextUnformatted(
        "Pool samples are asynchronous diagnostics, not atomic admission values.");
    if (gp.foliage_instance_count_known)
        ImGui::Text(
            "foliage: %5zu draws  %7zu instances", gp.foliage_draws, gp.foliage_instances_drawn);
    else
        ImGui::Text("foliage: %5zu draws  %7zu capacity (count unavailable)",
                    gp.foliage_draws,
                    gp.foliage_instance_capacity);
    ImGui::Text("particle: %5zu draws  %7zu instances", gp.particle_draws, gp.particles_drawn);
    ImGui::Text("shadow: %5zu draws", gp.shadow_draws);
    ImGui::Text("water: %5zu draws", gp.water_draws);
}

void DrawGpuProfilerContents(Luminumbra::Rendering::RenderPipeline& renderPipeline,
                             Luminumbra::Client::Rml_UIManager* uiManager) {
    luminumbra::core::InspectorRegistry registry;
    const auto& timing = renderPipeline.get_last_render_pass_stats().gpu_timing;
    DrawGpuProfilerContents(
        renderPipeline, uiManager, Debug::GpuInspector(registry).Observe(timing, timing.observed));
}

void SpawnDebugGlassPanes(ClientAppContext& app,
                          GameState currentState,
                          Luminumbra::world::GameSession* gameSession,
                          Luminumbra::Rendering::RenderPipeline& renderPipeline) {
    // --debug-glass-pane — stage three stained-glass
    // panes on the terrain near spawn (one-time). Render-only capture subject.
    if (app.overlay.debug_glass_panes && !app.overlay.glass_panes_spawned &&
        currentState == GameState::IN_GAME && gameSession) {
        if (auto* gws = gameSession->GetWorldSystem()) {
            app.overlay.glass_panes_spawned = true;
            std::vector<Luminumbra::Rendering::GlassPaneItem> panes;
            const glm::vec3 pane_tints[3] = {
                {0.95f, 0.25f, 0.25f}, {0.25f, 0.85f, 0.35f}, {0.30f, 0.45f, 0.95f}};
            for (int pi = 0; pi < 3; ++pi) {
                const float px = 12.0f + 5.0f * static_cast<float>(pi);
                const float pz = 14.0f;
                const float py = gws->GetTerrainHeightAt(px, pz);
                Luminumbra::Rendering::GlassPaneItem pane;
                glm::mat4 pm(1.0f);
                pm = glm::translate(pm, glm::vec3(px, py, pz));
                // Lean the panes back ~50 deg so the near-noon sun projects a
                // real footprint (a vertical pane under an overhead sun casts
                // only a sliver - the first capture attempt's lesson).
                pm = glm::rotate(pm, glm::radians(-50.0f), glm::vec3(1.0f, 0.0f, 0.0f));
                pm = glm::scale(pm, glm::vec3(4.0f, 5.0f, 1.0f)); // 4 m wide, 5 m tall
                pane.model = pm;
                pane.tint = pane_tints[pi];
                pane.thickness = 1.0f;
                panes.push_back(pane);
            }
            renderPipeline.set_glass_panes(std::move(panes));
            LUMINUMBRA_CORE_INFO("Debug glass panes staged (3 stained-glass tints) near spawn");
        }
    }
}

void UpdateShaderTools(ClientAppContext& app,
                       GameState currentState,
                       Luminumbra::Rendering::RenderPipeline& renderPipeline) {
    // Render-thread requests and the opt-in watcher run independently of widget drawing.
    // Render-only end to end: shaders/uniforms never feed the sim or world_hash.
    if (currentState == GameState::IN_GAME && app.capture.timelapse_frames == 0) {
        // Reload requests are executed here, on the GL thread.
        if (app.overlay.request_shader_reload) {
            app.overlay.request_shader_reload = false;
            renderPipeline.reload_all_shaders();
        }
        // Walk (-3): opt-in once/sec mtime poll over the roster's source
        // files; a changed file triggers that shader's rollback-safe Reload.
        if (app.overlay.shader_auto_reload) {
            const double watch_now = glfwGetTime();
            if (watch_now - app.overlay.shader_watch_last_poll >= 1.0) {
                app.overlay.shader_watch_last_poll = watch_now;
                renderPipeline.enumerate_shaders(
                    [&](const char* sh_name, Luminumbra::Rendering::Shader* sh) {
                        if (!sh)
                            return;
                        bool changed = false;
                        for (const std::string& p : {sh->VertexPath(), sh->FragmentPath()}) {
                            if (p.empty())
                                continue;
                            std::error_code ec;
                            const auto t = std::filesystem::last_write_time(p, ec);
                            if (ec)
                                continue;
                            // Each program variant must observe shared source changes.
                            const std::string watch_key = std::string(sh_name) + "|" + p;
                            auto it = app.overlay.shader_watch_mtimes.find(watch_key);
                            if (it != app.overlay.shader_watch_mtimes.end() && it->second != t) {
                                changed = true;
                            }
                            app.overlay.shader_watch_mtimes[watch_key] = t;
                        }
                        if (changed) {
                            LUMINUMBRA_CORE_INFO("Shader source changed on disk -> reloading {}",
                                                 sh_name);
                            renderPipeline.reload_shader(sh_name, sh);
                        }
                    });
            }
        }
    }
}

void DrawShaderContents(ClientAppContext& app,
                        Luminumbra::Rendering::RenderPipeline& renderPipeline,
                        Debug::DeveloperConsole& console) {
    ImGui::TextWrapped("Live shader authoring: edit res/shaders/ in any editor, "
                       "reload hot-swaps rollback-safe. Uniform edits persist only for "
                       "uniforms a pass does not re-set per frame (u_dev_* convention).");
    if (ImGui::Button("Reload all"))
        console.Submit("shader reload all");
    ImGui::SameLine();
    bool watch = app.overlay.shader_auto_reload;
    if (ImGui::Checkbox("Auto-reload on file change", &watch))
        console.Submit(watch ? "shader watch true" : "shader watch false");
    ImGui::Separator();
    renderPipeline.enumerate_shaders([&](const char* sh_name, Luminumbra::Rendering::Shader* sh) {
        if (!sh)
            return;
        ImGui::PushID(sh_name);
        if (ImGui::CollapsingHeader(sh_name)) {
            const bool sh_ok = sh->IsValid();
            ImGui::TextColored(
                ImGui::GetStyleColorVec4(sh_ok ? ImGuiCol_PlotLines : ImGuiCol_PlotLinesHovered),
                sh_ok ? "valid" : "INVALID (prior program kept)");
            if (!sh->Diagnostic().empty()) {
                ImGui::TextWrapped("%s", sh->Diagnostic().c_str());
            }
            if (ImGui::Button("Reload"))
                console.Commands().Dispatch("shader reload", {std::string(sh_name)});
            for (const auto& uniform : Rendering::Rhi::inspect_uniforms(sh->handle())) {
                const char* name = uniform.name().c_str();
                ImGui::PushID(name);
                auto value = uniform.value();
                const bool edited = std::visit(
                    [&]<typename T>(T& v) {
                        if constexpr (std::same_as<T, float>)
                            return ImGui::DragFloat(name, &v, 0.01f);
                        else if constexpr (std::same_as<T, Vec2>)
                            return ImGui::DragFloat2(name, &v.x, 0.01f);
                        else if constexpr (std::same_as<T, Vec3>) {
                            return uniform.name().find("olor") != std::string::npos
                                       ? ImGui::ColorEdit3(name, &v.x, ImGuiColorEditFlags_Float)
                                       : ImGui::DragFloat3(name, &v.x, 0.01f);
                        } else if constexpr (std::same_as<T, Vec4>) {
                            return uniform.name().find("olor") != std::string::npos
                                       ? ImGui::ColorEdit4(name, &v.x, ImGuiColorEditFlags_Float)
                                       : ImGui::DragFloat4(name, &v.x, 0.01f);
                        } else if constexpr (std::same_as<T, int>)
                            return ImGui::DragInt(name, &v);
                        else
                            return ImGui::Checkbox(name, &v);
                    },
                    value);
                if (edited)
                    (void)uniform.edit(value);
                ImGui::PopID();
            }
        }
        ImGui::PopID();
    });
}

void DrawSettingsContents(ClientAppContext& app,
                          GLFWwindow* window,
                          Luminumbra::Rendering::Camera* camera,
                          Luminumbra::Client::IAudioManager* audioManager,
                          luminumbra::core::SystemConfig& systemConfig,
                          WindowState& windowState,
                          Debug::DeveloperConsole& console) {
    luminumbra::core::UserSettings& us = systemConfig.user();
    // Look and bus controls are shared with RmlUi through SettingsAccess.
    (void)camera;
    (void)audioManager;
    ImGui::Checkbox("VSync", &us.vsync);
    const char* cap_labels[] = {"Unlimited", "30", "60", "120", "144", "165", "240"};
    static_assert(std::size(cap_labels) == std::size(luminumbra::core::kFrameCaps));
    constexpr int cap_count = static_cast<int>(std::size(luminumbra::core::kFrameCaps));
    int selected_cap = 0;
    for (int i = 0; i < cap_count; ++i) {
        if (us.frame_cap == luminumbra::core::kFrameCaps[i])
            selected_cap = i;
    }
    if (ImGui::Combo("Frame cap", &selected_cap, cap_labels, cap_count))
        us.frame_cap = luminumbra::core::kFrameCaps[selected_cap];
    ImGui::Separator();
    {
        // Window mode — applied live via ApplyWindowMode (no-op on capture-pinned
        // runs).
        const char* modes[] = {"windowed", "borderless", "fullscreen"};
        int cur = 1; // default borderless
        for (int i = 0; i < 3; ++i)
            if (us.window_mode == modes[i])
                cur = i;
        if (ImGui::Combo("Window mode", &cur, modes, 3)) {
            us.window_mode = modes[cur];
            const WindowMode m = ParseWindowMode(us.window_mode, windowState.mode);
            ApplyWindowMode(window, windowState, m);
        }
    }
    {
        // Resolution — applied live in windowed mode (borderless/fullscreen use
        // the monitor's resolution); suppressed on capture-pinned gate runs.
        const char* resos[] = {
            "1280x720", "1920x1080", "2560x1440", "3440x1440", "3840x1600", "3840x2160"};
        int rcur = -1;
        for (int i = 0; i < 6; ++i)
            if (us.resolution == resos[i])
                rcur = i;
        if (ImGui::Combo("Resolution", &rcur, resos, 6) && rcur >= 0) {
            int width = 0;
            int height = 0;
            if (Core::ParseResolution(resos[rcur], width, height)) {
                us.resolution = resos[rcur];
                windowState.windowedWidth = width;
                windowState.windowedHeight = height;
                if (us.window_mode == "windowed" && !windowState.capture_pinned)
                    glfwSetWindowSize(window, width, height);
            }
        }
    }
    if (ImGui::CollapsingHeader("Controls (keyboard)")) {
        for (const auto& def : Luminumbra::Client::kInputActionDefs) {
            const int idx = static_cast<int>(def.action);
            const int kc = systemConfig.keybind(def.name, def.default_key);
            const auto label = KeyDisplayLabel(kc);
            char btn[48];
            if (app.hud.rebindCaptureAction == idx)
                std::snprintf(btn, sizeof(btn), "press a key...##%s", def.name);
            else
                std::snprintf(btn,
                              sizeof(btn),
                              "%s##%s",
                              label.empty() ? "not set" : label.c_str(),
                              def.name);
            ImGui::Text("%-12s", def.name);
            ImGui::SameLine(150);
            if (ImGui::Button(btn)) {
                app.hud.rebindCapturePad = false;
                app.hud.rebindCaptureAction = idx;
            }
        }
        ImGui::TextDisabled("click a binding, then press a key (Esc cancels)");
        if (ImGui::Button("Developer bindings and hotkey help"))
            console.SetOpen(true);
    }
    if (ImGui::Button("Save settings")) {
        const auto path = luminumbra::core::SystemConfig::DefaultUserOverlayPath().u8string();
        const bool ok = console.SavePreferences();
        LUMINUMBRA_CORE_INFO("Settings {} ({})",
                             ok ? "saved" : "save FAILED",
                             std::string(path.begin(), path.end()));
    }
    ImGui::TextDisabled("user.* — client-only, never hashed");
    bool perf = console.Widgets().Visible("perf.hud");
    if (ImGui::Checkbox("Performance HUD", &perf))
        console.Widgets().SetVisible("perf.hud", perf);
    if (ImGui::Button("Open developer console"))
        console.SetOpen(true);
    if (ImGui::CollapsingHeader("Resolved shortcuts")) {
        const auto help = console.HelpText();
        ImGui::TextUnformatted(help.c_str());
    }
}

} // namespace Luminumbra::Client::App
