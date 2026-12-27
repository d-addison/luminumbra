#pragma once

// Which model each animal species is drawn with, read from kWildlifeTablePath.
// tools/release/validate_package.py reads the same table and refuses a package
// that lacks a file or a species, so a new model is only data.

#include "../../../include/luminumbra/core/Types.h"
#include "app/GaitRig.h"
#include "luminumbra_common/ai/LifeStage.h"
#include "rendering/kit/CreatureCoat.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Luminumbra::Client {

inline constexpr const char* kWildlifeTablePath = "data/common/creatures/presentation.json";
// A finished model of one species, installed on this machine and never committed:
// <root>/game-assets/creatures/<species>/. See docs/character-assets.md.
inline constexpr const char* kInstalledCreaturesDirectory = "game-assets/creatures";
// The clips an installed model may add for leaving the ground, by their name in `clips`.
inline constexpr std::array<std::string_view, 6> kFlightClipNames = {
    "fold", "unfold", "take_off", "fly", "glide", "land"};

// Paths are relative to the runtime root.
struct WildlifeModel {
    std::string id;
    std::string mesh;
    std::string idle_clip;
    std::string walk_clip;
    std::string albedo;
    std::string normal;
    std::string orm;  // occlusion, roughness and metal, optional
    std::string gait; // when the feet land in the walk clip, per species
    // A model installed for one species rather than shipped: its files may be missing or
    // unusable, which only costs that species its own model. `clips` are optional flight clips.
    bool installed = false;
    std::vector<std::pair<std::string, std::string>> clips; // name in kFlightClipNames, path
};

// What a species' own model brings, from the `own` entry of its row. The file names are inside
// kInstalledCreaturesDirectory/<species>/. The scale is the model's own and replaces the
// shared model's build, which would otherwise be reshaped by `joints`.
struct WildlifeOwn {
    std::string mesh;
    std::string idle_clip;
    std::string walk_clip;
    std::string albedo;
    std::string normal;
    std::string orm; // optional
    std::string gait;
    std::vector<std::pair<std::string, std::string>> clips; // name in kFlightClipNames, file
    Vec3 scale{1.0f};
    Vec3 tint{1.0f};
    float gait_speed = 0.0f; // 0 keeps the species' own gait_speed
};

// Reshapes one joint, and what hangs from it, on top of every clip.
struct JointProportion {
    std::string joint;
    Vec3 scale{1.0f};
    Vec3 offset{0.0f}; // metres in the parent joint's space
};

struct WildlifeSpecies {
    std::string id;
    std::size_t model = 0; // index into WildlifeTable::models
    Vec3 scale{1.0f};
    Vec3 tint{1.0f};         // linear RGB, multiplies the albedo texture
    float gait_speed = 1.0f; // ground speed in m/s at which the walk clip's feet do not slide
    Rendering::SurfaceStateModel::CreatureCoat coat; // "fur", "feathers" or "none"
    std::vector<JointProportion> joints;
    // Optional: a model of its own. Used when its files are installed; otherwise the species is
    // drawn with `model` above, built by scale, tint and joints.
    std::optional<WildlifeOwn> own;
    std::size_t own_model = static_cast<std::size_t>(-1); // index in models once installed
};

struct WildlifeTable {
    std::vector<WildlifeModel> models;
    std::vector<WildlifeSpecies> species;
};

// The coat `species` has in `root`'s table. Bare skin without a valid entry.
Rendering::SurfaceStateModel::CreatureCoat WildlifeCoat(const std::filesystem::path& root,
                                                        std::string_view species);

// False, with every problem named in `errors`, unless the whole table is valid.
bool ParseWildlifeTable(std::string_view text,
                        WildlifeTable& table,
                        std::vector<std::string>& errors);
// Reads the table and adds the models installed for its species (see InstallOwnModels).
bool ReadWildlifeTable(const std::filesystem::path& root,
                       WildlifeTable& table,
                       std::vector<std::string>& errors);

// For each species with an `own` entry whose files are all in
// <root>/kInstalledCreaturesDirectory/<species>/, appends that model to `table.models` and sets
// the species' `own_model`. A species whose files are not there, or are not safe to read, is left
// on its shared model; a clip that is missing is left out and named in `errors`. Leaves the shared
// models and every other row as they were, so a machine without the models draws what it always
// did.
void InstallOwnModels(const std::filesystem::path& root,
                      WildlifeTable& table,
                      std::vector<std::string>& errors);

// A foot whose landing makes a sound.
struct WildlifeFoot {
    std::string sound;         // an audio event, or kSurfaceSound
    std::vector<float> events; // phases of the walk clip, in [0, 1)
    Vec3 rest{0.0f};           // where it lands, in the drawn animal's own space
};
// The foot sounds like the material it steps on.
inline constexpr std::string_view kSurfaceSound = "surface";

// One species ready to draw.
struct WildlifeLook {
    std::shared_ptr<const GaitRig> rig;
    std::string mesh;
    std::int32_t texture_set = 0; // the model's index in the table
    bool own_model = false;       // drawn with the species' own installed model
    Vec3 scale{1.0f};
    Vec3 tint{1.0f};
    float gait_speed = 1.0f;
    Rendering::SurfaceStateModel::CreatureCoat coat;
    // Bounds of the reshaped bind pose before `scale`, for lying on its side.
    float centre_height = 0.0f;
    float half_width = 0.0f;
    std::vector<luminumbra::animation::JointPose> proportions; // one per joint, or empty
    std::vector<WildlifeFoot> feet; // empty for a flyer or without a gait
    bool flies = false;             // its gait says nothing touches the ground
    // Species with flight data: it leaves the ground while the simulation has it airborne. The
    // limits keep the drawn banking and pitch inside what the species can do.
    bool can_fly = false;
    float max_bank = 0.0f;  // radians
    float max_pitch = 0.0f; // radians
    std::optional<luminumbra::ai::GrowthProfile> growth{};
};

// Reshapes a sampled pose to the species' build.
void ApplyProportions(const WildlifeLook& look, luminumbra::animation::Pose& pose);

// A species the game registers, as far as drawing it is concerned.
struct WildlifeKind {
    std::uint16_t species_id = 0;
    std::string name;
    Vec3 base_color{1.0f};
    bool can_fly = false;
    float max_bank = 0.0f;  // radians
    float max_pitch = 0.0f; // radians
    std::optional<luminumbra::ai::GrowthProfile> growth{};
};

// Each animal retains its look and rig across library replacement.
class WildlifeLibrary {
public:
    WildlifeLibrary() = default;
    WildlifeLibrary(const WildlifeLibrary&) = delete;
    WildlifeLibrary& operator=(const WildlifeLibrary&) = delete;
    WildlifeLibrary(WildlifeLibrary&&) = default;
    WildlifeLibrary& operator=(WildlifeLibrary&&) = default;

    // Builds a look for every kind. A species without a table entry is
    // reported and drawn as the first model in its base colour. False, leaving the
    // library empty, when the table or any model cannot be used. A gait file that
    // cannot be used is reported and only silences the feet.
    bool Load(const std::filesystem::path& root,
              std::span<const WildlifeKind> kinds,
              std::vector<std::string>& errors);

    bool empty() const {
        return m_looks.empty();
    }
    const WildlifeLook* Find(std::uint16_t species_id) const;
    std::shared_ptr<const WildlifeLook> Share(std::uint16_t species_id) const;

private:
    std::unordered_map<std::uint16_t, std::shared_ptr<const WildlifeLook>> m_looks;
};

} // namespace Luminumbra::Client
