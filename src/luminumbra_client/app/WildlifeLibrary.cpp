#include "app/WildlifeLibrary.h"
#include "luminumbra_common/core/FilesystemPath.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <utility>

#include <glm/gtc/type_ptr.hpp>
#include <nlohmann/json.hpp>

namespace Luminumbra::Client {
namespace {
namespace anim = luminumbra::animation;
using Json = nlohmann::json;

constexpr const char* kSchema = "luminumbra.creature.presentation.v1";

// Collects problems with the place they were found.
class Reader {
public:
    explicit Reader(std::vector<std::string>& errors)
        : m_errors(errors) {}

    void Fail(const std::string& where, const std::string& what) {
        m_errors.push_back(std::string(kWildlifeTablePath) + ": " + where + ": " + what);
    }

    bool Object(const Json& value,
                const std::string& where,
                std::initializer_list<std::string_view> allowed) {
        if (!value.is_object()) {
            Fail(where, "must be an object");
            return false;
        }
        for (const auto& [key, unused] : value.items())
            if (std::ranges::find(allowed, key) == allowed.end())
                Fail(where, "unknown field '" + key + "'");
        return true;
    }

    std::string Path(const Json& row, const std::string& where, const char* key) {
        const auto found = row.find(key);
        if (found == row.end() || !found->is_string() || found->get<std::string>().empty()) {
            Fail(where, std::string("missing file path '") + key + "'");
            return {};
        }
        auto path = found->get<std::string>();
        if (!path.starts_with("data/") || path.find("..") != std::string::npos ||
            path.find('\\') != std::string::npos)
            Fail(where, std::string("'") + key + "' must be a path below data/");
        return path;
    }

    // A file name inside the species' own folder: no directories, no dot-dot.
    std::string Name(const Json& row, const std::string& where, const char* key) {
        const auto found = row.find(key);
        const bool text = found != row.end() && found->is_string();
        std::string name = text ? found->get<std::string>() : std::string();
        const auto plain = [](unsigned char c) {
            return std::isalnum(c) || c == '_' || c == '.' || c == '-';
        };
        if (name.empty() || name.size() > 64 || name.front() == '.' ||
            !std::ranges::all_of(name, plain))
            Fail(where,
                 std::string("'") + key +
                     "' must be a file name of up to 64 letters, digits, '_', '.' and '-'");
        return name;
    }

    Vec3 Vector(const Json& row, const std::string& where, const char* key, float low, float high) {
        const auto found = row.find(key);
        Vec3 result(1.0f);
        bool valid = found != row.end() && found->is_array() && found->size() == 3;
        for (int i = 0; valid && i < 3; ++i) {
            const auto& number = (*found)[static_cast<std::size_t>(i)];
            valid = number.is_number();
            if (valid)
                result[i] = number.get<float>();
            valid = valid && result[i] >= low && result[i] <= high;
        }
        if (!valid)
            Fail(where,
                 std::string("'") + key + "' must be three numbers from " + std::to_string(low) +
                     " to " + std::to_string(high));
        return result;
    }

private:
    std::vector<std::string>& m_errors;
};

WildlifeModel ReadModel(Reader& read, const std::string& id, const Json& row) {
    const std::string where = "model '" + id + "'";
    if (!read.Object(
            row, where, {"mesh", "idle_clip", "walk_clip", "albedo", "normal", "orm", "gait"}))
        return {};
    return {id,
            read.Path(row, where, "mesh"),
            read.Path(row, where, "idle_clip"),
            read.Path(row, where, "walk_clip"),
            read.Path(row, where, "albedo"),
            read.Path(row, where, "normal"),
            row.contains("orm") ? read.Path(row, where, "orm") : std::string(),
            read.Path(row, where, "gait"),
            false,
            {}};
}

WildlifeOwn ReadOwn(Reader& read, const std::string& where, const Json& row) {
    WildlifeOwn own;
    if (!read.Object(row,
                     where,
                     {"mesh",
                      "idle_clip",
                      "walk_clip",
                      "albedo",
                      "normal",
                      "orm",
                      "gait",
                      "clips",
                      "scale",
                      "tint",
                      "gait_speed"}))
        return own;
    own.mesh = read.Name(row, where, "mesh");
    own.idle_clip = read.Name(row, where, "idle_clip");
    own.walk_clip = read.Name(row, where, "walk_clip");
    own.albedo = read.Name(row, where, "albedo");
    own.normal = read.Name(row, where, "normal");
    if (row.contains("orm"))
        own.orm = read.Name(row, where, "orm");
    own.gait = read.Name(row, where, "gait");
    if (row.contains("scale"))
        own.scale = read.Vector(row, where, "scale", 0.05f, 10.0f);
    if (row.contains("tint"))
        own.tint = read.Vector(row, where, "tint", 0.0f, 1.0f);
    const auto speed = row.find("gait_speed");
    if (speed != row.end()) {
        if (!speed->is_number() || !(speed->get<float>() >= 0.01f))
            read.Fail(where, "'gait_speed' must be at least 0.01");
        else
            own.gait_speed = speed->get<float>();
    }
    const auto clips = row.find("clips");
    if (clips == row.end())
        return own;
    if (!clips->is_object()) {
        read.Fail(where, "'clips' must be an object");
        return own;
    }
    for (const auto& name : kFlightClipNames) {
        const auto clip = clips->find(std::string(name));
        if (clip != clips->end())
            own.clips.emplace_back(name,
                                   read.Name(*clips, where + " clips", std::string(name).c_str()));
    }
    for (const auto& [key, unused] : clips->items())
        if (std::ranges::find(kFlightClipNames, key) == kFlightClipNames.end())
            read.Fail(where, "'clips' has unknown clip '" + key + "'");
    return own;
}

WildlifeSpecies ReadSpecies(Reader& read,
                            const std::string& id,
                            const Json& row,
                            const std::vector<WildlifeModel>& models) {
    const std::string where = "species '" + id + "'";
    WildlifeSpecies species;
    species.id = id;
    if (!read.Object(row, where, {"model", "scale", "tint", "gait_speed", "coat", "joints", "own"}))
        return species;
    if (row.contains("own"))
        species.own = ReadOwn(read, where + " own", row["own"]);
    const auto name = row.find("model");
    const auto model = name != row.end() && name->is_string()
                           ? std::ranges::find(models, name->get<std::string>(), &WildlifeModel::id)
                           : models.end();
    if (model == models.end())
        read.Fail(where, "'model' must name an entry of 'models'");
    else
        species.model = static_cast<std::size_t>(model - models.begin());
    species.scale = read.Vector(row, where, "scale", 0.05f, 10.0f);
    species.tint = read.Vector(row, where, "tint", 0.0f, 1.0f);
    const auto speed = row.find("gait_speed");
    if (speed == row.end() || !speed->is_number() || !(speed->get<float>() >= 0.01f))
        read.Fail(where, "'gait_speed' must be at least 0.01");
    else
        species.gait_speed = speed->get<float>();
    const auto coat = row.find("coat");
    const auto named = coat != row.end() && coat->is_string()
                           ? Rendering::SurfaceStateModel::CoatNamed(coat->get<std::string>())
                           : std::nullopt;
    if (named)
        species.coat = *named;
    else
        read.Fail(where, "'coat' must be fur, feathers or none");
    const auto joints = row.find("joints");
    if (joints == row.end())
        return species;
    if (!joints->is_object()) {
        read.Fail(where, "'joints' must be an object");
        return species;
    }
    for (const auto& [joint, value] : joints->items()) {
        const std::string at = where + " joint '" + joint + "'";
        if (!read.Object(value, at, {"scale", "offset"}))
            continue;
        JointProportion part{joint};
        if (value.contains("scale"))
            part.scale = read.Vector(value, at, "scale", 0.05f, 10.0f);
        if (value.contains("offset"))
            part.offset = read.Vector(value, at, "offset", -10.0f, 10.0f);
        species.joints.push_back(std::move(part));
    }
    return species;
}

struct Bounds {
    Vec3 low{std::numeric_limits<float>::max()};
    Vec3 high{std::numeric_limits<float>::lowest()};
};

Bounds PoseBounds(const anim::SkinnedMeshAsset& mesh,
                  const anim::Skeleton& skeleton,
                  const anim::Pose& pose) {
    std::vector<float> palette;
    anim::ComputeJointPalette(skeleton, pose, palette);
    Bounds bounds;
    for (const auto& vertex : mesh.vertices) {
        glm::vec4 point(0.0f);
        for (int i = 0; i < 4; ++i) {
            const auto joint = static_cast<std::size_t>(vertex.joints[i]) * 16;
            if (vertex.weights[i] && joint + 16 <= palette.size())
                point += glm::make_mat4(&palette[joint]) *
                         glm::vec4(glm::make_vec3(vertex.pos), 1.0f) *
                         (static_cast<float>(vertex.weights[i]) / 255.0f);
        }
        bounds.low = glm::min(bounds.low, Vec3(point));
        bounds.high = glm::max(bounds.high, Vec3(point));
    }
    return bounds;
}

// Fills the proportions and the bounds. Names each joint the rig does not have.
void Shape(const WildlifeSpecies& row,
           const anim::SkinnedMeshAsset& mesh,
           WildlifeLook& look,
           std::vector<std::string>& errors) {
    const auto& skeleton = look.rig->skeleton;
    auto pose = anim::MakeBindPose(skeleton);
    Bounds bounds = PoseBounds(mesh, skeleton, pose);
    if (!row.joints.empty()) {
        look.proportions.resize(skeleton.joints.size());
        for (const auto& part : row.joints) {
            const auto joint = std::ranges::find(
                skeleton.joints, anim::HashJointName(part.joint), &anim::SkeletonJoint::nameHash);
            if (joint == skeleton.joints.end()) {
                errors.push_back(std::string(kWildlifeTablePath) + ": species '" + row.id +
                                 "': " + look.mesh + " has no joint '" + part.joint + "'");
                continue;
            }
            auto& target =
                look.proportions[static_cast<std::size_t>(joint - skeleton.joints.begin())];
            for (int i = 0; i < 3; ++i) {
                target.scale[i] = part.scale[i];
                target.translation[i] = part.offset[i];
            }
        }
        // Longer or shorter legs must not lift the feet or bury them.
        const float ground = bounds.low.y;
        auto shaped = pose;
        ApplyProportions(look, shaped);
        const float lift = ground - PoseBounds(mesh, skeleton, shaped).low.y;
        for (std::size_t i = 0; i < skeleton.joints.size(); ++i)
            if (skeleton.joints[i].parentIndex < 0)
                look.proportions[i].translation[1] += lift;
        ApplyProportions(look, pose);
        bounds = PoseBounds(mesh, skeleton, pose);
    }
    look.centre_height = 0.5f * (bounds.low.y + bounds.high.y);
    look.half_width = std::max(-bounds.low.x, bounds.high.x);
}

Json ReadJson(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return Json::parse(input, nullptr, false);
}

// Fills the feet from the model's gait file. The asset gate checks the measurements in
// it; this reads only what sounds need.
void ReadFeet(const Json& gait,
              const std::string& file,
              const std::string& species,
              WildlifeLook& look,
              std::vector<std::string>& errors) {
    const auto fail = [&](const std::string& what) {
        errors.push_back(file + ": species '" + species + "': " + what);
    };
    const auto field = [](const Json& value, const char* key) {
        const auto found = value.is_object() ? value.find(key) : value.end();
        return value.is_object() && found != value.end() ? *found : Json();
    };
    const Json row = field(field(gait, "species"), species.c_str());
    if (!row.is_object())
        return fail("has no gait");
    if (field(row, "profile") == Json("flight")) {
        look.flies = true;
        return;
    }
    const Json feet = field(row, "feet");
    if (!feet.is_object() || feet.empty())
        return fail("'feet' must name the joints that touch the ground");

    const auto& skeleton = look.rig->skeleton;
    auto pose = anim::MakeBindPose(skeleton);
    ApplyProportions(look, pose);
    std::vector<float> palette;
    anim::ComputeJointPalette(skeleton, pose, palette);
    for (const auto& [name, value] : feet.items()) {
        const auto joint = std::ranges::find(
            skeleton.joints, anim::HashJointName(name), &anim::SkeletonJoint::nameHash);
        if (joint == skeleton.joints.end()) {
            fail("the model has no joint '" + name + "'");
            continue;
        }
        WildlifeFoot foot;
        const Json own = field(value, "sound");
        const Json sound = own.is_null() ? field(row, "contact_sound") : own;
        if (sound.is_string())
            foot.sound = sound.get<std::string>();
        const Json events = field(value, "events");
        for (const auto& event : events)
            if (event.is_number() && event.get<float>() >= 0.0f && event.get<float>() < 1.0f)
                foot.events.push_back(event.get<float>());
        if (foot.sound.empty() || !events.is_array() || events.empty() ||
            foot.events.size() != events.size()) {
            fail("foot '" + name + "' needs a sound and 'events' from 0 up to 1");
            continue;
        }
        const auto index = static_cast<std::size_t>(joint - skeleton.joints.begin()) * 16;
        const auto place = glm::make_mat4(&palette[index]) *
                           glm::inverse(glm::make_mat4(joint->inverseBind)) *
                           glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
        foot.rest = Vec3(place.x, 0.0f, place.z) * look.scale;
        look.feet.push_back(std::move(foot));
    }
}
} // namespace

void ApplyProportions(const WildlifeLook& look, anim::Pose& pose) {
    const std::size_t count = std::min(look.proportions.size(), pose.joints.size());
    for (std::size_t i = 0; i < count; ++i)
        for (int axis = 0; axis < 3; ++axis) {
            pose.joints[i].scale[axis] *= look.proportions[i].scale[axis];
            pose.joints[i].translation[axis] += look.proportions[i].translation[axis];
        }
}

bool ParseWildlifeTable(std::string_view text,
                        WildlifeTable& table,
                        std::vector<std::string>& errors) {
    table = {};
    const std::size_t before = errors.size();
    Reader read(errors);
    const auto document = Json::parse(text, nullptr, false);
    if (document.is_discarded()) {
        read.Fail("file", "is not valid JSON");
        return false;
    }
    if (!read.Object(document, "file", {"schema", "models", "species"}))
        return false;
    if (document.value("schema", Json()) != Json(kSchema))
        read.Fail("file", std::string("'schema' must be ") + kSchema);
    const auto section = [&](const char* key) -> const Json& {
        static const Json none = Json::object();
        const auto found = document.find(key);
        if (found != document.end() && found->is_object() && !found->empty())
            return *found;
        read.Fail("file", std::string("'") + key + "' must be an object with entries");
        return none;
    };
    for (const auto& [id, row] : section("models").items())
        table.models.push_back(ReadModel(read, id, row));
    for (const auto& [id, row] : section("species").items())
        table.species.push_back(ReadSpecies(read, id, row, table.models));
    if (errors.size() == before)
        return true;
    table = {};
    return false;
}

bool ReadWildlifeTable(const std::filesystem::path& root,
                       WildlifeTable& table,
                       std::vector<std::string>& errors) {
    std::ifstream input(root / kWildlifeTablePath, std::ios::binary);
    if (!input) {
        errors.push_back("cannot open " + (root / kWildlifeTablePath).string());
        return false;
    }
    const std::string text{std::istreambuf_iterator<char>(input), {}};
    if (!ParseWildlifeTable(text, table, errors))
        return false;
    InstallOwnModels(root, table, errors);
    return true;
}

void InstallOwnModels(const std::filesystem::path& root,
                      WildlifeTable& table,
                      std::vector<std::string>& errors) {
    namespace fs = std::filesystem;
    for (auto& species : table.species) {
        if (!species.own)
            continue;
        const auto& own = *species.own;
        const std::string folder = std::string(kInstalledCreaturesDirectory) + "/" + species.id;
        const auto there = [&](const std::string& file) {
            std::error_code ignored;
            return fs::is_regular_file(root / folder / file, ignored);
        };
        const std::string required[] = {
            own.mesh, own.idle_clip, own.walk_clip, own.albedo, own.normal, own.gait};
        if (!std::ranges::all_of(required, there))
            continue; // not installed here: the shared model stays
        WildlifeModel model;
        model.id = species.id;
        model.installed = true;
        const auto path = [&](const std::string& file) {
            return folder + "/" + file;
        };
        model.mesh = path(own.mesh);
        model.idle_clip = path(own.idle_clip);
        model.walk_clip = path(own.walk_clip);
        model.albedo = path(own.albedo);
        model.normal = path(own.normal);
        if (!own.orm.empty())
            model.orm = path(own.orm); // The renderer reports a missing one.
        model.gait = path(own.gait);
        for (const auto& [name, file] : own.clips) {
            if (there(file))
                model.clips.emplace_back(name, path(file));
            else
                errors.push_back(std::string(kWildlifeTablePath) + ": species '" + species.id +
                                 "': the installed clip '" + name + "' is missing; leaving it out");
        }
        species.own_model = table.models.size();
        table.models.push_back(std::move(model));
    }
}

Rendering::SurfaceStateModel::CreatureCoat WildlifeCoat(const std::filesystem::path& root,
                                                        std::string_view species) {
    WildlifeTable table;
    std::vector<std::string> errors;
    if (!ReadWildlifeTable(root, table, errors))
        return {};
    const auto row = std::ranges::find(table.species, species, &WildlifeSpecies::id);
    return row == table.species.end() ? Rendering::SurfaceStateModel::CreatureCoat{} : row->coat;
}

bool WildlifeLibrary::Load(const std::filesystem::path& root,
                           std::span<const WildlifeKind> kinds,
                           std::vector<std::string>& errors) {
    *this = WildlifeLibrary{};
    WildlifeTable table;
    if (!ReadWildlifeTable(root, table, errors))
        return false;

    WildlifeLibrary loaded;
    std::vector<anim::SkinnedMeshAsset> meshes(table.models.size());
    std::vector<std::shared_ptr<GaitRig>> rigs(table.models.size());
    std::vector<Json> gaits;
    // Try every file, so one report names everything that is missing. An installed model that
    // cannot be used only costs its species that model.
    bool usable = true;
    std::vector<bool> ok(table.models.size(), false);
    for (std::size_t i = 0; i < table.models.size(); ++i) {
        const auto& model = table.models[i];
        anim::AnimClipAsset idle;
        anim::AnimClipAsset walk;
        bool good = true;
        const auto check = [&](bool found, const std::string& file) {
            if (!found)
                errors.push_back("cannot load " + Filesystem::GenericUtf8PathString(
                                                      root / Filesystem::PathFromUtf8(file)));
            good = good && found;
        };
        check(anim::LoadSkinnedMeshAsset(root / Filesystem::PathFromUtf8(model.mesh), meshes[i]),
              model.mesh);
        if (good) {
            const auto& mesh = meshes[i];
            const auto role = mesh.role < anim::kSkinRoles.size() ? anim::kSkinRoles[mesh.role]
                                                                  : std::string_view{"creature"};
            check(mesh.indices.size() <= 3 * anim::SkinTriangleCap(role) &&
                      mesh.joints.size() <= anim::kSkinBoneCaps.front(),
                  model.mesh);
        }
        check(anim::LoadAnimClipAsset(root / Filesystem::PathFromUtf8(model.idle_clip), idle),
              model.idle_clip);
        check(anim::LoadAnimClipAsset(root / Filesystem::PathFromUtf8(model.walk_clip), walk),
              model.walk_clip);
        if (good) {
            rigs[i] = std::make_shared<GaitRig>(GaitRig{
                anim::BuildSkeleton(meshes[i]), anim::BuildClip(idle), anim::BuildClip(walk), {}});
            for (const auto& [name, file] : model.clips) {
                anim::AnimClipAsset asset;
                if (!anim::LoadAnimClipAsset(root / Filesystem::PathFromUtf8(file), asset)) {
                    errors.push_back(
                        "cannot load " +
                        Filesystem::GenericUtf8PathString(root / Filesystem::PathFromUtf8(file)) +
                        "; leaving it out");
                    continue;
                }
                auto& flight = rigs[i]->flight;
                auto clip = anim::BuildClip(asset);
                (name == "fold"       ? flight.fold
                 : name == "unfold"   ? flight.unfold
                 : name == "take_off" ? flight.take_off
                 : name == "fly"      ? flight.fly
                 : name == "glide"    ? flight.glide
                                      : flight.land) = std::move(clip);
            }
        }
        ok[i] = good;
        usable = usable && (good || model.installed);
    }
    if (!usable)
        return false;
    for (const auto& model : table.models)
        gaits.push_back(ReadJson(root / model.gait));

    for (const auto& kind : kinds) {
        auto row = std::ranges::find(table.species, kind.name, &WildlifeSpecies::id);
        WildlifeSpecies plain;
        if (row == table.species.end()) {
            errors.push_back(std::string(kWildlifeTablePath) + ": species '" + kind.name +
                             "' has no entry; drawing it as '" + table.models.front().id + "'");
            plain.id = kind.name;
            plain.tint = kind.base_color;
        }
        // Its own model, when installed and usable, comes with its own build.
        WildlifeSpecies source = row == table.species.end() ? plain : *row;
        const bool own =
            source.own && source.own_model < table.models.size() && ok[source.own_model];
        if (own) {
            source.model = source.own_model;
            source.scale = source.own->scale;
            source.tint = source.own->tint;
            if (source.own->gait_speed > 0.0f)
                source.gait_speed = source.own->gait_speed;
            source.joints.clear();
        }
        WildlifeLook look;
        look.rig = rigs[source.model];
        look.mesh = table.models[source.model].mesh;
        look.texture_set = static_cast<std::int32_t>(source.model);
        look.own_model = own;
        look.scale = source.scale;
        look.tint = source.tint;
        look.gait_speed = source.gait_speed;
        look.coat = source.coat;
        Shape(source, meshes[source.model], look, errors);
        ReadFeet(gaits[source.model], table.models[source.model].gait, kind.name, look, errors);
        look.can_fly = kind.can_fly;
        look.max_bank = kind.max_bank;
        look.max_pitch = kind.max_pitch;
        look.growth = kind.growth;
        loaded.m_looks.emplace(kind.species_id,
                               std::make_shared<const WildlifeLook>(std::move(look)));
    }
    *this = std::move(loaded);
    return !empty();
}

const WildlifeLook* WildlifeLibrary::Find(std::uint16_t species_id) const {
    const auto found = m_looks.find(species_id);
    return found == m_looks.end() ? nullptr : found->second.get();
}

std::shared_ptr<const WildlifeLook> WildlifeLibrary::Share(std::uint16_t species_id) const {
    const auto found = m_looks.find(species_id);
    return found == m_looks.end() ? nullptr : found->second;
}

} // namespace Luminumbra::Client
