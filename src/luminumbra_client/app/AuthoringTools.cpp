#include "app/AuthoringTools.h"
#include "core/SystemConfig.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/authoring/PrefabRuntime.h"
#include "rendering/Mesh.h"
#include "rendering/RenderPipeline.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <imgui.h>

namespace Luminumbra::Client::App {
namespace fs = std::filesystem;
namespace anim = luminumbra::animation;
using luminumbra::core::SystemConfig;

struct AuthoringTools::Assets {
    fs::path root;
    std::vector<fs::path> meshes, clips;
    std::unique_ptr<Rendering::MeshPayload> mesh;
    std::shared_ptr<const Authoring::PrefabAsset> prefab;
    std::string model, animation, model_error, animation_error;
    std::array<char, 512> project{};
    std::array<char, 128> generation{}, digest{};
    nlohmann::json materials;
    anim::Skeleton rig;
    anim::AnimationClip clip;
    float angle = 0, seconds = 0, speed = 1;
    bool playing = false, scanned = false;
    void Scan() {
        if (scanned)
            return;
        scanned = true;
        for (const auto& directory : {root / "data/models", root / "game-assets"}) {
            std::error_code ec;
            for (fs::recursive_directory_iterator it(directory, ec), end; !ec && it != end;
                 it.increment(ec)) {
                const auto& path = it->path();
                if (path.extension() == ".lmesh")
                    meshes.push_back(path);
                if (path.extension() == ".lanim")
                    clips.push_back(path);
            }
        }
        std::sort(meshes.begin(), meshes.end());
        std::sort(clips.begin(), clips.end());
    }
};

AuthoringTools::AuthoringTools(const fs::path& root, const SystemConfig& config)
    : assets(std::make_unique<Assets>()) {
    assets->root = root;
    using namespace luminumbra::core;
    // Consume the generated config registry. Never assign to the live systems snapshot.
    std::map<SysKey, std::string> paths;
    const auto flag = [&](SysKey id, const std::string& path) {
        paths[id] = path;
        systems.Add({path + "/enabled",
                     path.substr(1),
                     true,
                     0,
                     1,
                     1,
                     "",
                     "Stage this system for the next launch",
                     true},
                    config.enabled(id));
    };
#define SHELL_FLAG(ID, SECTION, GROUP, NAME, RESIDENCY) flag(SysKey::ID, "/" GROUP "/" NAME);
    LUMIN_CONFIG_KEY_TABLE(SHELL_FLAG)
#undef SHELL_FLAG
    const auto parameter = [&](SysParam id,
                               SysKey owner,
                               const char* name,
                               bool vector,
                               float scalar,
                               glm::vec3 base) {
        const auto prefix = paths.at(owner) + "/params/" + name;
        const auto current = config.param3(id, base);
        for (int i = 0; i < (vector ? 3 : 1); ++i) {
            const auto path = vector ? prefix + "/" + std::to_string(i) : prefix;
            const auto value = vector ? current[i] : config.param(id, scalar);
            systems.Add({path,
                         path.substr(1),
                         static_cast<double>(vector ? base[i] : scalar),
                         -1e9,
                         1e9,
                         0.01,
                         "",
                         "Export and review before use",
                         true},
                        static_cast<double>(value));
        }
    };
#define SHELL_PARAM(ID, OWNER, NAME, VECTOR, S, X, Y, Z)                                           \
    parameter(SysParam::ID, SysKey::OWNER, NAME, VECTOR, S, {X, Y, Z});
    LUMIN_CONFIG_PARAM_TABLE(SHELL_PARAM)
#undef SHELL_PARAM
    environment.Add({"sky.override", "Override solar time", false});
    environment.Add({"sky.time",
                     "Day phase",
                     0.25,
                     0,
                     1,
                     0.01,
                     "cycles",
                     "Enable solar override to preview the selected light"});
    environment.Add({"weather.mode",
                     "Weather",
                     std::string("Live"),
                     0,
                     1,
                     1,
                     "",
                     "Render-only preview",
                     false,
                     {"Live", "Clear", "Fog", "Rain", "Snow", "Storm"}});
    environment.Add({"weather.strength", "Intensity", 0.7, 0, 1, 0.05});
}
AuthoringTools::~AuthoringTools() = default;

DeveloperWidgetService AuthoringTools::Systems() {
    return {{},
            [this](Debug::DeveloperFrameAdapter&) {
                ImGui::TextWrapped("Staged only. Merge the exported changes with a systems "
                                   "configuration before restarting.");
                if (ImGui::Button("Export changed values"))
                    status = Debug::ExportDraft(SystemConfig::DefaultUserOverlayPath(),
                                                "systems-changes.json",
                                                systems.Changes());
                ImGui::TextWrapped("%s", status.c_str());
            },
            {},
            systems.fields,
            systems.Access()};
}
DeveloperWidgetService AuthoringTools::Environment(Debug::AvailabilityFn available) {
    return {std::move(available),
            [](Debug::DeveloperFrameAdapter&) {
                ImGui::TextWrapped("Local render preview while this panel is open. Photo mode and "
                                   "capture pins take priority.");
            },
            {},
            environment.fields,
            environment.Access()};
}
void AuthoringTools::Restore(Rendering::RenderPipeline& pipeline) {
    weather.Restore(pipeline);
    if (time)
        pipeline.set_time_of_day(*time);
    time.reset();
}
void AuthoringTools::Preview(Rendering::RenderPipeline& pipeline) {
    const auto& values = environment.values;
    if (std::get<bool>(values.at("sky.override"))) {
        time = pipeline.get_time_of_day();
        pipeline.set_time_of_day(static_cast<float>(std::get<double>(values.at("sky.time"))));
    }
    const auto& names = environment.fields[2].choices;
    const auto selected =
        std::find(names.begin(), names.end(), std::get<std::string>(values.at("weather.mode")));
    const auto mode = CyclePhotoWeather({}, static_cast<int>(selected - names.begin()));
    if (mode.weather_active)
        weather.Apply(pipeline,
                      mode.weather,
                      mode.weather_index == 1
                          ? 0.0f
                          : static_cast<float>(std::get<double>(values.at("weather.strength"))));
}

// Draw a bounded orthographic wire preview using the existing CPU mesh snapshot.
// The installed static renderer requires exclusive GLFW ownership in a separate host.
namespace {
template<class Position, class Index>
void Wireframe(std::size_t count, Position position, Index index, float angle) {
    if (count < 3)
        return;
    const auto project = [&](std::size_t i) {
        const auto v = position(index(i));
        return glm::vec2{v.x * std::cos(angle) + v.z * std::sin(angle), -v.y};
    };
    const auto stride = 3 * std::max<std::size_t>(1, (count + 8999) / 9000);
    glm::vec2 low = project(0), high = low;
    for (std::size_t i = 0; i + 2 < count; i += stride)
        for (std::size_t j = 0; j < 3; ++j) {
            const auto point = project(i + j);
            low = glm::min(low, point);
            high = glm::max(high, point);
        }
    const float width = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const float scale = std::min(width / std::max(0.001f, high.x - low.x),
                                 210.0f / std::max(0.001f, high.y - low.y)) *
                        0.94f;
    const auto origin = ImGui::GetCursorScreenPos();
    const auto pixel = [&](std::size_t i) {
        const auto point = (project(i) - (low + high) * 0.5f) * scale;
        return ImVec2(origin.x + width * 0.5f + point.x, origin.y + 105.0f + point.y);
    };
    for (std::size_t i = 0; i + 2 < count; i += stride)
        ImGui::GetWindowDrawList()->AddTriangle(
            pixel(i), pixel(i + 1), pixel(i + 2), IM_COL32(196, 172, 115, 110));
    ImGui::Dummy({width, 210});
}
} // namespace
void AuthoringTools::Models() {
    auto& a = *assets;
    a.Scan();
    if (a.meshes.empty())
        ImGui::TextDisabled("No compiled meshes under models or game-assets");
    else if (ImGui::BeginCombo("Mesh", a.model.c_str())) {
        for (const auto& file : a.meshes) {
            const auto label = file.lexically_relative(a.root).generic_string();
            if (ImGui::Selectable(label.c_str())) {
                a.model = label;
                a.mesh = Rendering::MeshLoader::Read(file.string(), true);
                if (!a.mesh)
                    a.mesh = Rendering::MeshLoader::ReadSkinned(file.string());
                a.model_error = a.mesh ? "" : "Cannot decode this mesh";
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SliderAngle("Orbit", &a.angle);
    if (a.mesh) {
        const auto& mesh = *a.mesh;
        const auto vertices = mesh.vertices.size() + mesh.skinnedVertices.size();
        ImGui::Text("%zu vertices / %zu triangles / %u joints",
                    vertices,
                    mesh.indices.size() / 3,
                    mesh.jointCount);
        Wireframe(
            mesh.indices.size(),
            [&](std::size_t i) {
                if (i >= vertices)
                    return glm::vec3{};
                return mesh.vertices.empty() ? mesh.skinnedVertices[i].pos : mesh.vertices[i].pos;
            },
            [&](std::size_t i) { return mesh.indices[i]; },
            a.angle);
    }
    ImGui::SeparatorText("Compiled prefab");
    ImGui::InputText("Project root", a.project.data(), a.project.size());
    ImGui::InputText("Generation", a.generation.data(), a.generation.size());
    ImGui::InputText("Manifest SHA-256", a.digest.data(), a.digest.size());
    if (ImGui::Button("Inspect pinned generation")) {
        try {
            a.prefab = Authoring::PrefabAsset::Load(
                a.project.data(), a.generation.data(), a.digest.data());
            a.model_error.clear();
        } catch (const std::exception& e) {
            a.prefab.reset();
            a.model_error = e.what();
        }
    }
    ImGui::TextWrapped("%s", a.model_error.c_str());
    if (a.prefab)
        for (const auto& node : a.prefab->nodes()) {
            ImGui::PushID(node.id.c_str());
            if (ImGui::TreeNode(node.label.c_str())) {
                ImGui::Text("Parent %s", node.parent_id.c_str());
                for (const auto& draw : node.draws) {
                    const auto& mesh = *draw.mesh;
                    ImGui::Text(
                        "%s / %u triangles", draw.material_id.c_str(), mesh.index_count / 3);
                    Wireframe(
                        mesh.index_count,
                        [&](std::size_t i) {
                            float xyz[3];
                            std::memcpy(xyz, mesh.bytes.data() + 28 + 32 * i, sizeof(xyz));
                            return glm::vec3(node.world_matrix *
                                             glm::dvec4(xyz[0], xyz[1], xyz[2], 1));
                        },
                        [&](std::size_t i) {
                            std::uint32_t value = 0;
                            std::memcpy(&value,
                                        mesh.bytes.data() + 28 + 32ull * mesh.vertex_count + 4 * i,
                                        4);
                            return value;
                        },
                        a.angle);
                    for (const auto& [slot, texture] : draw.material->textures)
                        ImGui::BulletText("%s %u x %u (%u mips)",
                                          slot.c_str(),
                                          texture->width,
                                          texture->height,
                                          static_cast<unsigned>(texture->mip_levels));
                }
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
}

void AuthoringTools::Animations() {
    auto& a = *assets;
    a.Scan();
    if (a.clips.empty())
        ImGui::TextDisabled("No compiled animation clips installed");
    else if (ImGui::BeginCombo("Clip", a.animation.c_str())) {
        for (const auto& file : a.clips) {
            const auto name = file.lexically_relative(a.root).generic_string();
            if (!ImGui::Selectable(name.c_str()))
                continue;
            a.animation = name;
            a.seconds = 0;
            a.animation_error.clear();
            a.clip = {};
            a.rig = {};
            anim::AnimClipAsset source;
            if (!anim::LoadAnimClipAsset(file.string(), source)) {
                a.animation_error = "Cannot decode animation";
                continue;
            }
            a.clip = anim::BuildClip(source);
            anim::SkinnedMeshAsset rig;
            auto mesh = file.stem();
            mesh.replace_extension(".lmesh");
            if (anim::LoadSkinnedMeshAsset((file.parent_path() / mesh).string(), rig))
                a.rig = anim::BuildSkeleton(rig);
            else
                a.animation_error = "Skeleton unavailable. Install the matching skinned mesh.";
        }
        ImGui::EndCombo();
    }
    ImGui::TextWrapped("%s", a.animation_error.c_str());
    if (a.clip.duration <= 0)
        return;
    if (ImGui::Button(a.playing ? "Pause" : "Play"))
        a.playing = !a.playing;
    if (a.playing)
        a.seconds = std::fmod(a.seconds + ImGui::GetIO().DeltaTime * a.speed, a.clip.duration);
    ImGui::SliderFloat("Time", &a.seconds, 0, a.clip.duration, "%.3f s");
    ImGui::SliderFloat("Speed", &a.speed, 0.05f, 4.0f, "%.2fx");
    ImGui::Text("%zu tracks / %zu joints", a.clip.tracks.size(), a.rig.joints.size());
    const auto pose = anim::SamplePose(a.rig, a.clip, a.seconds);
    for (std::size_t i = 0; i < pose.joints.size(); ++i) {
        const auto& joint = a.rig.joints[i];
        const auto& local = pose.joints[i];
        ImGui::BulletText("%zu [%08x] parent %d", i, joint.nameHash, joint.parentIndex);
        ImGui::Text(
            "T %.3f %.3f %.3f", local.translation[0], local.translation[1], local.translation[2]);
        ImGui::Text("Q %.3f %.3f %.3f %.3f",
                    local.rotation[0],
                    local.rotation[1],
                    local.rotation[2],
                    local.rotation[3]);
    }
    if (a.rig.joints.empty())
        for (const auto& track : a.clip.tracks)
            ImGui::BulletText(
                "%08x / key %zu of %zu",
                track.jointNameHash,
                static_cast<std::size_t>(
                    std::upper_bound(track.times.begin(), track.times.end(), a.seconds) -
                    track.times.begin()),
                track.times.size());
}

void AuthoringTools::Materials() {
    auto& a = *assets;
    if (a.materials.is_null() || ImGui::Button("Refresh materials")) {
        std::ifstream input(a.root / "data/common/materials.json");
        const auto data = nlohmann::json::parse(input, nullptr, false);
        a.materials = data.contains("materials") ? data["materials"] : nlohmann::json::array();
    }
    if (a.materials.empty())
        ImGui::TextDisabled("Material registry missing or invalid");
    for (const auto& material : a.materials) {
        if (!material.is_object())
            continue;
        const auto name = material.value("name", "Unnamed");
        if (!ImGui::TreeNode(name.c_str()))
            continue;
        for (const auto& [key, value] : material.items()) {
            ImGui::TextWrapped("%s  %s", key.c_str(), value.dump().c_str());
            if (key.ends_with("_map") && value.is_string()) {
                std::error_code ec;
                const auto size = fs::file_size(a.root / value.get<std::string>(), ec);
                if (ec)
                    ImGui::TextDisabled("Texture unavailable");
                else
                    ImGui::TextDisabled("%ju bytes", size);
            }
        }
        ImGui::TreePop();
    }
}
} // namespace Luminumbra::Client::App
