#pragma once

#include "audio/AcousticSpatializer.h"
#include "audio/MiniaudioManager.h"
#include "audio/MiniaudioOutputDevice.h"
#include "audio/WorldSounds.h"
#include "core/EngineVersion.h"
#include "core/FilesystemPath.h"

#include <nlohmann/json.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace Luminumbra::Client {

// The same mixer, filters, output device and weather requests as a live session.
// A small static acoustic scene avoids loading a save or changing the simulation.
class ListeningTour {
    class Rooms final : public Audio::IAcousticTerrain {
        std::optional<std::uint64_t> Revision(const glm::ivec3&) override {
            return 1;
        }

        bool Fill(const glm::ivec3& brick,
                  std::array<std::uint8_t, Audio::AcousticBrick::kCells>& cells) override {
            for (int y = 0; y < 16; ++y) {
                for (int z = 0; z < 16; ++z) {
                    for (int x = 0; x < 16; ++x) {
                        const auto p = brick * 16 + glm::ivec3(x, y, z);
                        const bool hill =
                            p.x < -12 && !(p.x >= -30 && p.y < 7 && std::abs(p.z) < 6);
                        const bool house =
                            p.x >= 12 && p.x <= 22 && std::abs(p.z) <= 5 && p.y <= 4 &&
                            (p.x == 12 || p.x == 22 || std::abs(p.z) == 5 || p.y == 4);
                        cells[Audio::AcousticBrick::Index(x, y, z)] =
                            p.y < 0 || hill || house ? 1 : 0;
                    }
                }
            }
            return true;
        }
    };

    struct Stop {
        const char* name;
        float x;
        float openness;
        float wind;
        float rain;
        float strike_m;
    };
    static constexpr std::array stops{Stop{"open", 0, 1, 3, 0, 0},
                                      Stop{"forest", 0, 1, 5, 0, 0},
                                      Stop{"wind", 0, 1, 12, 0, 0},
                                      Stop{"rain", 0, 1, 8, 1, 0},
                                      Stop{"thunder_far", 0, 1, 6, 0.4f, 2400},
                                      Stop{"thunder_middle", 0, 1, 6, 0.4f, 800},
                                      Stop{"thunder_near", 0, 1, 6, 0.4f, 100},
                                      Stop{"cave", -24, 0.05f, 5, 0.5f, 0},
                                      Stop{"indoor", 17, 0.1f, 4, 0.6f, 0},
                                      Stop{"occlusion", 17, 0.1f, 4, 0.6f, 0}};

    // Only the device receives this function. AudioOutput's discard clock
    // calls the unwrapped RenderOutput and cannot contribute to these counts.
    static void Callback(void* context, float* samples, ma_uint32 frames) {
        auto& self = *static_cast<ListeningTour*>(context);
        MiniaudioManager::RenderOutput(self.manager_, samples, frames);
        bool audible = false;
        for (std::size_t i = 0; i < static_cast<std::size_t>(frames) * 2; ++i) {
            if (!std::isfinite(samples[i])) {
                self.invalid_.store(true, std::memory_order_relaxed);
                return;
            }
            audible |= std::abs(samples[i]) > 0.00001f;
        }
        // Snapshot both counts together at each boundary.
        self.callbacks_.fetch_add((std::uint64_t{audible} << 32) + 1, std::memory_order_release);
    }

    static void Report(const nlohmann::json& entry) {
        std::printf("listening %s\n", entry.dump().c_str());
        std::fflush(stdout);
    }

public:
    bool Start(IAudioManager& audio, const std::filesystem::path& root) {
        manager_ = dynamic_cast<MiniaudioManager*>(&audio);
        if (!manager_)
            return false;
        manager_->UseSpatializer([root] {
            Audio::AcousticSpatializerConfig config;
            config.steam.hrtf = Filesystem::ExecutablePath("").parent_path() / "steam-audio" /
                                "sadie_ii_d1_48k.sofa";
            return std::make_unique<Audio::AcousticSpatializer>(
                std::make_unique<Rooms>(),
                Audio::MakeAcousticSurfaces(Audio::AcousticMaterialTable::LoadFile(
                    root / "data/audio/acoustic_materials.json")),
                config);
        });
        return manager_->Init(std::make_unique<Audio::MiniaudioOutputDevice>(Callback, this));
    }

    template<class Pump>
    bool Play(const std::string& mode, Pump pump) {
        using namespace std::chrono_literals;
        using namespace Audio;
        if (!manager_ || !manager_->Sounds() || !manager_->HasHeadphoneMode() ||
            (mode != "headphones" && mode != "speakers") || !manager_->SetListening(mode))
            return false;
        auto* mixer = manager_->Sounds();
        mixer->Clips().Wait();
        const auto clips = mixer->Library().ClipPaths().size();
        if (clips == 0)
            return false;
        for (std::size_t i = 0; i < clips; ++i) {
            if (!mixer->Clips().Get(i))
                return false;
        }
        const auto device = manager_->OutputState();
        if (!device.output_active || device.active_device_id.empty() ||
            device.active_device_id == "Default output" || !device.active_sample_rate)
            return false;
        if (!pump())
            return false;
        Report({{"event", "open"},
                {"device", device.active_device_id},
                {"sample_rate", device.active_sample_rate},
                {"mode", mode},
                {"hidden", true},
                {"packaged", true},
                {"git_sha", luminumbra::core::GetEngineGitSha()}});
        SoundGaps gaps;
        auto send = [&](const WorldSound& sound) {
            return SendWorldSound(mixer, manager_->PhysicalMaterials(), sound, gaps) &&
                   gaps.AwaitedRecordings().empty();
        };
        float wind = stops.front().wind;
        float rain = 0;
        for (const auto& stop : stops) {
            const std::string_view name(stop.name);
            const glm::vec3 ear(stop.x, 1.6f, 0.5f);
            mixer->SetListener({.position = ear});
            const auto first = callbacks_.load();
            const auto start = std::chrono::steady_clock::now();
            SoundHandle thunder;
            for (int frame = 0; frame < 300; ++frame) {
                if (!pump())
                    return false;
                const auto state = manager_->OutputState();
                if (!state.output_active || state.active_device_id != device.active_device_id ||
                    state.recovery_count || state.reconfig_count || invalid_.load())
                    return false;
                const auto t = static_cast<float>(frame + 1) / 300.0f;
                const WeatherHeard weather{.wind_mps = {std::lerp(wind, stop.wind, t), 0},
                                           .precipitation = std::lerp(rain, stop.rain, t)};
                std::optional<TreeHeard> tree;
                if (name == "forest" || name == "indoor" || name == "occlusion")
                    tree = TreeHeard{{name == "occlusion" ? 10.0f : stop.x + 3, 2, -2}, 0};
                for (const auto& sound :
                     SurroundingSounds({ear, stop.openness}, weather, tree, std::nullopt)) {
                    if (!send(sound))
                        return false;
                }
                if (frame == 30 && stop.strike_m > 0) {
                    // The strike has to start: wind and rain alone must not carry the stop.
                    const auto strike = ThunderSound({static_cast<std::uint64_t>(stop.strike_m),
                                                      ear + glm::vec3(0, 0, -stop.strike_m),
                                                      1,
                                                      stop.strike_m});
                    if (!SendWorldSound(
                            mixer, manager_->PhysicalMaterials(), strike, gaps, &thunder) ||
                        !gaps.AwaitedRecordings().empty() || !thunder)
                        return false;
                }
                mixer->Update(0.02f);
                std::this_thread::sleep_until(start + (frame + 1) * 20ms);
            }
            wind = stop.wind;
            rain = stop.rain;
            const auto delta = callbacks_.load() - first;
            const auto total = static_cast<std::uint32_t>(delta);
            const auto heard = delta >> 32;
            const auto elapsed = std::chrono::steady_clock::now() - start;
            const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed);
            Report({{"event", "stop"},
                    {"name", name},
                    {"elapsed_ms", duration.count()},
                    {"callbacks", total},
                    {"non_silent", heard},
                    {"thunder_started", static_cast<bool>(thunder)},
                    {"distance_m", stop.strike_m}});
            if (!heard || !total || invalid_.load())
                return false;
        }
        return true;
    }

private:
    MiniaudioManager* manager_ = nullptr;
    std::atomic<std::uint64_t> callbacks_{0};
    std::atomic<bool> invalid_{false};
};

} // namespace Luminumbra::Client
