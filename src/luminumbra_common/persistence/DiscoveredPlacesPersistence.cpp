#include "DiscoveredPlacesPersistence.h"

#include "SavedInputFile.h"

#include <utility>

namespace Luminumbra::Persistence {
namespace {

constexpr std::string_view kMagic = "DPL1";
constexpr std::size_t kTrailerBytes = 8;
constexpr std::size_t kFixedPlaceBytes = 3 * 4 + 8;

std::uint64_t Checksum(std::string_view bytes) noexcept {
    std::uint64_t hash = 14695981039346656037ull;
    for (const char value : bytes) {
        hash ^= static_cast<std::uint8_t>(value);
        hash *= 1099511628211ull;
    }
    return hash;
}

void Put(std::string& out, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i)
        out.push_back(static_cast<char>((value >> (8u * i)) & 0xffu));
}

// The caller has checked the length.
std::uint64_t Take(std::string_view& bytes, unsigned width) noexcept {
    std::uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i)
        value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(bytes[i])) << (8u * i);
    bytes.remove_prefix(width);
    return value;
}

std::int32_t TakeI32(std::string_view& bytes) noexcept {
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(Take(bytes, 4)));
}

} // namespace

std::string SerializeDiscoveredPlaces(const world::DiscoveredPlaces& places) {
    std::string out;
    if (places.empty())
        return out;
    out.append(kMagic);
    Put(out, kDiscoveredPlacesFormatVersion, 2);
    Put(out, places.places().size(), 4);
    for (const auto& place : places.places()) {
        Put(out, place.kind.size(), 1);
        out.append(place.kind);
        Put(out, static_cast<std::uint32_t>(place.position.x), 4);
        Put(out, static_cast<std::uint32_t>(place.position.y), 4);
        Put(out, static_cast<std::uint32_t>(place.position.z), 4);
        Put(out, place.tick, 8);
    }
    Put(out, Checksum(out), 8);
    return out;
}

bool DecodeDiscoveredPlaces(std::string_view bytes,
                            world::DiscoveredPlaces& out,
                            std::string& error) {
    const auto refuse = [&](const char* reason) {
        error = reason;
        return false;
    };
    if (bytes.size() < kDiscoveredPlacesHeaderBytes + kTrailerBytes)
        return refuse("truncated header");
    if (bytes.size() > kMaxDiscoveredPlacesBytes)
        return refuse("exceeds byte cap");
    if (!bytes.starts_with(kMagic))
        return refuse("invalid magic");
    std::string_view trailer = bytes.substr(bytes.size() - kTrailerBytes);
    std::string_view input = bytes.substr(0, bytes.size() - kTrailerBytes);
    if (Take(trailer, 8) != Checksum(input))
        return refuse("checksum mismatch");
    input.remove_prefix(kMagic.size());
    if (Take(input, 2) != kDiscoveredPlacesFormatVersion)
        return refuse("unsupported format version");
    const auto count = Take(input, 4);
    if (count == 0 || count > world::DiscoveredPlaces::kMaxPlaces)
        return refuse("invalid place count");

    world::DiscoveredPlaces parsed;
    for (std::uint64_t i = 0; i < count; ++i) {
        if (input.empty())
            return refuse("length mismatch");
        const auto length = static_cast<std::size_t>(Take(input, 1));
        if (input.size() < length + kFixedPlaceBytes)
            return refuse("length mismatch");
        world::DiscoveredPlace place;
        place.kind = std::string(input.substr(0, length));
        input.remove_prefix(length);
        place.position.x = TakeI32(input);
        place.position.y = TakeI32(input);
        place.position.z = TakeI32(input);
        place.tick = Take(input, 8);
        if (!parsed.add(std::move(place)))
            return refuse("invalid or repeated place");
    }
    if (!input.empty())
        return refuse("length mismatch");
    out = std::move(parsed);
    error.clear();
    return true;
}

bool ReadDiscoveredPlacesMember(const std::filesystem::path& save_dir,
                                const std::stop_token& stop,
                                world::DiscoveredPlaces& out,
                                std::string& error) {
    const SavedInputFile input(save_dir / kDiscoveredPlacesPath);
    if (input.missing()) {
        out.clear();
        return true;
    }
    std::string bytes;
    if (!input.read(bytes, kMaxDiscoveredPlacesBytes, stop)) {
        error = stop.stop_requested()
                    ? "Saved-world validation cancelled."
                    : "Corrupt discovered places: unreadable or oversized member.";
        return false;
    }
    std::string detail;
    if (!DecodeDiscoveredPlaces(bytes, out, detail)) {
        error = "Corrupt discovered places: " + detail;
        return false;
    }
    return true;
}

} // namespace Luminumbra::Persistence
