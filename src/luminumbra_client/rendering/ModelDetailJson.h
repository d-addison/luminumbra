#pragma once

#include "ModelDetail.h"

#include <nlohmann/json.hpp>

namespace Luminumbra::Rendering {

inline void to_json(nlohmann::json& out, const ModelDetailStats& stats) {
    out = {{"lod_histogram", stats.lod_histogram},
           {"merged_proxies", stats.merged_proxies},
           {"visible_instances", stats.visible_instances()},
           {"submitted_triangles", stats.submitted_triangles},
           {"triangles_per_visible_instance", stats.triangles_per_visible_instance()},
           {"over_budget", stats.over_budget()}};
}

inline void to_json(nlohmann::json& out, const ModelDetailFrame& frame) {
    out = {{"max_triangles_per_visible_instance", kMaxTrianglesPerVisibleInstance},
           {"gbuffer", frame.gbuffer},
           {"glass", frame.glass},
           {"shadow_cascades", frame.shadow_cascades}};
}

} // namespace Luminumbra::Rendering
