#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>

#include "app/DebugOverlays.h"

#include "app/HudDocumentSignatures.h"
#include "audio/IAudioManager.h"
#include "core/Log.h"
#include "core/RuntimeScenarioConfig.h"
#include "core/StrictNumeric.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/components/PlantComponents.h"
#include "luminumbra_common/core/FramePacing.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/game/CodexView.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "player/PlayerController.h"
#include "rendering/Camera.h"
#include "rendering/ExposureModel.h"
#include "rendering/FarWorldBudgetDisplay.h"
#include "rendering/PixelIo.h"
#include "rendering/RenderPipeline.h"
#include "rendering/Shader.h"
#include "ui/PhotographicArt.h"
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

//  map the sun's elevation (radians, >0 above horizon) to a photographic
// scene luminance [0,1] for photo scoring. Night (sun below horizon) is dark (~0.06);
// low/golden-hour sun lands near the ideal (~0.5-0.7); midday is bright but not blown
// (~0.85). CLIENT render-derived feedback ONLY — never sim / world_hash — so libm
// (std::sin/std::pow) is fine here (unlike the pure photo headers, which stay libm-free).
inline float SceneLuminanceFromSunElevation(float sun_elev_rad) {
    const float e = std::sin(sun_elev_rad); // [-1,1], fraction of the way above horizon
    if (e <= 0.0f) {
        // Twilight → night: a small floor that dims toward midnight (e == -1).
        return luminumbra::game::Clamp01(0.06f + 0.10f * (1.0f + e));
    }
    return luminumbra::game::Clamp01(0.15f + 0.70f * std::pow(e, 0.3f));
}

// feature: gather the in-frustum creature subjects for a photo-mode
// CAPTURE. STRICTLY a read-only observer — it takes a CONST registry + CONST camera,
// projects each creature's world position into NDC via the camera's view*proj, and
// derives a deterministic species/luminance proxy (: no luminance component to
// read, so a constant scene-luminance + the predator-role species proxy; no new sim
// component). It mutates NOTHING, so it cannot perturb world_hash (the sim-isolation
// gate test pins this on the pure path).
std::vector<luminumbra::game::PhotoSubjectView>
GatherPhotoSubjects(const entt::registry& reg,
                    const Luminumbra::Rendering::Camera& camera,
                    int width,
                    int height,
                    float scene_luminance = 0.6f) {
    std::vector<luminumbra::game::PhotoSubjectView> views;
    if (width <= 0 || height <= 0)
        return views;

    const glm::mat4 proj = glm::perspective(glm::radians(camera.Zoom),
                                            static_cast<float>(width) / static_cast<float>(height),
                                            camera.GetNearPlane(),
                                            camera.GetFarPlane());
    const glm::mat4 view_proj = proj * camera.GetViewMatrix();

    auto cr_view = reg.view<const Luminumbra::Components::CreatureComponent,
                            const Luminumbra::Components::TransformComponent>();
    for (const entt::entity e : cr_view) {
        const auto& tf = cr_view.get<const Luminumbra::Components::TransformComponent>(e);
        const auto& cr = cr_view.get<const Luminumbra::Components::CreatureComponent>(e);

        const glm::vec3 world(tf.position.x, tf.position.y, tf.position.z);
        const glm::vec4 clip = view_proj * glm::vec4(world, 1.0f);

        luminumbra::game::PhotoSubjectView pv;
        pv.in_frustum = (clip.w > 0.0f);
        if (pv.in_frustum) {
            const glm::vec3 ndc = glm::vec3(clip) / clip.w;
            pv.in_frustum = (ndc.x >= -1.0f && ndc.x <= 1.0f && ndc.y >= -1.0f && ndc.y <= 1.0f);
            pv.ndc_x = ndc.x;
            pv.ndc_y = ndc.y;
        }
        const glm::vec3 cam_to = world - camera.Position;
        const float dist = glm::length(cam_to);
        pv.distance_m = dist > 0.01f ? dist : 0.01f;
        pv.size_m = 1.0f; // ~creature footprint
        // Apparent footprint falls off with distance (a far subject fills less frame).
        pv.size = luminumbra::game::Clamp01(pv.size_m / (pv.distance_m * 0.5f + 1.0f));
        //  scene luminance is now driven by the sun (time-of-day), passed in
        // from the render pipeline's sun elevation, so golden hour rewards and night
        // punishes. No per-creature luminance component exists, so all subjects share the
        // scene's light this frame (a far better proxy than the old hardcoded 0.6).
        pv.light = scene_luminance;
        // Real per-creature species identity (set at spawn from the archetype) keys the
        // codex; fall back to the predator/prey role proxy only for unspecified (0)
        // creatures so the codex can fill with actual species rather than two buckets.
        pv.species_id =
            cr.species_id != 0 ? static_cast<int>(cr.species_id) : (cr.is_predator ? 1 : 2);
        //  carry the subject's current behaviour so the principal subject's
        // action reaches the capture's ObservationMetadata (behaviour objectives).
        pv.subject_action = cr.last_action;
        views.push_back(pv);
    }
    return views;
}

// Codex toggle/populate, the HUD<->viewfinder swap, the objective tracker,
// and the farming HUD (verbatim; the outer interactive-play guard lives in
// UpdatePhotoModeAndHud).
void UpdateCodexObjectivesFarmHud(ClientAppContext& app,
                                  const PlayerHudCommands& commands,
                                  Luminumbra::Rendering::Camera* camera,
                                  Luminumbra::Client::Rml_UIManager* uiManager,
                                  Luminumbra::Client::IAudioManager* audioManager,
                                  Luminumbra::world::GameSession* gameSession) {
    if (uiManager) {
        InvalidateHudSignaturesOnDocumentChange(app.hud.hudDocumentGeneration,
                                                uiManager->document_generation(),
                                                app.hud.objHudSig,
                                                app.hud.farmHudSig,
                                                app.hud.codexSig);
    }

    // Codex browse overlay (client-only). Its toggle takes precedence
    // over the HUD/viewfinder swap below and cannot open while the
    // viewfinder is active. Closing it resyncs the hud-swap state.
    if (commands.codex && !app.hud.photoMode.active) {
        app.hud.codexOpen = !app.hud.codexOpen;
        if (audioManager)
            audioManager->PlayOneShot2D(app.hud.codexOpen ? "ui_codex_open" : "ui_codex_close");
        if (uiManager) {
            uiManager->RequestLoadDocument(app.hud.codexOpen ? "codex.rml" : "hud.rml");
            app.hud.photoModeUiShown = false;
            app.hud.codexSig.clear(); // force a repopulate on next open
        }
    }

    //  swap the in-game overlay between the HUD and the photo-mode viewfinder
    // when photo mode toggles (the capture loop + lens nudges below already
    // exist).
    if (!app.hud.codexOpen && uiManager) {
        if (app.hud.photoMode.active && !app.hud.photoModeUiShown) {
            uiManager->RequestLoadDocument("photo_mode.rml");
            app.hud.photoModeUiShown = true;
        } else if (!app.hud.photoMode.active && app.hud.photoModeUiShown) {
            uiManager->RequestLoadDocument("hud.rml");
            app.hud.photoModeUiShown = false;
        }
    }

    // While the codex is open, populate it from the live codex+registry
    // (throttled by app.hud.codexSig: only rebuild rows when discovery state
    // changes). Skips the HUD objective update below.
    if (app.hud.codexOpen && uiManager && uiManager->GetContext()) {
        if (auto* doc = uiManager->GetContext()->GetDocument("codex")) {
            const luminumbra::game::CodexView cv =
                luminumbra::game::BuildCodexView(app.hud.creatureSpecies, app.hud.photoCodex);
            const int pct = static_cast<int>(cv.completeness * 100.0f + 0.5f);
            if (!HudSignatureMatches(
                    app.hud.codexSig, cv.discovered_count, "/", cv.total_species, "|", pct)) {
                app.hud.codexSig = std::to_string(cv.discovered_count) + "/" +
                                   std::to_string(cv.total_species) + "|" + std::to_string(pct);
                if (auto* h = doc->GetElementById("codex_completion")) {
                    h->SetInnerRML(std::to_string(cv.discovered_count) + " / " +
                                   std::to_string(cv.total_species) + " discovered \xC2\xB7 " +
                                   std::to_string(pct) + "%");
                }
                if (auto* list = doc->GetElementById("codex_list")) {
                    std::string rows_rml;
                    for (const auto& r : cv.rows) {
                        const auto stars = UiTexture::PhotoRating(r.stars);
                        const std::string cls =
                            r.discovered ? "codex-row codex-found" : "codex-row codex-locked";
                        const std::string name = r.discovered ? r.display_name : "? ? ?";
                        rows_rml += "<div class=\"" + cls +
                                    "\">"
                                    "<span class=\"codex-name\">" +
                                    name +
                                    "</span>"
                                    "<span class=\"codex-stars\">" +
                                    stars +
                                    "</span>"
                                    "</div>";
                    }
                    list->SetInnerRML(rows_rml);
                }
            }
        }
    }

    //  lazily build the starter objective chain keyed on the
    // default world's first creature, then surface the current goal +
    // progress on the HUD. Throttled by app.hud.objHudSig so the DOM is only
    // written when the current objective or its progress changes.
    if (!app.hud.objectivesInit) {
        app.hud.objectives = luminumbra::game::DefaultObjectives(
            static_cast<int>(Luminumbra::Components::CreatureSpeciesId16("grovestrider")));
        app.hud.objectivesInit = true;
    }
    if (!app.hud.codexOpen && !app.hud.photoMode.active && uiManager && uiManager->GetContext()) {
        if (uiManager->GetContext()->GetDocument("hud")) {
            const luminumbra::game::Objective* cur =
                app.hud.objectives.next_incomplete(app.hud.photoCodex);
            const std::uint32_t done = app.hud.objectives.completed_count(app.hud.photoCodex);
            // Everything maps to sound: a newly-completed goal rings the
            // success chime once (edge-triggered on the completed count).
            static std::uint32_t s_objDoneLast = 0;
            if (done > s_objDoneLast && audioManager)
                audioManager->PlayOneShot2D("objective_complete",
                                            Luminumbra::Client::BusId::Events);
            s_objDoneLast = done;
            std::string_view title = "All goals complete";
            float progress = 1.0f;
            if (cur) {
                title = cur->title;
                progress = luminumbra::game::EvaluateObjective(*cur, app.hud.photoCodex).progress;
            }
            const int pct = static_cast<int>(progress * 100.0f + 0.5f);
            // Onboarding hint shows until the first capture lands a species.
            const bool show_tutorial = app.hud.photoCodex.species_count() == 0;
            if (!HudSignatureMatches(app.hud.objHudSig,
                                     done,
                                     "/",
                                     app.hud.objectives.size(),
                                     "|",
                                     title,
                                     "|",
                                     pct,
                                     "|",
                                     show_tutorial ? "t1" : "t0")) {
                app.hud.objHudSig = std::to_string(done) + "/" +
                                    std::to_string(app.hud.objectives.size()) + "|" +
                                    std::string(title) + "|" + std::to_string(pct) + "|" +
                                    (show_tutorial ? "t1" : "t0");
                if (auto* e = uiManager->HostedElement("obj_title"))
                    e->SetInnerRML(std::string(title));
                if (auto* e = uiManager->HostedElement("obj_progress"))
                    e->SetInnerRML(std::to_string(pct) + "%");
                if (auto* e = uiManager->HostedElement("obj_count"))
                    e->SetInnerRML(std::to_string(done) + " / " +
                                   std::to_string(app.hud.objectives.size()) + " goals");
                if (auto* e = uiManager->HostedElement("tutorial_hint"))
                    e->SetClass("hidden", !show_tutorial);
            }
        }
    }
    //  farming HUD — seed/harvest inventory + the crop the
    // player is facing (stage + quality + a harvest hint). Shown once the
    // player is near a crop or has farmed, so it never clutters a non-farming
    // session. Signature-gated like the objective tracker; render-only (reads
    // sim state).
    if (!app.hud.codexOpen && !app.hud.photoMode.active && uiManager && uiManager->GetContext() &&
        gameSession && camera) {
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
            const bool farmed = app.hud.farming.seeds != 5 || app.hud.farming.harvests > 0;
            const bool show = (crop != entt::null) || farmed || app.hud.farmSelectedSpecies != 0;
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
                if (app.hud.farmSpecies.loaded()) {
                    for (const auto& t : app.hud.farmSpecies.all()) {
                        if (luminumbra::foliage::SpeciesId16(t.id) == g.species_id) {
                            crop_species = t.id;
                            break;
                        }
                    }
                }
            }
            // Selected planting species (V cycles it) shown so the player knows
            // what F plants. Species storage remains stable throughout this update.
            std::string_view selName = "wheat";
            if (app.hud.farmSpecies.loaded() && !app.hud.farmSpecies.all().empty())
                selName = app.hud.farmSpecies
                              .all()[static_cast<std::size_t>(app.hud.farmSelectedSpecies) %
                                     app.hud.farmSpecies.all().size()]
                              .id;
            std::string_view crop_signature = app.hud.farmHudSig;
            const bool inventory_matches = ConsumeHudSignatureParts(crop_signature,
                                                                    show ? "1" : "0",
                                                                    selName,
                                                                    " - ",
                                                                    app.hud.farming.seeds,
                                                                    " seeds - ",
                                                                    app.hud.farming.harvests,
                                                                    " harvested|");
            const bool crop_matches = has_crop
                                          ? HudSignatureMatches(crop_signature,
                                                                crop_species,
                                                                " - ",
                                                                kStage[crop_stage],
                                                                " - quality ",
                                                                crop_quality,
                                                                crop_ready ? " - ready (J)" : "")
                                          : HudSignatureMatches(crop_signature, "no crop in reach");
            if (!inventory_matches || !crop_matches) {
                const std::string inv = std::string(selName) + " - " +
                                        std::to_string(app.hud.farming.seeds) + " seeds - " +
                                        std::to_string(app.hud.farming.harvests) + " harvested";
                std::string cropText = "no crop in reach";
                if (has_crop) {
                    cropText = std::string(crop_species) + " - " + kStage[crop_stage] +
                               " - quality " + std::to_string(crop_quality);
                    if (crop_ready) {
                        cropText += " - ready (J)";
                    }
                }
                app.hud.farmHudSig = (show ? "1" : "0") + inv + "|" + cropText;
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

// Photo-mode lens/exposure nudges, viewfinder readouts and shutter capture.
void UpdatePhotoCapture(ClientAppContext& app,
                        GLFWwindow* window,
                        const std::string& root_path_str,
                        const PlayerHudCommands& commands,
                        Luminumbra::Rendering::Camera* camera,
                        Luminumbra::Client::Rml_UIManager* uiManager,
                        Luminumbra::Client::IAudioManager* audioManager,
                        Luminumbra::world::GameSession* gameSession,
                        Luminumbra::Rendering::RenderPipeline& renderPipeline) {
    if (app.hud.photoMode.active) {
        // Apply lens nudges (aperture stops + focus metres), clamped
        // to sane photographic ranges.
        app.hud.photoMode.lens.aperture_f += commands.aperture;
        if (app.hud.photoMode.lens.aperture_f < 1.0f)
            app.hud.photoMode.lens.aperture_f = 1.0f;
        if (app.hud.photoMode.lens.aperture_f > 32.0f)
            app.hud.photoMode.lens.aperture_f = 32.0f;
        app.hud.photoMode.lens.focus_distance_m += commands.focus;
        if (app.hud.photoMode.lens.focus_distance_m < 0.2f)
            app.hud.photoMode.lens.focus_distance_m = 0.2f;
        if (app.hud.photoMode.lens.focus_distance_m > 200.0f)
            app.hud.photoMode.lens.focus_distance_m = 200.0f;

        //  manual exposure — shutter speed + ISO nudges
        // applied multiplicatively in stops. + shutter stop = FASTER
        // (less light, shorter time); + ISO stop = higher sensitivity.
        const float shutter_stops = commands.shutter_speed;
        if (shutter_stops != 0.0f) {
            app.hud.photoMode.lens.shutter_s *= std::pow(2.0f, -shutter_stops);
            if (app.hud.photoMode.lens.shutter_s < 1.0f / 4000.0f)
                app.hud.photoMode.lens.shutter_s = 1.0f / 4000.0f;
            if (app.hud.photoMode.lens.shutter_s > 30.0f)
                app.hud.photoMode.lens.shutter_s = 30.0f;
        }
        const float iso_stops = commands.iso;
        if (iso_stops != 0.0f) {
            app.hud.photoMode.lens.iso *= std::pow(2.0f, iso_stops);
            if (app.hud.photoMode.lens.iso < 50.0f)
                app.hud.photoMode.lens.iso = 50.0f;
            if (app.hud.photoMode.lens.iso > 25600.0f)
                app.hud.photoMode.lens.iso = 25600.0f;
        }

        //  rendering ( /  ): the lens now drives
        // the RENDER exposure. Map the (just-nudged) lens EV to an exposure
        // multiplier and push it; it OVERRIDES the analytic TOD exposure curve
        // so stopping down darkens and opening up brightens the frame —
        // the photographer exposes for the light. Render-only; never
        // world_hash.
        app.hud.photoExposure.Apply(
            renderPipeline,
            Luminumbra::Rendering::ManualExposureMultiplier(app.hud.photoMode.lens));

        //  live-bind the viewfinder readouts to the current lens.
        if (uiManager && uiManager->GetContext()) {
            if (auto* doc = uiManager->GetContext()->GetDocument("photo_mode")) {
                char rbuf[24];
                if (auto* e = doc->GetElementById("ro_aperture")) {
                    std::snprintf(rbuf, sizeof(rbuf), "f/%.1f", app.hud.photoMode.lens.aperture_f);
                    e->SetInnerRML(rbuf);
                }
                if (auto* e = doc->GetElementById("ro_focus")) {
                    std::snprintf(
                        rbuf, sizeof(rbuf), "%.1fm", app.hud.photoMode.lens.focus_distance_m);
                    e->SetInnerRML(rbuf);
                }
                //  shutter + ISO + a live EV meter so the
                // player sees whether they are exposing for the light.
                if (auto* e = doc->GetElementById("ro_shutter")) {
                    const float ss = app.hud.photoMode.lens.shutter_s;
                    if (ss >= 1.0f)
                        std::snprintf(rbuf, sizeof(rbuf), "%.1fs", ss);
                    else
                        std::snprintf(
                            rbuf, sizeof(rbuf), "1/%d", static_cast<int>(1.0f / ss + 0.5f));
                    e->SetInnerRML(rbuf);
                }
                if (auto* e = doc->GetElementById("ro_iso")) {
                    std::snprintf(rbuf,
                                  sizeof(rbuf),
                                  "ISO %d",
                                  static_cast<int>(app.hud.photoMode.lens.iso + 0.5f));
                    e->SetInnerRML(rbuf);
                }
                if (auto* e = doc->GetElementById("ro_ev")) {
                    const float live_lum =
                        SceneLuminanceFromSunElevation(renderPipeline.get_sun_elevation_rad());
                    const float lens_ev = luminumbra::game::ExposureValue(app.hud.photoMode.lens);
                    const float target_ev =
                        6.0f + live_lum * 9.0f;          // kSceneEvMin + lum*kSceneEvSpan
                    const float d = lens_ev - target_ev; // + = under (dark), - = over (blown)
                    const char* tag = (d > 0.5f) ? " dark" : (d < -0.5f) ? " bright" : " ok";
                    std::snprintf(rbuf, sizeof(rbuf), "%+.1f EV%s", d, tag);
                    e->SetInnerRML(rbuf);
                }
                // time-of-day phase (golden-hour cue for the photographer)
                // + the active weather preset.
                if (auto* e = doc->GetElementById("ro_tod")) {
                    const float elev = renderPipeline.get_sun_elevation_rad();
                    const char* ph = (elev > 0.6f)     ? "midday"
                                     : (elev > 0.12f)  ? "day"
                                     : (elev > -0.08f) ? "golden"
                                                       : "night";
                    e->SetInnerRML(ph);
                }
                if (auto* e = doc->GetElementById("ro_weather")) {
                    static const char* kWN[6] = {"live", "clear", "fog", "rain", "snow", "storm"};
                    e->SetInnerRML(kWN[app.hud.photoEnvironment.weather_index]);
                }
            }
        }

        if (commands.shutter) {
            // The core action gets its sound: a soft camera shutter on every
            // capture.
            if (audioManager)
                audioManager->PlayOneShot2D("camera_shutter");
            int cap_w = 0, cap_h = 0;
            glfwGetFramebufferSize(window, &cap_w, &cap_h);
            //  scene luminance follows the sun so the
            // player must expose for the light (golden hour rewards,
            // night punishes). Render-derived; never feeds world_hash.
            const float scene_lum =
                SceneLuminanceFromSunElevation(renderPipeline.get_sun_elevation_rad());
            // Build the shot from the live frame (CONST registry read).
            const std::vector<luminumbra::game::PhotoSubjectView> subjects =
                GatherPhotoSubjects(gameSession->GetRegistry(), *camera, cap_w, cap_h, scene_lum);
            //  stamp the capture's time-of-day; BuildShotInput
            // fills the principal subject's behaviour + scene luminance.
            luminumbra::game::ObservationMetadata obs;
            obs.time_of_day = renderPipeline.get_time_of_day();
            const luminumbra::game::ShotInput shot = luminumbra::game::BuildShotInput(
                subjects, app.hud.photoMode.lens, scene_lum, 0.5f, 1.0f, obs);
            // Was this species already in the codex BEFORE the capture? A
            // subject-bearing shot of a never-seen species is a DISCOVERY.
            const bool had_subject = !shot.composition.subjects.empty();
            const bool was_known =
                had_subject && app.hud.photoCodex.discovered(shot.main_species_id);
            const luminumbra::game::ShotVerdict verdict =
                luminumbra::game::CaptureShot(app.hud.photoCodex, shot);
            app.hud.photoMode.last_total = verdict.total;
            app.hud.photoMode.last_stars = verdict.stars;
            ++app.hud.photoMode.captures;

            const bool is_discovery = had_subject && !was_known;
            const std::string species_name =
                had_subject ? app.hud.creatureSpecies.DisplayName(
                                  static_cast<std::uint16_t>(shot.main_species_id))
                            : std::string("no subject");

            //  reveal the star-verdict panel on the overlay (filled to
            //  last_stars). name the subject + flag a first-time DISCOVERY so
            //  the codex
            // fill is felt at the moment of capture.
            if (uiManager && uiManager->GetContext()) {
                if (auto* doc = uiManager->GetContext()->GetDocument("photo_mode")) {
                    if (auto* panel = doc->GetElementById("verdict-panel"))
                        panel->SetClass("hidden", false);
                    if (auto* heading = doc->GetElementById("verdict_heading")) {
                        heading->SetInnerRML(had_subject ? species_name : "captured");
                    }
                    if (auto* note = doc->GetElementById("verdict_note")) {
                        if (is_discovery) {
                            note->SetInnerRML("New species discovered! · " +
                                              std::to_string(app.hud.photoCodex.species_count()) +
                                              " in codex");
                            note->SetClass("verdict-discovery", true);
                        } else if (had_subject) {
                            note->SetInnerRML("Codex updated \xC2\xB7 best shot kept");
                            note->SetClass("verdict-discovery", false);
                        } else {
                            note->SetInnerRML("no subject in frame");
                            note->SetClass("verdict-discovery", false);
                        }
                    }
                    if (auto* st = doc->GetElementById("verdict_stars")) {
                        st->SetInnerRML(UiTexture::PhotoRating(app.hud.photoMode.last_stars));
                    }
                }
            }

            // Everything maps to sound: a first-time codex fill rings the
            // discovery chime at the moment of capture (2D, UI-felt).
            if (is_discovery && audioManager)
                audioManager->PlayOneShot2D("discovery", Luminumbra::Client::BusId::Events);

            // Score and discovery are independent of whether persistence succeeds.
            std::vector<unsigned char> px;
            const bool readback_ok = ReadPhotoCapturePixels(cap_w, cap_h, px);
            luminumbra::game::PhotoSidecar side;
            side.verdict = verdict;
            side.species_id = shot.main_species_id;
            side.lens = app.hud.photoMode.lens;
            side.observation = shot.observation; // behaviour/time/light context
            // This render-thread cursor survives world/session counter resets.
            static Luminumbra::Rendering::PhotoCaptureAllocator photo_allocator;
            const int saved_id =
                readback_ok ? photo_allocator.Persist(root_path_str, cap_w, cap_h, px, side) : 0;
            if (saved_id > 0) {
                LUMINUMBRA_CORE_INFO("Photo captured: {} stars (total {}), saved photo-{}",
                                     verdict.stars,
                                     verdict.total,
                                     saved_id);
            } else {
                LUMINUMBRA_CORE_ERROR("Photo capture could not be saved");
            }
            if (uiManager && uiManager->GetContext()) {
                if (auto* doc = uiManager->GetContext()->GetDocument("photo_mode")) {
                    if (auto* note = doc->GetElementById("verdict_note")) {
                        if (saved_id <= 0) {
                            if (auto* heading = doc->GetElementById("verdict_heading"))
                                heading->SetInnerRML("Photo not saved");
                            note->SetInnerRML(
                                "Photo could not be saved. Check the output directory.");
                            note->SetClass("verdict-discovery", false);
                        }
                    }
                }
            }
        }
    }
}

} // namespace

bool PlayerOverlayInput::photo_mode_active() const {
    return m_commands ? m_commands->PhotoActive() : m_legacy && m_legacy->photo_mode_active();
}

PlayerHudCommands PlayerOverlayInput::TakeHud() const {
    if (m_commands)
        return m_commands->TakeHud();
    PlayerHudCommands commands;
    if (m_legacy) {
        commands.codex = m_legacy->consume_codex_toggle();
        if (photo_mode_active()) {
            commands.shutter = m_legacy->consume_shutter_request();
            commands.aperture = m_legacy->consume_aperture_nudge();
            commands.focus = m_legacy->consume_focus_nudge();
            commands.shutter_speed = m_legacy->consume_shutter_speed_nudge();
            commands.iso = m_legacy->consume_iso_nudge();
        }
    }
    return commands;
}

PhotoEnvironmentCommands PlayerOverlayInput::TakeEnvironment() const {
    if (m_commands)
        return m_commands->TakeEnvironment();
    if (m_legacy)
        return {m_legacy->consume_tod_nudge(), m_legacy->consume_weather_cycle()};
    return {};
}

void UpdatePhotoEnvironment(ClientAppContext& app,
                            PlayerOverlayInput input,
                            Luminumbra::Rendering::RenderPipeline& renderPipeline,
                            bool capture_pinned) {
    auto& photo = app.hud.photoEnvironment;
    const auto* playerController = input.get();
    const bool photo_active = playerController && playerController->photo_mode_active();
    app.hud.photoExposure.ReleaseIfInactive(renderPipeline, photo_active);
    if (!photo_active || capture_pinned) {
        photo = {};
    } else if (!app.hud.paused) {
        if (!photo.time_active) {
            photo.time_active = true;
            photo.time_of_day = renderPipeline.get_time_of_day();
        }
        const auto commands = playerController->TakeEnvironment();
        photo.time_of_day += commands.day;
        photo.time_of_day -= std::floor(photo.time_of_day);
        if (const int cycle = commands.weather; cycle != 0) {
            photo = CyclePhotoWeather(photo, cycle);
        }
    }
    const PhotoEnvironmentValues live{.time_of_day = renderPipeline.get_time_of_day(),
                                      .weather = renderPipeline.get_weather_type(),
                                      .intensity = renderPipeline.get_weather_intensity()};
    const auto selected = SelectPhotoEnvironment(live, photo, photo_active, capture_pinned);
    renderPipeline.set_time_of_day_hold(selected.time_active);
    if (selected.time_active) {
        renderPipeline.set_time_of_day(selected.time_of_day);
    }
    if (selected.weather_active) {
        app.hud.photoWeather.Apply(renderPipeline, selected.weather, selected.intensity);
    }
}

// --- feature: photo-mode capture loop ---
// Runs AFTER render_frame, on the RENDER side, against a CONST
// registry: it reads camera + creature state, scores via the landed
// PhotoSession scorers, and on shutter persists a PPM + verdict
// sidecar into photos/. It NEVER ticks the sim or mutates the
// registry, so determinism cannot regress (the sim-isolation gate
// test pins the pure path). The interactive-only guard keeps it out
// of the automated scenario/gate runs.
void UpdatePhotoModeAndHud(ClientAppContext& app,
                           GameState currentState,
                           GLFWwindow* window,
                           const std::string& root_path_str,
                           PlayerOverlayInput input,
                           Luminumbra::Rendering::Camera* camera,
                           Luminumbra::Client::Rml_UIManager* uiManager,
                           Luminumbra::Client::IAudioManager* audioManager,
                           Luminumbra::world::GameSession* gameSession,
                           Luminumbra::Rendering::RenderPipeline& renderPipeline,
                           const ScenarioHarness::RuntimeScenarioConfig& scenario_config) {
    const auto* playerController = input.get();
    if (playerController && currentState == GameState::IN_GAME && !scenario_config.active() &&
        !app.hud.paused) {
        app.hud.photoMode.active = playerController->photo_mode_active();
        const auto commands = playerController->TakeHud();
        UpdateCodexObjectivesFarmHud(app, commands, camera, uiManager, audioManager, gameSession);
        UpdatePhotoCapture(app,
                           window,
                           root_path_str,
                           commands,
                           camera,
                           uiManager,
                           audioManager,
                           gameSession,
                           renderPipeline);
    }
}

void ReleasePhotoModeAndHud(ClientAppContext& app,
                            Luminumbra::Rendering::RenderPipeline& renderPipeline) {
    app.hud.photoMode = {};
    app.hud.photoModeUiShown = false;
    // Run the inactive path to retire capture-local scrub state as well. Inactive
    // capture does not access the player, world, UI or capture destinations.
    UpdatePhotoCapture(app, nullptr, {}, {}, nullptr, nullptr, nullptr, nullptr, renderPipeline);
    // Transition cleanup must also work without a subsequent gameplay frame. Release
    // only photo-owned overrides: untouched or simulation-driven weather is retained.
    app.hud.photoEnvironment = {};
    app.hud.photoWeather.Restore(renderPipeline);
    app.hud.photoExposure.ReleaseIfInactive(renderPipeline, false);
    renderPipeline.set_time_of_day_hold(false);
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
                app.hud.farming.seeds,
                app.hud.farming.harvests,
                app.hud.farming.total_yield);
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
                             Luminumbra::Client::Rml_UIManager* uiManager) {
    const auto& gp = renderPipeline.get_last_render_pass_stats();
    const double total_ms = gp.shadow_gpu_ms + gp.gbuffer_gpu_ms + gp.ssao_gpu_ms +
                            gp.ssao_blur_gpu_ms + gp.lighting_gpu_ms + gp.water_gpu_ms +
                            gp.skybox_gpu_ms + gp.particle_gpu_ms + gp.foliage_gpu_ms +
                            gp.aerial_gpu_ms + gp.final_blit_gpu_ms;
    if (!gp.gpu_timers_supported) {
        ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_PlotLinesHovered),
                           "GPU timers unsupported on this context");
    }
    const auto& over = ImGui::GetStyleColorVec4(ImGuiCol_PlotLinesHovered);
    const auto& okc = ImGui::GetStyleColorVec4(ImGuiCol_PlotLines);
    ImGui::TextColored(total_ms > 3.333 ? over : okc,
                       "Selected GPU passes: %6.3f ms   (reference 3.333 ms @ 300fps)",
                       total_ms);
    const double ui_ms = uiManager ? uiManager->GetLastUiFrameMs() : 0.0;
    ImGui::Text("UI submit (CPU): %6.3f ms", ui_ms);
    ImGui::Separator();
    auto row = [&](const char* name, double ms) {
        ImGui::TextColored(ms > 1.0 ? over : okc, "  %-11s %7.3f ms", name, ms);
    };
    row("gbuffer", gp.gbuffer_gpu_ms);
    row("shadow", gp.shadow_gpu_ms);
    row("lighting", gp.lighting_gpu_ms);
    row("foliage", gp.foliage_gpu_ms);
    row("particle", gp.particle_gpu_ms);
    row("water", gp.water_gpu_ms);
    row("ssao", gp.ssao_gpu_ms + gp.ssao_blur_gpu_ms);
    row("aerial", gp.aerial_gpu_ms);
    row("skybox", gp.skybox_gpu_ms);
    row("final_blit", gp.final_blit_gpu_ms);
    ImGui::Separator();
    DrawModelDetail("Camera G-buffer", gp.model_detail.gbuffer);
    DrawModelDetail("Camera glass", gp.model_detail.glass);
    for (std::size_t i = 0; i < gp.model_detail.shadow_cascades.size(); ++i) {
        ImGui::Text("Cascade %zu", i);
        ImGui::SameLine();
        DrawModelDetail("shadow", gp.model_detail.shadow_cascades[i]);
    }
    ImGui::Separator();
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
            ImGui::Text("capture/admission work %llu/%llu height observations %llu",
                        static_cast<unsigned long long>(work.capture_work),
                        static_cast<unsigned long long>(work.admission_work),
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
            const GLuint prog = sh->Id();
            GLint uniform_count = 0;
            // A shader whose first build failed has no program; skip uniform inspection.
            if (prog != 0U) {
                glGetProgramiv(prog, GL_ACTIVE_UNIFORMS, &uniform_count);
            }
            for (GLint u = 0; u < uniform_count; ++u) {
                char uname[128];
                GLsizei ulen = 0;
                GLint usize = 0;
                GLenum utype = 0;
                glGetActiveUniform(
                    prog, static_cast<GLuint>(u), sizeof(uname), &ulen, &usize, &utype, uname);
                if (usize != 1)
                    continue; // arrays: not editable here
                const GLint loc = glGetUniformLocation(prog, uname);
                if (loc < 0)
                    continue;
                ImGui::PushID(u);
                const bool looks_color =
                    std::string_view(uname).find("olor") != std::string_view::npos;
                switch (utype) {
                    case GL_FLOAT: {
                        float v = 0.0f;
                        glGetUniformfv(prog, loc, &v);
                        if (ImGui::DragFloat(uname, &v, 0.01f))
                            glProgramUniform1f(prog, loc, v);
                        break;
                    }
                    case GL_FLOAT_VEC2: {
                        float v[2] = {};
                        glGetUniformfv(prog, loc, v);
                        if (ImGui::DragFloat2(uname, v, 0.01f))
                            glProgramUniform2fv(prog, loc, 1, v);
                        break;
                    }
                    case GL_FLOAT_VEC3: {
                        float v[3] = {};
                        glGetUniformfv(prog, loc, v);
                        const bool edited =
                            looks_color ? ImGui::ColorEdit3(uname, v, ImGuiColorEditFlags_Float)
                                        : ImGui::DragFloat3(uname, v, 0.01f);
                        if (edited)
                            glProgramUniform3fv(prog, loc, 1, v);
                        break;
                    }
                    case GL_FLOAT_VEC4: {
                        float v[4] = {};
                        glGetUniformfv(prog, loc, v);
                        const bool edited =
                            looks_color ? ImGui::ColorEdit4(uname, v, ImGuiColorEditFlags_Float)
                                        : ImGui::DragFloat4(uname, v, 0.01f);
                        if (edited)
                            glProgramUniform4fv(prog, loc, 1, v);
                        break;
                    }
                    case GL_INT: {
                        GLint v = 0;
                        glGetUniformiv(prog, loc, &v);
                        if (ImGui::DragInt(uname, &v))
                            glProgramUniform1i(prog, loc, v);
                        break;
                    }
                    case GL_BOOL: {
                        GLint v = 0;
                        glGetUniformiv(prog, loc, &v);
                        bool b = v != 0;
                        if (ImGui::Checkbox(uname, &b))
                            glProgramUniform1i(prog, loc, b ? 1 : 0);
                        break;
                    }
                    default:
                        break; // samplers/matrices: display-only, skip
                }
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
            const char* kn = glfwGetKeyName(kc, 0);
            char btn[48];
            if (app.hud.rebindCaptureAction == idx)
                std::snprintf(btn, sizeof(btn), "press a key...##%s", def.name);
            else if (kn)
                std::snprintf(btn, sizeof(btn), "%s##%s", kn, def.name);
            else
                std::snprintf(btn, sizeof(btn), "key %d##%s", kc, def.name);
            ImGui::Text("%-12s", def.name);
            ImGui::SameLine(150);
            if (ImGui::Button(btn))
                app.hud.rebindCaptureAction = idx;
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
