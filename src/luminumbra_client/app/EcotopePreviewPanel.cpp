#include "app/EcotopePreviewPanel.h"

#include "luminumbra_common/core/FilesystemPath.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <imgui.h>
#include <nlohmann/json.hpp>

namespace Luminumbra::Client::App {
namespace {
using Rendering::StaticLightRig;
using World::EcotopePreview;
using World::PreviewCamera;
using World::PreviewLayer;

std::map<std::string, StaticLightRig> LoadRigs(const std::filesystem::path& root) {
    std::map<std::string, StaticLightRig> rigs;
    rigs.emplace("Studio", StaticLightRig{});
    std::string bytes;
    if (!World::ReadWorldgenFile(root / "tools/shaderball/rigs.json", bytes))
        return rigs;
    const auto document = nlohmann::json::parse(bytes);
    for (const auto& item : document.at("rigs")) {
        if (item.contains("pending"))
            continue;
        StaticLightRig light;
        item.at("sky_ambient").get_to(light.sky_ambient);
        item.at("sun_color").get_to(light.sun_color);
        item.at("sun_intensity").get_to(light.sun_intensity);
        item.at("sun_direction").get_to(light.sun_direction);
        item.at("moon_illumination").get_to(light.moon_illumination);
        item.at("exposure").get_to(light.exposure);
        if (item.contains("moon_radiance"))
            item.at("moon_radiance").get_to(light.moon_radiance);
        rigs.emplace(item.at("id").get<std::string>(), light);
    }
    return rigs;
}

ImU32 RuleColor(std::size_t index) {
    const auto hue = std::fmod(static_cast<float>(index) * 0.618034f + 0.45f, 1.0f);
    return ImColor::HSV(hue, 0.70f, 1.0f);
}

void Layers(EcotopePreview& model) {
    if (ImGui::SmallButton("Show all layers"))
        model.showAll();
    constexpr auto headings =
        std::to_array<const char*>({"Rule", "Pass", "Influence field", "Ecotope"});
    const auto& layers = model.layers();
    for (std::size_t i = 0; i < layers.size(); ++i) {
        const auto& layer = layers.at(i);
        if (i == 0 || layer.kind != layers.at(i - 1).kind)
            ImGui::SeparatorText(headings.at(static_cast<std::size_t>(layer.kind)));
        ImGui::PushID(static_cast<int>(i));
        if (ImGui::SmallButton("Solo"))
            model.isolate(i);
        ImGui::SameLine();
        bool enabled = layer.enabled;
        if (layer.kind == PreviewLayer::Kind::Rule)
            ImGui::PushStyleColor(
                ImGuiCol_Text, RuleColor(static_cast<std::size_t>(std::countr_zero(layer.rules))));
        if (ImGui::Checkbox(layer.name.c_str(), &enabled))
            model.enable(i, enabled);
        if (layer.kind == PreviewLayer::Kind::Rule)
            ImGui::PopStyleColor();
        ImGui::PopID();
    }
}

void Controls(EcotopePreview& model, PreviewCamera& camera) {
    ImU64 seed = model.seed();
    ImGui::DragScalar("Seed", ImGuiDataType_U64, &seed);
    if (ImGui::SmallButton("Previous seed"))
        --seed;
    ImGui::SameLine();
    if (ImGui::SmallButton("Next seed"))
        ++seed;
    model.scrub(seed);

    auto region = model.region();
    std::array origin{region.cellX, region.cellZ};
    if (ImGui::InputInt2("Cell XZ", origin.data())) {
        region.cellX = origin.front();
        region.cellZ = origin.back();
        model.setRegion(region);
    }
    if (ImGui::RadioButton("Top-down", !camera.walk))
        camera.walk = false;
    ImGui::SameLine();
    if (ImGui::RadioButton("Walk", camera.walk))
        camera.walk = true;
    if (camera.walk) {
        ImGui::SliderFloat("East", &camera.x, 0, 1, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SliderFloat("South", &camera.z, 0, 1, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SliderFloat(
            "Heading", &camera.yawDegrees, -180, 180, "%.0f deg", ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::SmallButton("Reset walk")) {
            camera = {};
            camera.walk = true;
        }
    }
}

// Keep rule colours invariant while comparing footprints under different rigs.
ImU32 Background(const StaticLightRig& rig, bool sky) {
    const auto channel = [&](std::size_t i) {
        const float light =
            rig.sky_ambient.at(i) + rig.moon_illumination * rig.moon_radiance.at(i) * 0.15f +
            rig.sun_color.at(i) * rig.sun_intensity * std::abs(rig.sun_direction.at(1));
        return std::clamp(light * rig.exposure * (sky ? 0.55f : 0.22f), 0.04f, 0.85f);
    };
    return ImGui::ColorConvertFloat4ToU32({channel(0), channel(1), channel(2), 1});
}

void Canvas(const EcotopePreview& model, PreviewCamera camera, const StaticLightRig& rig) {
    const auto start = ImGui::GetCursorScreenPos();
    const float width = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const float height = std::clamp(width * 0.75f, 180.0f, 500.0f);
    const ImVec2 end{start.x + width, start.y + height};
    const auto markers = model.project(camera, static_cast<double>(width) / height);
    ImGui::InvisibleButton("footprint", {width, height});
    const bool hovered = ImGui::IsItemHovered();
    const auto mouse = ImGui::GetMousePos();
    auto* draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(start, end, true);
    draw->AddRectFilled(start, end, Background(rig, false));
    if (camera.walk) {
        draw->AddRectFilled(start, {end.x, start.y + height / 2}, Background(rig, true));
    } else {
        const auto region = model.region();
        const float pitch = 0.96f * std::min(width / static_cast<float>(region.width),
                                             height / static_cast<float>(region.height));
        const float left = start.x + (width - pitch * static_cast<float>(region.width)) / 2;
        const float top = start.y + (height - pitch * static_cast<float>(region.height)) / 2;
        for (int i = 0; i <= region.width; ++i) {
            const float x = left + static_cast<float>(i) * pitch;
            draw->AddLine({x, top}, {x, start.y + end.y - top}, IM_COL32(255, 255, 255, 65));
        }
        for (int i = 0; i <= region.height; ++i) {
            const float y = top + static_cast<float>(i) * pitch;
            draw->AddLine({left, y}, {start.x + end.x - left, y}, IM_COL32(255, 255, 255, 65));
        }
    }
    const World::PreviewSite* selected = nullptr;
    for (const auto& marker : markers) {
        const auto& site = model.sites().at(marker.site);
        const float x = start.x + static_cast<float>(marker.x) * width;
        const float y = start.y + static_cast<float>(marker.y) * height;
        const float scale = static_cast<float>(marker.scale) * height;
        const float radius = camera.walk ? std::max(2.0f, scale * 0.18f) : 3.0f;
        const float head = camera.walk ? y - scale : y;
        const auto color = RuleColor(site.rule);
        if (camera.walk)
            draw->AddLine({x, y}, {x, head}, color, std::max(1.0f, radius * 0.4f));
        draw->AddCircleFilled({x, head}, radius, color, 8);
        if (hovered && std::hypot(mouse.x - x, mouse.y - head) < radius + 2)
            selected = &site;
    }
    draw->PopClipRect();
    if (selected) {
        const auto& site = selected->placement;
        const auto& rule = model.descriptions()[selected->rule];
        ImGui::SetTooltip("%s (%d, %d)\n%s/%zu %s\n%s",
                          site.part.c_str(),
                          site.x,
                          site.z,
                          rule.ecotope.c_str(),
                          rule.index,
                          rule.pool.c_str(),
                          selected->authority ? "Simulation" : "Cosmetic");
    }
    ImGui::Text("%zu in view / %zu placed   |   32 m cells", markers.size(), model.sites().size());
}
} // namespace

void EcotopePreviewPanel::Draw(const std::filesystem::path& root) {
    constexpr auto fixture = "test/fixtures/world_content/ecotope_preview.json";
    ImGui::InputTextWithHint("Scene", fixture, path.data(), path.size());
    if (ImGui::Button("Open scene")) {
        opening = true;
        nextPoll = 0;
    }
    const double now = ImGui::GetTime();
    if (now >= nextPoll) {
        nextPoll = now + 0.25;
        try {
            if (rigs.empty())
                rigs = LoadRigs(root);
            if (opening || !preview.has_value()) {
                preview = EcotopePreview::Open(
                    root / Filesystem::PathFromUtf8(path.front() ? path.data() : fixture));
                opening = false;
            } else {
                preview->reload();
            }
            message.clear();
        } catch (const std::exception& error) {
            message = error.what();
        }
    }
    if (!message.empty())
        ImGui::TextWrapped("%s", message.c_str());
    if (!preview.has_value())
        return;
    try {
        Controls(*preview, camera);
        if (ImGui::BeginCombo("Light rig", lighting.c_str())) {
            for (const auto& [name, rig] : rigs) {
                if (ImGui::Selectable(name.c_str(), name == lighting))
                    lighting = name;
            }
            ImGui::EndCombo();
        }
        Canvas(*preview, camera, rigs.at(lighting));
        Layers(*preview);
    } catch (const std::exception& error) {
        ImGui::TextWrapped("%s", error.what());
    }
}

} // namespace Luminumbra::Client::App
