#include "destruction/FractureSet.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <set>

#include <nlohmann/json.hpp>

#include "authoring/PrefabDigest.h"
#include "core/DeterministicMath.h"
#include "core/IntegerPrimitives.h"

namespace Luminumbra::Destruction {

namespace {

using Json = nlohmann::json;

constexpr double kMinHalfExtent = 0.01;
constexpr double kMaxHalfExtent = 4.0;
constexpr double kMaxCenter = 16.0;
constexpr double kMinCarveRadius = 0.1;
constexpr double kMaxCarveRadius = 2.0;
constexpr std::int64_t kMinMassG = 1;
constexpr std::int64_t kMaxMassG = 2'000'000;
constexpr std::int64_t kMinDensity = 50;
constexpr std::int64_t kMaxDensity = 20000;
constexpr std::int64_t kMaxStrength = 1000;
constexpr std::size_t kMaxRootNameBytes = 64;
constexpr std::string_view kNodePrefix = "frag_";

bool is_lower(char c) {
    return c >= 'a' && c <= 'z';
}
bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

bool valid_fragment_id(const std::string& id) {
    if (id.empty() || id.size() > 28) {
        return false;
    }
    if (!(is_lower(id[0]) || is_digit(id[0]))) {
        return false;
    }
    return std::all_of(
        id.begin(), id.end(), [](char c) { return is_lower(c) || is_digit(c) || c == '_'; });
}

bool valid_material_id(const std::string& id) {
    if (id.empty() || id.size() > 64 || !is_lower(id[0])) {
        return false;
    }
    return std::all_of(
        id.begin(), id.end(), [](char c) { return is_lower(c) || is_digit(c) || c == '_'; });
}

bool valid_sha256(const std::string& text) {
    return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) {
               return is_digit(c) || (c >= 'a' && c <= 'f');
           });
}

std::int32_t to_mm(double metres) {
    const double scaled = metres * 1000.0;
    return static_cast<std::int32_t>(scaled >= 0.0 ? scaled + 0.5 : scaled - 0.5);
}

std::int16_t to_q15(double unit) {
    const double scaled = unit * 32767.0;
    return static_cast<std::int16_t>(scaled >= 0.0 ? scaled + 0.5 : scaled - 0.5);
}

bool vec3_in_range(const Json& value, double limit, double out[3]) {
    if (!value.is_array() || value.size() != 3) {
        return false;
    }
    for (std::size_t i = 0; i < 3; ++i) {
        if (!value[i].is_number()) {
            return false;
        }
        out[i] = value[i].get<double>();
        if (!(out[i] >= -limit && out[i] <= limit)) {
            return false;
        }
    }
    return true;
}

struct Errors {
    std::vector<std::string>& list;
    void add(const char* rule) {
        if (std::find(list.begin(), list.end(), rule) == list.end()) {
            list.emplace_back(rule);
        }
    }
};

void closed_keys(const Json& value, std::initializer_list<const char*> allowed, Errors& errors) {
    for (auto it = value.begin(); it != value.end(); ++it) {
        bool known = false;
        for (const char* key : allowed) {
            known = known || it.key() == key;
        }
        if (!known) {
            errors.add("sidecar.unknown_key");
        }
    }
}

std::uint64_t fold_u64(std::uint64_t seed, std::uint64_t value) {
    unsigned char bytes[8];
    for (int i = 0; i < 8; ++i) {
        bytes[i] = static_cast<unsigned char>(value >> (8 * i));
    }
    return Core::Fnv1a64(bytes, sizeof(bytes), seed);
}

std::uint64_t fold_text(std::uint64_t seed, const std::string& text) {
    seed = fold_u64(seed, text.size());
    return Core::Fnv1a64(text.data(), text.size(), seed);
}

std::uint64_t compute_digest(const FractureSet& set) {
    std::uint64_t h = Core::kFnv1a64StandardBasis;
    h = fold_text(h, kFractureSchemaId);
    h = fold_text(h, set.root);
    h = fold_u64(h, set.fragments.size());
    for (const auto& f : set.fragments) {
        h = fold_text(h, f.id);
        h = fold_text(h, f.material_id);
        h = fold_text(h, f.interior_material_id);
        h = fold_u64(h, static_cast<std::uint64_t>(f.stage));
        h = fold_u64(h, f.grounded ? 1u : 0u);
        h = fold_u64(h, f.mass_g);
        for (int i = 0; i < 3; ++i) {
            h = fold_u64(
                h, static_cast<std::uint64_t>(static_cast<std::int64_t>(f.collider_center_mm[i])));
            h = fold_u64(
                h, static_cast<std::uint64_t>(static_cast<std::int64_t>(f.collider_half_mm[i])));
            h = fold_u64(h, static_cast<std::uint64_t>(static_cast<std::int64_t>(f.rest_mm[i])));
        }
        for (int i = 0; i < 4; ++i) {
            h = fold_u64(h, static_cast<std::uint64_t>(static_cast<std::int64_t>(f.rest_rot_q[i])));
        }
    }
    h = fold_u64(h, set.links.size());
    for (const auto& l : set.links) {
        h = fold_u64(h,
                     (static_cast<std::uint64_t>(l.a) << 32) |
                         (static_cast<std::uint64_t>(l.b) << 16) | l.strength);
    }
    h = fold_u64(h, set.carve.size());
    for (const auto& s : set.carve) {
        for (int i = 0; i < 3; ++i) {
            h = fold_u64(h, static_cast<std::uint64_t>(static_cast<std::int64_t>(s.center_mm[i])));
        }
        h = fold_u64(h, static_cast<std::uint64_t>(static_cast<std::int64_t>(s.radius_mm)));
    }
    return h;
}

// Minimal GLB reader: the JSON chunk only. Fails closed on any structural fault.
bool read_glb_json(std::span<const std::uint8_t> glb, Json& out) {
    auto u32 = [&](std::size_t at) {
        return static_cast<std::uint32_t>(glb[at]) |
               (static_cast<std::uint32_t>(glb[at + 1]) << 8) |
               (static_cast<std::uint32_t>(glb[at + 2]) << 16) |
               (static_cast<std::uint32_t>(glb[at + 3]) << 24);
    };
    if (glb.size() < 20 || glb.size() > kMaxFractureGlbBytes) {
        return false;
    }
    if (u32(0) != 0x46546C67u || u32(4) != 2u || u32(8) != glb.size()) {
        return false;
    }
    const std::uint32_t chunk_length = u32(12);
    if (u32(16) != 0x4E4F534Au || chunk_length > glb.size() - 20) {
        return false;
    }
    out = Json::parse(glb.begin() + 20, glb.begin() + 20 + chunk_length, nullptr, false);
    return out.is_object();
}

void check_glb(const Json& doc, FractureSet& set, Errors& errors) {
    const auto nodes_it = doc.find("nodes");
    const auto scenes_it = doc.find("scenes");
    if (nodes_it == doc.end() || !nodes_it->is_array() || scenes_it == doc.end() ||
        !scenes_it->is_array() || scenes_it->size() != 1) {
        errors.add("fracture.scene");
        return;
    }
    const Json& nodes = *nodes_it;
    const Json& scene_nodes = (*scenes_it)[0].value("nodes", Json::array());
    if (!scene_nodes.is_array() || scene_nodes.size() != 1 ||
        !scene_nodes[0].is_number_unsigned() || scene_nodes[0].get<std::size_t>() >= nodes.size()) {
        errors.add("fracture.root");
        return;
    }
    const Json& root = nodes[scene_nodes[0].get<std::size_t>()];
    if (!root.is_object() || root.value("name", std::string()) != set.root ||
        root.contains("mesh")) {
        errors.add("fracture.root");
        return;
    }
    if (root.contains("matrix") || root.contains("translation") || root.contains("rotation") ||
        root.contains("scale")) {
        errors.add("fracture.root_transform");
    }
    const Json children = root.value("children", Json::array());
    if (!children.is_array() || children.empty()) {
        errors.add("fracture.root");
        return;
    }
    if (nodes.size() != children.size() + 1) {
        errors.add("fracture.extra_nodes");
    }
    std::map<std::string, std::size_t> by_id;
    for (std::size_t i = 0; i < set.fragments.size(); ++i) {
        by_id[set.fragments[i].id] = i;
    }
    std::set<std::string> seen;
    for (const Json& child_index : children) {
        if (!child_index.is_number_unsigned() || child_index.get<std::size_t>() >= nodes.size()) {
            errors.add("fracture.node");
            continue;
        }
        const Json& node = nodes[child_index.get<std::size_t>()];
        const std::string name = node.value("name", std::string());
        if (name.compare(0, kNodePrefix.size(), kNodePrefix) != 0) {
            errors.add("fracture.node_name");
            continue;
        }
        const std::string id = name.substr(kNodePrefix.size());
        if (!seen.insert(id).second) {
            errors.add("fracture.duplicate_node");
            continue;
        }
        const auto frag = by_id.find(id);
        if (frag == by_id.end()) {
            errors.add("fracture.node_unlisted");
            continue;
        }
        if (node.contains("children")) {
            errors.add("fracture.node_children");
        }
        if (node.contains("matrix") || node.contains("scale") || node.contains("skin")) {
            errors.add("fracture.node_transform");
        }
        if (!node.contains("mesh")) {
            errors.add("fracture.node_mesh");
        }
        FractureFragment& fragment = set.fragments[frag->second];
        if (node.contains("translation")) {
            double p[3];
            if (!vec3_in_range(node["translation"], 4096.0, p)) {
                errors.add("fracture.node_transform");
            } else {
                for (int i = 0; i < 3; ++i) {
                    fragment.rest_pos[i] = static_cast<float>(p[i]);
                    fragment.rest_mm[i] = to_mm(p[i]);
                }
            }
        }
        if (node.contains("rotation")) {
            const Json& r = node["rotation"];
            bool ok = r.is_array() && r.size() == 4;
            double q[4] = {0, 0, 0, 1};
            for (std::size_t i = 0; ok && i < 4; ++i) {
                ok = r[i].is_number();
                if (ok) {
                    q[i] = r[i].get<double>();
                }
            }
            const double len2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
            if (!ok || !(len2 > 0.5 && len2 < 1.5)) {
                errors.add("fracture.node_transform");
            } else {
                const float inv = 1.0f / DeterministicMath::Sqrt(static_cast<float>(len2));
                for (int i = 0; i < 4; ++i) {
                    fragment.rest_rot[i] = static_cast<float>(q[i]) * inv;
                    fragment.rest_rot_q[i] = to_q15(static_cast<double>(fragment.rest_rot[i]));
                }
            }
        }
    }
    for (const auto& fragment : set.fragments) {
        if (!seen.count(fragment.id)) {
            errors.add("fracture.node_missing");
        }
    }
}

} // namespace

std::vector<std::vector<std::uint8_t>> FractureSet::adjacency() const {
    std::vector<std::vector<std::uint8_t>> result(fragments.size());
    for (const auto& link : links) {
        result[link.a].push_back(link.b);
        result[link.b].push_back(link.a);
    }
    return result;
}

std::uint16_t FractureSet::link_strength(std::uint32_t a, std::uint32_t b) const {
    if (a > b) {
        std::swap(a, b);
    }
    for (const auto& link : links) {
        if (link.a == a && link.b == b) {
            return link.strength;
        }
    }
    return 0;
}

FractureLoadResult load_fracture_set(std::string_view sidecar_json,
                                     std::span<const std::uint8_t> glb_bytes) {
    FractureLoadResult result;
    Errors errors{result.errors};
    if (sidecar_json.size() > kMaxSidecarBytes) {
        errors.add("sidecar.size");
        return result;
    }
    const Json sidecar = Json::parse(sidecar_json.begin(), sidecar_json.end(), nullptr, false);
    if (sidecar.is_discarded() || !sidecar.is_object()) {
        errors.add("sidecar.json");
        return result;
    }
    closed_keys(sidecar,
                {"schema", "glb_sha256", "root", "density_kg_m3", "fragments", "links", "carve"},
                errors);
    if (sidecar.value("schema", std::string()) != kFractureSchemaId) {
        errors.add("sidecar.schema");
    }
    auto set = std::make_shared<FractureSet>();
    if (!sidecar.contains("root") || !sidecar["root"].is_string() ||
        sidecar["root"].get<std::string>().empty() ||
        sidecar["root"].get<std::string>().size() > kMaxRootNameBytes) {
        errors.add("sidecar.root");
    } else {
        set->root = sidecar["root"].get<std::string>();
    }
    if (sidecar.contains("glb_sha256")) {
        const Json& digest = sidecar["glb_sha256"];
        if (!digest.is_string() || !valid_sha256(digest.get<std::string>())) {
            errors.add("sidecar.glb_sha256");
        } else if (Authoring::Detail::Sha256(glb_bytes) != digest.get<std::string>()) {
            errors.add("sidecar.glb_sha256_mismatch");
        }
    }
    std::int64_t density = kDefaultDensityKgM3;
    if (sidecar.contains("density_kg_m3")) {
        const Json& d = sidecar["density_kg_m3"];
        if (!d.is_number_integer() || d.get<std::int64_t>() < kMinDensity ||
            d.get<std::int64_t>() > kMaxDensity) {
            errors.add("sidecar.density");
        } else {
            density = d.get<std::int64_t>();
        }
    }

    // Fragments.
    const Json fragments = sidecar.value("fragments", Json());
    if (!fragments.is_array() || fragments.empty()) {
        errors.add("sidecar.fragments");
        return result;
    }
    if (fragments.size() > Components::kMaxFracturePieces) {
        errors.add("fracture.too_many_fragments");
        return result;
    }
    std::set<std::string> seen_ids;
    bool any_grounded = false;
    for (const Json& raw : fragments) {
        if (!raw.is_object()) {
            errors.add("sidecar.fragment_shape");
            continue;
        }
        closed_keys(raw,
                    {"id",
                     "stage",
                     "grounded",
                     "material_id",
                     "interior_material_id",
                     "collider",
                     "mass_g"},
                    errors);
        FractureFragment fragment;
        const std::string id = raw.value("id", std::string());
        if (!raw.contains("id") || !raw["id"].is_string() || !valid_fragment_id(id)) {
            errors.add("fracture.fragment_id");
            continue;
        }
        if (!seen_ids.insert(id).second) {
            errors.add("fracture.duplicate_fragment");
            continue;
        }
        if (!set->fragments.empty() && id < set->fragments.back().id) {
            errors.add("fracture.fragments_unsorted");
        }
        fragment.id = id;
        const std::string stage = raw.value("stage", std::string());
        if (stage == "crack") {
            fragment.stage = FragmentStageClass::Crack;
        } else if (stage == "break") {
            fragment.stage = FragmentStageClass::Break;
        } else {
            errors.add("fracture.stage");
        }
        if (!raw.contains("grounded") || !raw["grounded"].is_boolean()) {
            errors.add("fracture.grounded");
        } else {
            fragment.grounded = raw["grounded"].get<bool>();
            any_grounded = any_grounded || fragment.grounded;
        }
        fragment.material_id = raw.value("material_id", std::string());
        if (!raw.contains("material_id") || !raw["material_id"].is_string() ||
            !valid_material_id(fragment.material_id)) {
            errors.add("fracture.material_id");
        }
        if (raw.contains("interior_material_id")) {
            fragment.interior_material_id = raw["interior_material_id"].is_string()
                                                ? raw["interior_material_id"].get<std::string>()
                                                : std::string();
            if (!valid_material_id(fragment.interior_material_id)) {
                errors.add("fracture.material_id");
            }
        }
        double half[3] = {0, 0, 0};
        double center[3] = {0, 0, 0};
        const Json collider = raw.value("collider", Json());
        bool collider_ok = collider.is_object();
        if (collider_ok) {
            closed_keys(collider, {"center", "half_extents"}, errors);
            collider_ok = collider.contains("center") && collider.contains("half_extents") &&
                          vec3_in_range(collider["center"], kMaxCenter, center) &&
                          vec3_in_range(collider["half_extents"], kMaxHalfExtent, half);
            for (int i = 0; collider_ok && i < 3; ++i) {
                collider_ok = half[i] >= kMinHalfExtent;
            }
        }
        if (!collider_ok) {
            errors.add("fracture.collider");
        }
        for (int i = 0; i < 3; ++i) {
            fragment.collider_center_mm[i] = to_mm(center[i]);
            fragment.collider_half_mm[i] = to_mm(half[i]);
        }
        if (raw.contains("mass_g")) {
            const Json& m = raw["mass_g"];
            if (!m.is_number_integer() || m.get<std::int64_t>() < kMinMassG ||
                m.get<std::int64_t>() > kMaxMassG) {
                errors.add("fracture.mass");
            } else {
                fragment.mass_g = static_cast<std::uint32_t>(m.get<std::int64_t>());
            }
        } else {
            // 8 * hx * hy * hz m^3 * density kg/m^3 * 1000 g/kg, in integer millimetres.
            const double volume_m3 = 8.0 * half[0] * half[1] * half[2];
            const double grams = volume_m3 * static_cast<double>(density) * 1000.0;
            const double clamped = std::min(std::max(grams, 1.0), static_cast<double>(kMaxMassG));
            fragment.mass_g = static_cast<std::uint32_t>(clamped + 0.5);
        }
        set->fragments.push_back(std::move(fragment));
    }
    if (!any_grounded) {
        errors.add("fracture.no_grounded");
    }

    // Links.
    const Json links = sidecar.value("links", Json());
    if (!sidecar.contains("links") || !links.is_array()) {
        errors.add("sidecar.links");
    } else if (links.size() > Components::kMaxFractureLinks) {
        errors.add("fracture.too_many_links");
    } else {
        std::map<std::string, std::uint8_t> index_of;
        for (std::size_t i = 0; i < set->fragments.size(); ++i) {
            index_of[set->fragments[i].id] = static_cast<std::uint8_t>(i);
        }
        std::set<std::pair<std::string, std::string>> seen_links;
        std::pair<std::string, std::string> previous;
        bool have_previous = false;
        for (const Json& raw : links) {
            if (!raw.is_object()) {
                errors.add("sidecar.link_shape");
                continue;
            }
            closed_keys(raw, {"a", "b", "strength"}, errors);
            const std::string a = raw.value("a", std::string());
            const std::string b = raw.value("b", std::string());
            if (!index_of.count(a) || !index_of.count(b)) {
                errors.add("fracture.link_endpoint");
                continue;
            }
            if (!(a < b)) {
                errors.add("fracture.link_order");
                continue;
            }
            const Json& s = raw.contains("strength") ? raw["strength"] : Json();
            if (!s.is_number_integer() || s.get<std::int64_t>() < 1 ||
                s.get<std::int64_t>() > kMaxStrength) {
                errors.add("fracture.link_strength");
                continue;
            }
            if (!seen_links.insert({a, b}).second) {
                errors.add("fracture.duplicate_link");
                continue;
            }
            if (have_previous && std::make_pair(a, b) < previous) {
                errors.add("fracture.links_unsorted");
            }
            previous = {a, b};
            have_previous = true;
            set->links.push_back(
                {index_of[a], index_of[b], static_cast<std::uint16_t>(s.get<std::int64_t>())});
        }
    }

    // Support at rest: every fragment must reach a grounded one.
    if (result.errors.empty()) {
        const auto adjacency = set->adjacency();
        std::vector<bool> reached(set->fragments.size(), false);
        std::deque<std::uint8_t> queue;
        for (std::size_t i = 0; i < set->fragments.size(); ++i) {
            if (set->fragments[i].grounded) {
                reached[i] = true;
                queue.push_back(static_cast<std::uint8_t>(i));
            }
        }
        while (!queue.empty()) {
            const auto current = queue.front();
            queue.pop_front();
            for (const auto next : adjacency[current]) {
                if (!reached[next]) {
                    reached[next] = true;
                    queue.push_back(next);
                }
            }
        }
        if (std::find(reached.begin(), reached.end(), false) != reached.end()) {
            errors.add("fracture.unsupported_at_rest");
        }
    }

    // Carve.
    if (sidecar.contains("carve")) {
        const Json& carve = sidecar["carve"];
        const Json spheres = carve.is_object() ? carve.value("spheres", Json()) : Json();
        if (!carve.is_object() || !spheres.is_array() || spheres.empty() ||
            spheres.size() > Components::kMaxCarveSpheres) {
            errors.add("fracture.carve");
        } else {
            closed_keys(carve, {"spheres"}, errors);
            for (const Json& raw : spheres) {
                double center[3] = {0, 0, 0};
                const bool ok = raw.is_object() && raw.contains("center") &&
                                raw.contains("radius") && raw["radius"].is_number() &&
                                vec3_in_range(raw["center"], kMaxCenter, center) &&
                                raw["radius"].get<double>() >= kMinCarveRadius &&
                                raw["radius"].get<double>() <= kMaxCarveRadius;
                if (!ok) {
                    errors.add("fracture.carve");
                    continue;
                }
                closed_keys(raw, {"center", "radius"}, errors);
                FractureCarveSphere sphere;
                for (int i = 0; i < 3; ++i) {
                    sphere.center_mm[i] = to_mm(center[i]);
                }
                sphere.radius_mm = to_mm(raw["radius"].get<double>());
                set->carve.push_back(sphere);
            }
        }
    }

    // GLB cross-check last: it needs the fragment list.
    Json document;
    if (!read_glb_json(glb_bytes, document)) {
        errors.add("glb.invalid");
    } else if (!set->root.empty()) {
        check_glb(document, *set, errors);
    }

    if (result.errors.empty()) {
        set->digest = compute_digest(*set);
        result.set = std::move(set);
    }
    return result;
}

} // namespace Luminumbra::Destruction
