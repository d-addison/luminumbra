#include <luminumbra/session/SessionHost.h>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using luminumbra::session::NewWorld;
using luminumbra::session::SessionHost;
using luminumbra::session::SessionPaths;
using luminumbra::session::WorldId;

int RoundTrip(const SessionPaths& paths, bool extra_tick) {
    constexpr std::uint64_t ticks = 4;
    WorldId id;
    std::string saved;
    std::string continued;
    {
        SessionHost host(paths, NewWorld{"Consumer", "1337"});
        id = host.world_id();
        if (id.value.empty() || host.tick_count() != 0) {
            throw std::runtime_error("Invalid initial world");
        }
        for (std::uint64_t tick = 0; tick < ticks; ++tick) {
            host.tick();
        }
        saved = host.world_hash();
        host.save();
        if (host.tick_count() != ticks || host.world_hash() != saved) {
            throw std::runtime_error("Save changed simulation state");
        }
        host.tick();
        continued = host.world_hash();
    }
    {
        SessionHost restored(paths, id);
        if (restored.world_id().value != id.value || restored.tick_count() != ticks) {
            throw std::runtime_error("Wrong saved world or tick");
        }
        if (extra_tick) {
            restored.tick();
        }
        const auto actual = restored.world_hash();
        if (actual != saved) {
            std::cerr << "World hash mismatch: " << saved << " != " << actual << '\n';
            return 2;
        }
        restored.tick();
        if (restored.tick_count() != ticks + 1 || restored.world_hash() != continued ||
            continued == saved) {
            throw std::runtime_error("Continuation diverged or hash did not advance");
        }
    }

    const auto world = paths.save_root / "worlds/saves" / id.value;
    const auto ledger = world / "chunks/region/active-regions.arl";
    if (std::filesystem::file_size(ledger) <= 1) {
        throw std::runtime_error("Missing regional state");
    }
    std::filesystem::resize_file(ledger, 1);
    try {
        const SessionHost damaged(paths, id);
        std::cerr << "Opened damaged world " << damaged.world_id().value << '\n';
    } catch (const std::runtime_error& error) {
        if (!std::string_view(error.what()).starts_with("Cannot load world: ")) {
            throw;
        }
        std::cout << "Session hashes " << saved << ' ' << continued << '\n';
        return 0;
    }
    throw std::runtime_error("Corrupt save accepted");
}
} // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) {
        return 1;
    }
    const auto args = std::span(argv, static_cast<std::size_t>(argc)).subspan(1);
    const bool extra_tick = args.size() == 2 && std::string_view(args.front()) == "--extra-tick";
    if (args.size() != 1 && !extra_tick) {
        return 1;
    }
    try {
        return RoundTrip({args.back(), std::filesystem::current_path()}, extra_tick);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
