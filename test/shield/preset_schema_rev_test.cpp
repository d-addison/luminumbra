#include "../../src/luminumbra_common/world/TerrainPresetLoader.h"

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace {

nlohmann::json ValidPreset(std::int64_t schema_revision) {
    return {{"schema_rev", schema_revision},
            {"generation_params",
             {{"terrain",
               {{"base_frequency", 0.01},
                {"base_amplitude", 32.0},
                {"octaves", 4},
                {"persistence", 0.5},
                {"lacunarity", 2.0},
                {"height_offset", 64.0}}},
              {"features", {{"caves_enabled", true}, {"cave_frequency", 0.02}}}}}};
}

bool Contains(const std::vector<std::string>& messages, const std::string& text) {
    for (const std::string& message : messages) {
        if (message.find(text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool Accepts(std::int64_t revision, const char* provenance) {
    const auto result = Luminumbra::world::LoadTerrainPresetFromJson(
        ValidPreset(revision), std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data", provenance);
    return result.ok && result.errors.empty();
}

} // namespace

int main() {
    using Luminumbra::world::kMinTerrainPresetSchemaRevision;
    using Luminumbra::world::kTerrainPresetSchemaRevision;
    using Luminumbra::world::LoadTerrainPresetFromJson;

    // The revision presets are authored against today.
    if (!Accepts(kTerrainPresetSchemaRevision, "current")) {
        std::cerr << "current preset schema revision was rejected\n";
        return 1;
    }

    if (kTerrainPresetSchemaRevision != 9 || kMinTerrainPresetSchemaRevision != 6) {
        std::cerr << "current preset revision must be 9 and minimum 6\n";
        return 1;
    }

    if (!Accepts(6, "legacy-six")) {
        std::cerr << "revision 6 compatibility was lost\n";
        return 1;
    }

    if (!Accepts(8, "legacy-eight"))
        return 1;

    if (!Accepts(7, "legacy-seven")) {
        std::cerr << "revision 7 compatibility was lost\n";
        return 1;
    }

    // Retirement rejects every formerly supported explicit revision, including
    // the previously shipped archipelago revision and the previous current revision.
    for (std::int64_t revision : {-1, 0, 1, 2, 3, 4, 5}) {
        const auto rejected = LoadTerrainPresetFromJson(ValidPreset(revision), {}, "too-old");
        if (rejected.ok || !Contains(rejected.errors, "found " + std::to_string(revision))) {
            std::cerr << "a retired preset revision was not rejected\n";
            return 1;
        }
    }

    // Above the current revision: a typo, or content authored against a future schema.
    // This is the case the guard exists for - before it, any integer was accepted.
    {
        constexpr std::int64_t kTooNew = Luminumbra::world::kLandformsPresetSchemaRevision + 1;
        const auto rejected = LoadTerrainPresetFromJson(ValidPreset(kTooNew), {}, "too-new");
        if (rejected.ok || !Contains(rejected.errors, "found " + std::to_string(kTooNew))) {
            std::cerr << "a revision above the current schema was not rejected\n";
            return 1;
        }
    }

    // Revision 10 carries crowns and river terraces. Presets that use neither keep revision 9
    // identity bytes, so a revision 10 declaration without them is the same world as revision 9.
    {
        using Luminumbra::world::kLandformsPresetSchemaRevision;
        if (kLandformsPresetSchemaRevision != kTerrainPresetSchemaRevision + 1) {
            std::cerr << "the landforms revision must directly follow the current one\n";
            return 1;
        }
        const std::filesystem::path data = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data";
        auto climate = [](std::int64_t revision) {
            auto preset = ValidPreset(revision);
            preset["generation_params"]["terrain"]["surface_sampling_revision"] = 4;
            return preset;
        };
        const auto nine = LoadTerrainPresetFromJson(climate(9), data, "nine");
        const auto ten = LoadTerrainPresetFromJson(climate(10), data, "ten");
        if (!nine.ok || !ten.ok || nine.preset_content_hash != ten.preset_content_hash) {
            std::cerr << "revision 10 without new keys must keep the revision 9 identity\n";
            return 1;
        }
        // Each new key needs the new revision: an older reader refuses the file rather than
        // generating the same world without the relief.
        auto crown = climate(9);
        crown["generation_params"]["terrain"]["shaping"] = {{"crown_height_m", 40}};
        auto terrace = climate(9);
        terrace["generation_params"]["features"]["rivers_enabled"] = true;
        terrace["generation_params"]["features"]["river_terrace_step_m"] = 6;
        for (const auto* name : {"crown", "terrace"}) {
            auto preset = std::string(name) == "crown" ? crown : terrace;
            const auto old_rev = LoadTerrainPresetFromJson(preset, data, name);
            if (old_rev.ok || !Contains(old_rev.errors, "require preset schema revision 10")) {
                std::cerr << name << " keys under revision 9 were not refused\n";
                return 1;
            }
            preset["schema_rev"] = 10;
            const auto new_rev = LoadTerrainPresetFromJson(preset, data, name);
            if (!new_rev.ok || !new_rev.errors.empty() || !new_rev.warnings.empty() ||
                new_rev.preset_content_hash == nine.preset_content_hash) {
                std::cerr << name << " keys under revision 10 must load with their own identity\n";
                return 1;
            }
        }
        // River terraces on a world without rivers would silently do nothing.
        auto dry = terrace;
        dry["schema_rev"] = 10;
        dry["generation_params"]["features"]["rivers_enabled"] = false;
        const auto refused = LoadTerrainPresetFromJson(dry, data, "dry");
        if (refused.ok || !Contains(refused.errors, "needs rivers_enabled")) {
            std::cerr << "river terraces without rivers were not refused\n";
            return 1;
        }
        auto tiny = terrace;
        tiny["schema_rev"] = 10;
        tiny["generation_params"]["features"]["river_terrace_step_m"] = 0.5;
        const auto too_small = LoadTerrainPresetFromJson(tiny, data, "tiny");
        if (too_small.ok || !Contains(too_small.errors, "0 (off) or at least 1")) {
            std::cerr << "a river terrace step under one metre was not refused\n";
            return 1;
        }
    }

    // A landforms preset whose surface sampling revision resolves below 10 (revision
    // 1, 2 or omitted stamps revision 7/8) would carry identity bytes a pre-landforms
    // build accepts and reproduces WITHOUT the relief — the contract the revision-10
    // gate forbids. Such presets must be refused, not silently downgraded.
    {
        const std::filesystem::path data = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data";
        const auto refuses = [&](const nlohmann::json& preset, const char* name) {
            const auto refused = LoadTerrainPresetFromJson(preset, data, name);
            if (refused.ok || !Contains(refused.errors, "require preset schema revision 10")) {
                std::cerr << name
                          << ": a landforms preset resolving below revision 10 was not refused\n";
                return 1;
            }
            return 0;
        };
        // Surface sampling revision 2 resolves to schema revision 8.
        {
            auto crown = ValidPreset(10);
            crown["generation_params"]["terrain"]["surface_sampling_revision"] = 2;
            crown["generation_params"]["terrain"]["shaping"] = {{"crown_height_m", 40}};
            if (int rc = refuses(crown, "crown-rev2"))
                return rc;
            auto terrace = ValidPreset(10);
            terrace["generation_params"]["terrain"]["surface_sampling_revision"] = 2;
            terrace["generation_params"]["features"]["rivers_enabled"] = true;
            terrace["generation_params"]["features"]["river_terrace_step_m"] = 6;
            if (int rc = refuses(terrace, "terrace-rev2"))
                return rc;
        }
        // An omitted surface sampling revision resolves to schema revision 7.
        {
            auto crown = ValidPreset(10);
            crown["generation_params"]["terrain"]["shaping"] = {{"crown_height_m", 40}};
            if (int rc = refuses(crown, "crown-omitted"))
                return rc;
            auto terrace = ValidPreset(10);
            terrace["generation_params"]["features"]["rivers_enabled"] = true;
            terrace["generation_params"]["features"]["river_terrace_step_m"] = 6;
            if (int rc = refuses(terrace, "terrace-omitted"))
                return rc;
        }
    }

    // A missing key is accepted: schema_rev is validated when declared, not required.
    // Requiring it would be a new contract on every in-memory fixture.
    {
        nlohmann::json missing = ValidPreset(kTerrainPresetSchemaRevision);
        missing.erase("schema_rev");
        const auto accepted = LoadTerrainPresetFromJson(missing, {}, "missing");
        if (!accepted.ok || !accepted.errors.empty()) {
            std::cerr << "a preset without schema_rev should still load\n";
            return 1;
        }
    }

    // A non-integer schema_rev is rejected.
    {
        nlohmann::json bad = ValidPreset(kTerrainPresetSchemaRevision);
        bad["schema_rev"] = "five";
        const auto rejected = LoadTerrainPresetFromJson(bad, {}, "non-integer");
        if (rejected.ok || !Contains(rejected.errors, "must be an integer")) {
            std::cerr << "a non-integer schema_rev was not rejected\n";
            return 1;
        }
    }

    return 0;
}
