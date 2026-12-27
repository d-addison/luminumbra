// Writes the arrangement of one place at the origin as luminumbra.place-arrangement.v1 JSON on
// stdout, for tools/places/check_places.py. CPU only; no world, no window.
//
//   luminumbra_places_arrange_dump --places DIR --place ID --seed N [--ground flat|slope|bowl]
//
// The ground is a fixed integer function, so every run on every machine gives the same bytes.
// CPU-only; stdout holds only the JSON document.
#include "../src/startup/CommonLibraryIsa.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "luminumbra_common/world/PlaceArranger.h"
#include "luminumbra_common/world/PlaceData.h"

namespace {

namespace places = luminumbra::world::places;

int Usage() {
    std::fputs("usage: luminumbra_places_arrange_dump --places DIR --place ID --seed N "
               "[--ground flat|slope|bowl]\n",
               stderr);
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    if (!Luminumbra::Startup::SupportsCommonLibrary()) {
        std::fprintf(stderr, "%s\n", Luminumbra::Startup::kUnsupportedCommonIsa);
        return 1;
    }
    std::string dir, place_id, ground = "flat";
    std::uint64_t seed = 0;
    bool have_seed = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (i + 1 >= argc)
            return Usage();
        const std::string value = argv[++i];
        if (arg == "--places") {
            dir = value;
        } else if (arg == "--place") {
            place_id = value;
        } else if (arg == "--seed") {
            char* end = nullptr;
            seed = std::strtoull(value.c_str(), &end, 10);
            if (value.empty() || *end != '\0')
                return Usage();
            have_seed = true;
        } else if (arg == "--ground") {
            ground = value;
        } else {
            return Usage();
        }
    }
    if (dir.empty() || place_id.empty() || !have_seed)
        return Usage();
    places::GroundQuery query;
    if (ground == "flat") {
        query = [](std::int64_t, std::int64_t) {
            return std::int64_t{0};
        };
    } else if (ground == "slope") {
        query = [](std::int64_t x, std::int64_t z) {
            return x / 50 + z / 80;
        };
    } else if (ground == "bowl") {
        query = [](std::int64_t x, std::int64_t z) {
            return (x * x + z * z) / 200000;
        };
    } else {
        return Usage();
    }
    places::Catalogue catalogue;
    std::vector<std::string> errors;
    if (!places::LoadCatalogue(dir, catalogue, errors)) {
        for (const auto& error : errors)
            std::fprintf(stderr, "places: %s\n", error.c_str());
        return 1;
    }
    const places::Place* place = catalogue.FindPlace(place_id);
    if (!place) {
        std::fprintf(stderr, "places: no place named '%s'\n", place_id.c_str());
        return 1;
    }
    const auto arrangement = places::Arrange(catalogue, *place, seed, places::PlaceSite{}, query);
    const std::string text = places::ToJson(arrangement);
    std::fwrite(text.data(), 1, text.size(), stdout);
    return 0;
}
