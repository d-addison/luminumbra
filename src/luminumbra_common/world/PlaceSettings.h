#pragma once

// World setting that switches places on. A world preset names the places it wants and where
// each one stands:
//
//   "places": { "sites": [ { "place": "net-mender-home", "x_mm": 120000, "z_mm": -40000,
//                            "quarter_turns": 1 } ] }
//
// An absent block, or one without sites, is "off": nothing is arranged and the world is
// exactly what it was before places existed, so old worlds and saves stay as they are. The
// block sits under generation_params; the terrain preset loader only warns about a key it does
// not know, and this reader does not touch that loader.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "PlaceArranger.h"

namespace luminumbra::world::places {

struct SiteSetting {
    std::string place;
    PlaceSite site;
};

struct PlaceSettings {
    std::vector<SiteSetting> sites;
    [[nodiscard]] bool enabled() const {
        return !sites.empty();
    }
};

// Parses the text of the `places` block. An empty text is the absent block: off, no error.
bool ParsePlaceSettings(std::string_view block_text,
                        PlaceSettings& out,
                        std::vector<std::string>& errors);

// Parses a whole preset document and looks for generation_params.places.
bool ParsePlaceSettingsFromPreset(std::string_view preset_text,
                                  PlaceSettings& out,
                                  std::vector<std::string>& errors);

// Every named place must exist in the catalogue; one place may stand at several sites.
bool CheckSites(const PlaceSettings& settings,
                const Catalogue& catalogue,
                std::vector<std::string>& errors);

// Arranges every site, in site order. A pure function of its arguments: the same seed, settings,
// catalogue and ground give the same result for a saved world, a loaded one, a joining player
// and a far view alike, whatever was asked before.
[[nodiscard]] std::vector<Arrangement> ArrangeAll(const Catalogue& catalogue,
                                                  const PlaceSettings& settings,
                                                  std::uint64_t world_seed,
                                                  const GroundQuery& ground,
                                                  const std::set<std::uint64_t>& taken = {});

} // namespace luminumbra::world::places
