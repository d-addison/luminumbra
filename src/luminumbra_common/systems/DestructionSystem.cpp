#include "systems/DestructionSystem.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <deque>
#include <entt/entity/registry.hpp>
#include <map>
#include <set>
#include <utility>

#include "core/DeterministicMath.h"
#include "core/DeterministicRng.h"
#include "core/IntegerPrimitives.h"
#include "destruction/DebrisWorld.h"

namespace Luminumbra::Systems {

namespace Comp = ::Luminumbra::Components;
using Destruction::AvatarProxy;
using Destruction::ContactKind;
using Destruction::DebrisBodyState;
using Destruction::DebrisBox;
using Destruction::DebrisImpact;
using Destruction::DebrisWorld;
using Destruction::FractureSet;

namespace {

constexpr std::int64_t kWeakLinkStrength = 300; // crack cuts only links at or below this
constexpr float kGroundHalfExtentM = 24.0f;     // support slab half size around the object
constexpr std::int32_t kLostBelowGroundMm = 5000;
constexpr float kSqrtHalf = 0.70710678f;

std::uint64_t fold(std::uint64_t seed, std::uint64_t value) {
    unsigned char bytes[8];
    for (int i = 0; i < 8; ++i) {
        bytes[i] = static_cast<unsigned char>(value >> (8 * i));
    }
    return Core::Fnv1a64(bytes, sizeof(bytes), seed);
}
std::uint64_t fold_i(std::uint64_t seed, std::int64_t value) {
    return fold(seed, static_cast<std::uint64_t>(value));
}

std::int32_t sat_add(std::int32_t a, std::int32_t b) {
    const std::int64_t sum = static_cast<std::int64_t>(a) + b;
    return static_cast<std::int32_t>(std::min<std::int64_t>(sum, 2147483647));
}

std::int32_t round_i32(float v) {
    return static_cast<std::int32_t>(v >= 0.0f ? v + 0.5f : v - 0.5f);
}

// Rotate a millimetre vector about +Y by `quarter` quarter turns (exact).
void yaw_rotate(std::uint8_t quarter, const std::int32_t in[3], std::int32_t out[3]) {
    switch (quarter & 3u) {
        case 0:
            out[0] = in[0];
            out[2] = in[2];
            break;
        case 1:
            out[0] = in[2];
            out[2] = -in[0];
            break;
        case 2:
            out[0] = -in[0];
            out[2] = -in[2];
            break;
        default:
            out[0] = -in[2];
            out[2] = in[0];
            break;
    }
    out[1] = in[1];
}

void yaw_quat(std::uint8_t quarter, float q[4]) {
    switch (quarter & 3u) {
        case 0:
            q[0] = 0;
            q[1] = 0;
            q[2] = 0;
            q[3] = 1;
            break;
        case 1:
            q[0] = 0;
            q[1] = kSqrtHalf;
            q[2] = 0;
            q[3] = kSqrtHalf;
            break;
        case 2:
            q[0] = 0;
            q[1] = 1;
            q[2] = 0;
            q[3] = 0;
            break;
        default:
            q[0] = 0;
            q[1] = kSqrtHalf;
            q[2] = 0;
            q[3] = -kSqrtHalf;
            break;
    }
}

void quat_mul(const float a[4], const float b[4], float out[4]) {
    out[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    out[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    out[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    out[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}

void quantise_quat(const float q[4], std::int16_t out[4]) {
    // Canonical sign (w >= 0) so equal rotations hash equally.
    const float sign = q[3] < 0.0f ? -1.0f : 1.0f;
    for (int i = 0; i < 4; ++i) {
        out[i] = static_cast<std::int16_t>(round_i32(q[i] * sign * 32767.0f));
    }
}

void dequantise_quat(const std::int16_t q[4], float out[4]) {
    for (int i = 0; i < 4; ++i) {
        out[i] = static_cast<float>(q[i]) / 32767.0f;
    }
    const float len2 = out[0] * out[0] + out[1] * out[1] + out[2] * out[2] + out[3] * out[3];
    if (len2 > 0.0f) {
        const float inv = 1.0f / DeterministicMath::Sqrt(len2);
        for (int i = 0; i < 4; ++i) {
            out[i] *= inv;
        }
    } else {
        out[0] = out[1] = out[2] = 0.0f;
        out[3] = 1.0f;
    }
}

using Tile = std::pair<std::int32_t, std::int32_t>;

std::int32_t tile_origin(std::int32_t mm) {
    constexpr auto size = Destruction::kTerrainTileMm;
    // Floor division, including for world positions below zero.
    return (mm / size - (mm % size < 0 ? 1 : 0)) * size;
}

struct Object {
    Comp::DestructibleComponent* c = nullptr;
    const FractureSet* set = nullptr;
};

Object* find_object(std::span<Object> objects, std::uint64_t id) {
    const auto it = std::lower_bound(
        objects.begin(), objects.end(), id, [](const Object& o, std::uint64_t key) {
            return o.c->stable_id < key;
        });
    return it != objects.end() && it->c->stable_id == id ? &*it : nullptr;
}

// Conservative bounds also cover rotated, off-centre colliders.
bool overlaps_tiles(const Object& object, const std::set<Tile>& tiles) {
    if (tiles.empty()) {
        return false;
    }
    for (const auto& fragment : object.set->fragments) {
        std::int32_t rest[3];
        yaw_rotate(object.c->yaw_quarter, fragment.rest_mm, rest);
        const auto x = object.c->origin_mm[0] + rest[0];
        const auto z = object.c->origin_mm[2] + rest[2];
        std::int32_t radius = 0;
        for (int k = 0; k < 3; ++k) {
            radius += std::abs(fragment.collider_center_mm[k]) + fragment.collider_half_mm[k];
        }
        for (auto tx = tile_origin(x - radius); tx <= x + radius;
             tx += Destruction::kTerrainTileMm) {
            const auto it = tiles.lower_bound({tx, tile_origin(z - radius)});
            if (it != tiles.end() && it->first == tx && it->second <= z + radius) {
                return true;
            }
        }
    }
    return false;
}

std::int64_t dist2(const std::int32_t a[3], const std::int32_t b[3]) {
    std::int64_t sum = 0;
    for (int i = 0; i < 3; ++i) {
        const std::int64_t d = static_cast<std::int64_t>(a[i]) - b[i];
        sum += d * d;
    }
    return sum;
}

// World centre (mm) of fragment i at its rest pose. Rest rotation is ignored for
// this distance metric (documented): the collider centre is added unrotated.
void rest_centre_world(const Comp::DestructibleComponent& c,
                       const FractureSet& set,
                       std::uint32_t i,
                       std::int32_t out[3]) {
    const auto& f = set.fragments[i];
    const std::int32_t local[3] = {f.rest_mm[0] + f.collider_center_mm[0],
                                   f.rest_mm[1] + f.collider_center_mm[1],
                                   f.rest_mm[2] + f.collider_center_mm[2]};
    std::int32_t rotated[3];
    yaw_rotate(c.yaw_quarter, local, rotated);
    for (int k = 0; k < 3; ++k) {
        out[k] = c.origin_mm[k] + rotated[k];
    }
}

void rest_pose_world(const Comp::DestructibleComponent& c,
                     const FractureSet& set,
                     std::uint32_t i,
                     float pos[3],
                     float rot[4]) {
    const auto& f = set.fragments[i];
    std::int32_t rotated[3];
    yaw_rotate(c.yaw_quarter, f.rest_mm, rotated);
    for (int k = 0; k < 3; ++k) {
        pos[k] = static_cast<float>(c.origin_mm[k] + rotated[k]) * 0.001f;
    }
    float yaw[4];
    yaw_quat(c.yaw_quarter, yaw);
    quat_mul(yaw, f.rest_rot, rot);
}

bool link_is_cut(const Comp::DestructibleComponent& c, std::size_t link) {
    return (c.link_cut[link >> 6] >> (link & 63u)) & 1u;
}
void cut_link(Comp::DestructibleComponent& c, std::size_t link) {
    c.link_cut[link >> 6] |= (std::uint64_t{1} << (link & 63u));
}

DebrisBox
make_box(const FractureSet& set, std::uint32_t i, const float pos[3], const float rot[4]) {
    const auto& f = set.fragments[i];
    DebrisBox box;
    for (int k = 0; k < 3; ++k) {
        box.position[k] = pos[k];
        box.center[k] = static_cast<float>(f.collider_center_mm[k]) * 0.001f;
        box.half_extents[k] = static_cast<float>(f.collider_half_mm[k]) * 0.001f;
    }
    for (int k = 0; k < 4; ++k) {
        box.rotation[k] = rot[k];
    }
    box.mass_kg = static_cast<float>(f.mass_g) * 0.001f;
    return box;
}

} // namespace

bool initialise_destructible(Comp::DestructibleComponent& out,
                             const FractureSet& set,
                             const DestructibleSpec& spec) {
    if (set.fragments.empty() || set.fragments.size() > Comp::kMaxFracturePieces) {
        return false;
    }
    out = Comp::DestructibleComponent{};
    out.stable_id = spec.stable_id;
    out.fracture_digest = set.digest;
    for (int i = 0; i < 3; ++i) {
        out.origin_mm[i] = spec.origin_mm[i];
    }
    out.yaw_quarter = static_cast<std::uint8_t>(spec.yaw_quarter & 3u);
    out.ground_y_mm = spec.ground_y_mm;
    out.crack_threshold = spec.crack_threshold;
    out.break_threshold = std::max(spec.break_threshold, spec.crack_threshold);
    out.cut_radius_mm = std::max<std::int32_t>(spec.cut_radius_mm, 1);
    out.impulse_mm_s = std::max<std::int32_t>(spec.impulse_mm_s, 0);
    return true;
}

std::uint64_t destructible_hash(const Comp::DestructibleComponent& c) {
    std::uint64_t h = Core::kFnv1a64StandardBasis;
    h = fold(h, c.stable_id);
    h = fold(h, c.fracture_digest);
    for (int i = 0; i < 3; ++i) {
        h = fold_i(h, c.origin_mm[i]);
    }
    h = fold(h, c.yaw_quarter);
    h = fold_i(h, c.ground_y_mm);
    h = fold_i(h, c.damage);
    h = fold_i(h, c.crack_threshold);
    h = fold_i(h, c.break_threshold);
    h = fold_i(h, c.cut_radius_mm);
    h = fold_i(h, c.impulse_mm_s);
    h = fold(h, c.stage);
    h = fold(h, c.carve_state);
    h = fold(h, c.carve_applied_mask);
    h = fold(h, c.carve_retries);
    h = fold(h, c.stage_tick);
    h = fold(h, c.break_tick);
    for (int i = 0; i < 3; ++i) {
        h = fold_i(h, c.hit_mm[i]);
        h = fold_i(h, c.hit_dir_milli[i]);
    }
    for (const auto word : c.link_cut) {
        h = fold(h, word);
    }
    for (const auto& f : c.fragments) {
        h = fold(h, f.state);
        if (f.state == static_cast<std::uint8_t>(Comp::FragmentState::Attached) ||
            f.state == static_cast<std::uint8_t>(Comp::FragmentState::Culled)) {
            continue;
        }
        h = fold(h, f.release_tick);
        if (f.state == static_cast<std::uint8_t>(Comp::FragmentState::Pending)) {
            continue;
        }
        for (int i = 0; i < 3; ++i) {
            h = fold_i(h, f.pos_mm[i]);
        }
        for (int i = 0; i < 4; ++i) {
            h = fold_i(h, f.rot_q[i]);
        }
        if (f.state == static_cast<std::uint8_t>(Comp::FragmentState::Free)) {
            for (int i = 0; i < 3; ++i) {
                h = fold_i(h, f.lin_vel_mm_s[i]);
                h = fold_i(h, f.ang_vel_mrad_s[i]);
            }
        }
    }
    return h;
}

struct DestructionSystem::Impl {
    Destruction::FractureLibrary library;
    CarveHook carve_hook;
    Destruction::TerrainHeightSampler height_sampler;
    std::map<Tile, std::uint32_t> terrain;
    bool terrain_dirty = false;

    struct Capsule {
        AvatarProxy proxy;
        std::uint32_t handle = 0;
    };
    std::map<std::uint64_t, AvatarProxy> avatars;
    std::map<std::uint64_t, Capsule> capsules;
    std::vector<DamageRequest> requests;
    std::unique_ptr<DebrisWorld> world;
    std::uint32_t tick = 0;
    std::uint32_t dropped_events = 0;
    std::uint32_t unresolved = 0;
    std::uint32_t free_count = 0;
    std::vector<DestructionEvent>* events = nullptr;

    void
    emit(DestructionEventType type, const Object& o, std::uint8_t fragment, std::int32_t param) {
        if (events == nullptr) {
            return;
        }
        if (events->size() >= kMaxDestructionEvents) {
            ++dropped_events;
            return;
        }
        events->push_back({tick, type, o.c->stable_id, fragment, param});
    }

    DebrisWorld& ensure_world() {
        if (!world) {
            world = std::make_unique<DebrisWorld>();
        }
        return *world;
    }

    // Build the debris-world view of one object (first activation or after restore).
    void build_bodies(Object& o) {
        DebrisWorld& w = ensure_world();
        auto& c = *o.c;
        for (std::uint32_t i = 0; i < o.set->fragments.size(); ++i) {
            auto& r = c.fragments[i];
            r.runtime_body = 0;
            const auto state = static_cast<Comp::FragmentState>(r.state);
            if (state == Comp::FragmentState::Culled) {
                continue;
            }
            float pos[3];
            float rot[4];
            if (state == Comp::FragmentState::Attached || state == Comp::FragmentState::Pending) {
                rest_pose_world(c, *o.set, i, pos, rot);
            } else {
                for (int k = 0; k < 3; ++k) {
                    pos[k] = static_cast<float>(r.pos_mm[k]) * 0.001f;
                }
                dequantise_quat(r.rot_q, rot);
            }
            auto box = make_box(*o.set, i, pos, rot);
            box.owner = {ContactKind::Destructible, c.stable_id, static_cast<std::uint8_t>(i)};
            r.runtime_body = w.add_box(box, false);
            if (state == Comp::FragmentState::Free && r.runtime_body != 0) {
                const float lin[3] = {static_cast<float>(r.lin_vel_mm_s[0]) * 0.001f,
                                      static_cast<float>(r.lin_vel_mm_s[1]) * 0.001f,
                                      static_cast<float>(r.lin_vel_mm_s[2]) * 0.001f};
                const float ang[3] = {static_cast<float>(r.ang_vel_mrad_s[0]) * 0.001f,
                                      static_cast<float>(r.ang_vel_mrad_s[1]) * 0.001f,
                                      static_cast<float>(r.ang_vel_mrad_s[2]) * 0.001f};
                w.release(r.runtime_body, lin, ang);
            }
        }
        c.bodies_ready = true;
    }

    void ensure_bodies(Object& o) {
        if (!o.c->bodies_ready) {
            build_bodies(o);
        }
    }

    void sync_avatars() {
        std::erase_if(capsules, [&](const auto& entry) {
            const auto it = avatars.find(entry.first);
            const auto& old = entry.second.proxy;
            if (free_count == 0 || it == avatars.end() || it->second.radius_mm != old.radius_mm ||
                it->second.half_height_mm != old.half_height_mm) {
                world->remove(entry.second.handle);
                return true;
            }
            return false;
        });
        if (free_count == 0) {
            return;
        }
        for (const auto& [id, proxy] : avatars) {
            const auto it = capsules.find(id);
            if (it != capsules.end()) {
                world->move_avatar(it->second.handle, proxy);
            } else if (const auto body = world->add_avatar(proxy); body != 0) {
                capsules.emplace(id, Capsule{proxy, body});
            }
        }
    }

    std::set<Tile> active_tiles(std::span<const Object> objects) {
        std::set<Tile> tiles;
        for (const auto& o : objects) {
            auto& c = *o.c;
            if (!c.bodies_ready || c.stage_value() == Comp::DestructionStage::Intact) {
                continue;
            }
            bool active = false;
            for (const auto& r : c.fragments) {
                if (r.state != static_cast<std::uint8_t>(Comp::FragmentState::Free) ||
                    r.runtime_body == 0) {
                    continue;
                }
                active = true;
                const auto center = world->center_mm(r.runtime_body);
                // The margin covers even a 4 m half-extent box and its launch
                // step. Include the sweep for fast pieces restored in flight.
                constexpr std::int32_t margin = 12000;
                const auto x_end = center[0] + r.lin_vel_mm_s[0] / 30;
                const auto z_end = center[2] + r.lin_vel_mm_s[2] / 30;
                const auto x_start = tile_origin(std::min(center[0], x_end) - margin);
                const auto z_start = tile_origin(std::min(center[2], z_end) - margin);
                for (auto x = x_start; x <= std::max(center[0], x_end) + margin;
                     x += Destruction::kTerrainTileMm) {
                    for (auto z = z_start; z <= std::max(center[2], z_end) + margin;
                         z += Destruction::kTerrainTileMm) {
                        tiles.emplace(x, z);
                    }
                }
            }
            if (height_sampler || !active) {
                world->remove(c.runtime_ground);
                c.runtime_ground = 0;
            } else if (c.runtime_ground == 0) {
                c.runtime_ground = world->add_ground(static_cast<float>(c.ground_y_mm) * 0.001f,
                                                     static_cast<float>(c.origin_mm[0]) * 0.001f,
                                                     static_cast<float>(c.origin_mm[2]) * 0.001f,
                                                     kGroundHalfExtentM);
            }
        }
        return tiles;
    }

    void sync_terrain(const std::set<Tile>& tiles) {
        std::erase_if(terrain, [&](const auto& entry) {
            if (terrain_dirty || !tiles.contains(entry.first)) {
                world->remove(entry.second);
                return true;
            }
            return false;
        });
        terrain_dirty = false;
        if (height_sampler) {
            for (const auto& tile : tiles) {
                if (!terrain.contains(tile)) {
                    const auto handle = world->add_terrain(tile.first, tile.second, height_sampler);
                    if (handle != 0) {
                        terrain.emplace(tile, handle);
                    }
                }
            }
        }
    }

    void process_impacts(std::span<Object> objects, std::vector<DebrisImpact>& output) {
        const auto contacts = world->step();
        // At most one request per target and tick. Ties follow stable contact order.
        std::map<std::uint64_t, const DebrisImpact*> strongest;
        for (const auto& hit : contacts) {
            if (hit.target.kind != ContactKind::Destructible ||
                hit.source.stable_id == hit.target.stable_id ||
                hit.impulse_milli_ns < Destruction::kStructureDamageMilliNs) {
                continue;
            }
            const auto* target = find_object(objects, hit.target.stable_id);
            const auto* source = find_object(objects, hit.source.stable_id);
            // Damage flows only toward less damaged stages. A broken object can
            // never be a chain target, nor can a loose piece or frozen rubble.
            if (!target || !source || target->c->stage >= source->c->stage ||
                target->c->fragment_state(hit.target.fragment) != Comp::FragmentState::Attached) {
                continue;
            }
            auto& best = strongest[hit.target.stable_id];
            if (!best || best->impulse_milli_ns < hit.impulse_milli_ns) {
                best = &hit;
            }
        }
        for (const auto& hit : contacts) {
            auto event = hit;
            event.tick = tick;
            const auto damage = hit.impulse_milli_ns / 1000;
            const auto best = strongest.find(hit.target.stable_id);
            if (best != strongest.end() && best->second == &hit) {
                event.damage = damage;
                DamageRequest request;
                request.stable_id = hit.target.stable_id;
                request.amount = damage;
                std::copy(hit.position_mm.begin(), hit.position_mm.end(), request.hit_mm);
                std::copy(hit.normal_milli.begin(), hit.normal_milli.end(), request.dir_milli);
                requests.push_back(request);
            } else if (hit.target.kind == ContactKind::Avatar &&
                       hit.impulse_milli_ns >= Destruction::kAvatarDamageMilliNs) {
                event.damage = damage;
            }
            if (output.size() < kMaxDestructionEvents) {
                output.push_back(event);
            } else {
                ++dropped_events;
            }
        }
    }

    // Move every Attached non-grounded fragment lacking a path to a grounded one
    // to Pending, in waves by hop distance from the cut boundary.
    void propagate_support(Object& o) {
        auto& c = *o.c;
        const auto& set = *o.set;
        const std::size_t n = set.fragments.size();
        std::vector<std::vector<std::pair<std::uint8_t, std::size_t>>> adj(n);
        for (std::size_t li = 0; li < set.links.size(); ++li) {
            const auto& l = set.links[li];
            const bool a_att =
                c.fragments[l.a].state == static_cast<std::uint8_t>(Comp::FragmentState::Attached);
            const bool b_att =
                c.fragments[l.b].state == static_cast<std::uint8_t>(Comp::FragmentState::Attached);
            if (!a_att || !b_att) {
                continue;
            }
            adj[l.a].push_back({l.b, li});
            adj[l.b].push_back({l.a, li});
        }
        std::vector<bool> supported(n, false);
        std::deque<std::uint8_t> queue;
        for (std::size_t i = 0; i < n; ++i) {
            if (set.fragments[i].grounded) {
                supported[i] = true;
                queue.push_back(static_cast<std::uint8_t>(i));
            }
        }
        while (!queue.empty()) {
            const auto cur = queue.front();
            queue.pop_front();
            for (const auto& [next, li] : adj[cur]) {
                if (!supported[next] && !link_is_cut(c, li)) {
                    supported[next] = true;
                    queue.push_back(next);
                }
            }
        }
        // Unsupported = Attached and not supported. Wave depth: BFS over the
        // unsupported subgraph from fragments that touch a cut link.
        std::vector<int> depth(n, -1);
        for (std::size_t i = 0; i < n; ++i) {
            const bool unsupported =
                c.fragments[i].state == static_cast<std::uint8_t>(Comp::FragmentState::Attached) &&
                !supported[i];
            if (!unsupported) {
                continue;
            }
            for (const auto& [next, li] : adj[i]) {
                static_cast<void>(next);
                if (link_is_cut(c, li)) {
                    depth[i] = 0;
                    queue.push_back(static_cast<std::uint8_t>(i));
                    break;
                }
            }
        }
        // Fragments that lost every neighbour to earlier releases also start a wave.
        for (std::size_t i = 0; i < n; ++i) {
            const bool unsupported =
                c.fragments[i].state == static_cast<std::uint8_t>(Comp::FragmentState::Attached) &&
                !supported[i];
            if (unsupported && depth[i] < 0 && adj[i].empty()) {
                depth[i] = 0;
                queue.push_back(static_cast<std::uint8_t>(i));
            }
        }
        while (!queue.empty()) {
            const auto cur = queue.front();
            queue.pop_front();
            for (const auto& [next, li] : adj[cur]) {
                static_cast<void>(li);
                if (!supported[next] && depth[next] < 0) {
                    depth[next] = depth[cur] + 1;
                    queue.push_back(next);
                }
            }
        }
        for (std::size_t i = 0; i < n; ++i) {
            auto& r = c.fragments[i];
            if (r.state != static_cast<std::uint8_t>(Comp::FragmentState::Attached) ||
                supported[i]) {
                continue;
            }
            const int d = depth[i] < 0 ? 0 : depth[i];
            r.state = static_cast<std::uint8_t>(Comp::FragmentState::Pending);
            r.release_tick = tick + static_cast<std::uint32_t>(d) * Comp::kReleaseWaveTicks;
            emit(DestructionEventType::SupportLost, o, static_cast<std::uint8_t>(i), d);
        }
    }

    void force_pending(Object& o, std::uint32_t i, std::uint32_t at_tick) {
        auto& r = o.c->fragments[i];
        r.state = static_cast<std::uint8_t>(Comp::FragmentState::Pending);
        r.release_tick = at_tick;
        emit(DestructionEventType::SupportLost, o, static_cast<std::uint8_t>(i), 0);
    }

    // Cut links and force-release fragments around the hit.
    // crack: only weak links and crack-stage chips; break: everything within radius.
    void cut_around_hit(Object& o, std::int32_t radius_mm, bool crack) {
        auto& c = *o.c;
        const auto& set = *o.set;
        const std::int64_t r2 = static_cast<std::int64_t>(radius_mm) * radius_mm;
        std::vector<std::array<std::int32_t, 3>> centre(set.fragments.size());
        for (std::uint32_t i = 0; i < set.fragments.size(); ++i) {
            rest_centre_world(c, set, i, centre[i].data());
        }
        for (std::uint32_t i = 0; i < set.fragments.size(); ++i) {
            const auto& f = set.fragments[i];
            auto& r = c.fragments[i];
            if (r.state != static_cast<std::uint8_t>(Comp::FragmentState::Attached) || f.grounded) {
                continue;
            }
            if (crack && f.stage != Destruction::FragmentStageClass::Crack) {
                continue;
            }
            if (dist2(centre[i].data(), c.hit_mm) <= r2) {
                force_pending(o, i, tick);
            }
        }
        const std::int64_t half_r2 = r2 / 4;
        for (std::size_t li = 0; li < set.links.size(); ++li) {
            const auto& l = set.links[li];
            if (link_is_cut(c, li)) {
                continue;
            }
            if (crack && l.strength > kWeakLinkStrength) {
                continue;
            }
            std::int32_t mid[3];
            for (int k = 0; k < 3; ++k) {
                mid[k] = static_cast<std::int32_t>(
                    (static_cast<std::int64_t>(centre[l.a][k]) + centre[l.b][k]) / 2);
            }
            if (dist2(mid, c.hit_mm) <= (crack ? half_r2 : r2)) {
                cut_link(c, li);
            }
        }
        propagate_support(o);
    }

    void apply_damage(Object& o, const DamageRequest& req) {
        auto& c = *o.c;
        if (req.amount <= 0 ||
            c.stage == static_cast<std::uint8_t>(Comp::DestructionStage::Settled)) {
            return;
        }
        c.damage = sat_add(c.damage, req.amount);
        for (int i = 0; i < 3; ++i) {
            c.hit_mm[i] = req.hit_mm[i];
            c.hit_dir_milli[i] = req.dir_milli[i];
        }
        const bool was_broken =
            c.stage == static_cast<std::uint8_t>(Comp::DestructionStage::Broken);
        if (c.stage == static_cast<std::uint8_t>(Comp::DestructionStage::Intact) &&
            c.damage >= c.crack_threshold) {
            ensure_bodies(o);
            c.stage = static_cast<std::uint8_t>(Comp::DestructionStage::Cracked);
            c.stage_tick = tick;
            emit(DestructionEventType::Cracked, o, 0xFF, c.damage);
            cut_around_hit(o, c.cut_radius_mm, true);
        }
        if (c.stage == static_cast<std::uint8_t>(Comp::DestructionStage::Cracked) &&
            c.damage >= c.break_threshold) {
            ensure_bodies(o);
            c.stage = static_cast<std::uint8_t>(Comp::DestructionStage::Broken);
            c.stage_tick = tick;
            c.break_tick = tick;
            emit(DestructionEventType::Broken, o, 0xFF, c.damage);
            cut_around_hit(o, c.cut_radius_mm, false);
            if (!o.set->carve.empty() &&
                c.carve_state == static_cast<std::uint8_t>(Comp::CarveState::None)) {
                c.carve_state = static_cast<std::uint8_t>(Comp::CarveState::Pending);
            }
        } else if (was_broken) {
            // Overkill widens the cut: one extra millimetre of radius per point of
            // damage past the break threshold, capped at two metres.
            const std::int32_t extra = std::min<std::int32_t>(c.damage - c.break_threshold, 2000);
            cut_around_hit(o, c.cut_radius_mm + extra, false);
        }
    }

    void release_fragment(Object& o, std::uint32_t i) {
        auto& c = *o.c;
        auto& r = c.fragments[i];
        DebrisWorld& w = ensure_world();
        if (free_count >= Comp::kMaxActiveDebrisBodies) {
            // Over the active-body budget: collapse in place as static rubble.
            float pos[3];
            float rot[4];
            rest_pose_world(c, *o.set, i, pos, rot);
            for (int k = 0; k < 3; ++k) {
                r.pos_mm[k] = round_i32(pos[k] * 1000.0f);
            }
            quantise_quat(rot, r.rot_q);
            r.state = static_cast<std::uint8_t>(Comp::FragmentState::Rubble);
            r.release_tick = tick;
            emit(DestructionEventType::FragmentSettled, o, static_cast<std::uint8_t>(i), 1);
            return;
        }
        std::int32_t centre[3];
        rest_centre_world(c, *o.set, i, centre);
        float dir[3];
        float len2 = 0.0f;
        for (int k = 0; k < 3; ++k) {
            dir[k] = static_cast<float>(centre[k] - c.hit_mm[k]);
            len2 += dir[k] * dir[k];
        }
        const float dist = DeterministicMath::Sqrt(len2);
        if (dist > 1.0f) {
            for (int k = 0; k < 3; ++k) {
                dir[k] /= dist;
            }
        } else {
            dir[0] = 0.0f;
            dir[1] = 1.0f;
            dir[2] = 0.0f;
        }
        // Blend the radial direction with the hit direction.
        float blended[3];
        float blen2 = 0.0f;
        for (int k = 0; k < 3; ++k) {
            blended[k] = dir[k] + static_cast<float>(c.hit_dir_milli[k]) * 0.001f;
            blen2 += blended[k] * blended[k];
        }
        const float blen = DeterministicMath::Sqrt(blen2);
        if (blen > 1e-4f) {
            for (int k = 0; k < 3; ++k) {
                blended[k] /= blen;
            }
        } else {
            for (int k = 0; k < 3; ++k) {
                blended[k] = dir[k];
            }
        }
        auto rng = ::luminumbra::core::DeterministicRng::seeded(c.stable_id, c.break_tick, i);
        const float radius = static_cast<float>(std::max<std::int32_t>(c.cut_radius_mm, 1));
        const float speed = static_cast<float>(c.impulse_mm_s) * 0.001f * radius / (radius + dist) *
                            rng.next_range(0.9f, 1.1f);
        const float lin[3] = {blended[0] * speed, blended[1] * speed, blended[2] * speed};
        const float ang[3] = {
            rng.next_range(-2.0f, 2.0f), rng.next_range(-2.0f, 2.0f), rng.next_range(-2.0f, 2.0f)};
        w.release(r.runtime_body, lin, ang);
        r.state = static_cast<std::uint8_t>(Comp::FragmentState::Free);
        r.release_tick = tick;
        ++free_count;
        emit(DestructionEventType::FragmentReleased, o, static_cast<std::uint8_t>(i), 0);
    }

    // Copy a body's pose into the record. Returns false when the body is gone.
    bool read_back(Comp::FragmentRecord& r, DebrisBodyState& s) {
        if (!world || !world->read(r.runtime_body, s)) {
            return false;
        }
        for (int k = 0; k < 3; ++k) {
            r.pos_mm[k] = round_i32(s.position[k] * 1000.0f);
            r.lin_vel_mm_s[k] = round_i32(s.linear_velocity[k] * 1000.0f);
            r.ang_vel_mrad_s[k] = round_i32(s.angular_velocity[k] * 1000.0f);
        }
        quantise_quat(s.rotation, r.rot_q);
        return true;
    }

    void process_carve(Object& o) {
        auto& c = *o.c;
        if (c.carve_state != static_cast<std::uint8_t>(Comp::CarveState::Pending)) {
            return;
        }
        if (!carve_hook) {
            c.carve_state = static_cast<std::uint8_t>(Comp::CarveState::Refused);
            emit(DestructionEventType::CarveRefused, o, 0xFF, 0);
            return;
        }
        const auto& spheres = o.set->carve;
        const std::uint8_t full = static_cast<std::uint8_t>((1u << spheres.size()) - 1u);
        for (std::uint32_t i = 0; i < spheres.size(); ++i) {
            if ((c.carve_applied_mask >> i) & 1u) {
                continue;
            }
            std::int32_t rotated[3];
            yaw_rotate(c.yaw_quarter, spheres[i].center_mm, rotated);
            CarveRequest req;
            req.stable_id = c.stable_id;
            req.sphere_index = i;
            for (int k = 0; k < 3; ++k) {
                req.center_mm[k] = c.origin_mm[k] + rotated[k];
            }
            req.radius_mm = spheres[i].radius_mm;
            if (carve_hook(req)) {
                terrain_dirty = true;
                c.carve_applied_mask = static_cast<std::uint8_t>(c.carve_applied_mask | (1u << i));
            } else {
                ++c.carve_retries;
                break;
            }
        }
        if (c.carve_applied_mask == full) {
            c.carve_state = static_cast<std::uint8_t>(Comp::CarveState::Applied);
            emit(DestructionEventType::CarveApplied, o, 0xFF, c.carve_applied_mask);
        } else if (c.carve_retries >= Comp::kCarveRetryLimit) {
            c.carve_state = static_cast<std::uint8_t>(Comp::CarveState::Refused);
            emit(DestructionEventType::CarveRefused, o, 0xFF, 1);
        }
    }
};

DestructionSystem::DestructionSystem()
    : m_impl(std::make_unique<Impl>()) {
    m_impl->events = &m_events;
}

DestructionSystem::~DestructionSystem() = default;

std::uint64_t DestructionSystem::register_fracture(std::shared_ptr<const FractureSet> set) {
    if (!set) {
        return 0;
    }
    const auto digest = set->digest;
    m_impl->library.emplace(digest, std::move(set));
    return digest;
}

const FractureSet* DestructionSystem::find_fracture(std::uint64_t digest) const {
    const auto it = m_impl->library.find(digest);
    return it == m_impl->library.end() ? nullptr : it->second.get();
}

const Destruction::FractureLibrary& DestructionSystem::fracture_library() const {
    return m_impl->library;
}

void DestructionSystem::reset_world() {
    auto next = std::make_unique<Impl>();
    next->library = std::move(m_impl->library);
    next->carve_hook = std::move(m_impl->carve_hook);
    next->height_sampler = std::move(m_impl->height_sampler);
    next->events = &m_events;
    m_impl = std::move(next);
    clear_events();
}

void DestructionSystem::set_carve_hook(CarveHook hook) {
    m_impl->carve_hook = std::move(hook);
}

void DestructionSystem::set_terrain_height_sampler(Destruction::TerrainHeightSampler sampler) {
    m_impl->height_sampler = std::move(sampler);
    m_impl->terrain_dirty = true;
}

void DestructionSystem::set_avatar_proxies(std::span<const AvatarProxy> proxies) {
    m_impl->avatars.clear();
    for (const auto& proxy : proxies) {
        if (proxy.radius_mm > 0 && proxy.half_height_mm > 0) {
            m_impl->avatars.emplace(proxy.stable_id, proxy);
        }
    }
}

void DestructionSystem::queue_damage(const DamageRequest& request) {
    m_impl->requests.push_back(request);
}

void DestructionSystem::invalidate_view(Comp::DestructibleComponent& c) {
    if (m_impl->world) {
        for (auto& f : c.fragments) {
            m_impl->world->remove(f.runtime_body);
        }
        m_impl->world->remove(c.runtime_ground);
    }
    for (auto& f : c.fragments) {
        f.runtime_body = 0;
    }
    c.runtime_ground = 0;
    c.bodies_ready = false;
}

void DestructionSystem::clear_events() {
    m_events.clear();
    m_impacts.clear();
    m_impl->dropped_events = 0;
}

void DestructionSystem::tick(entt::registry& registry, std::uint32_t tick) {
    auto& im = *m_impl;
    if (std::as_const(registry).view<const Comp::DestructibleComponent>().empty()) {
        im.requests.clear();
        return;
    }
    auto view = registry.view<Comp::DestructibleComponent>();
    im.tick = tick;
    im.unresolved = 0;

    std::vector<Object> objects;
    for (const auto entity : view) {
        auto& c = view.get<Comp::DestructibleComponent>(entity);
        const auto it = im.library.find(c.fracture_digest);
        if (it == im.library.end() || it->second->fragments.size() > Comp::kMaxFracturePieces) {
            ++im.unresolved;
            continue;
        }
        objects.push_back({&c, it->second.get()});
    }
    std::stable_sort(objects.begin(), objects.end(), [](const Object& a, const Object& b) {
        return a.c->stable_id < b.c->stable_id;
    });

    // A. Rebuild the debris view for restored/active objects.
    im.free_count = 0;
    for (auto& o : objects) {
        for (std::uint32_t i = 0; i < o.set->fragments.size(); ++i) {
            if (o.c->fragments[i].state == static_cast<std::uint8_t>(Comp::FragmentState::Free)) {
                ++im.free_count;
            }
        }
        if (o.c->stage >= static_cast<std::uint8_t>(Comp::DestructionStage::Cracked) &&
            !o.c->bodies_ready) {
            im.build_bodies(o);
        }
    }

    // B. Damage, in (stable_id, arrival) order.
    if (!im.requests.empty()) {
        std::stable_sort(im.requests.begin(),
                         im.requests.end(),
                         [](const DamageRequest& a, const DamageRequest& b) {
                             return a.stable_id < b.stable_id;
                         });
        for (const auto& req : im.requests) {
            if (auto* object = find_object(objects, req.stable_id)) {
                im.apply_damage(*object, req);
            }
        }
        im.requests.clear();
    }

    // C. Carve (once per sphere), then releases whose wave has arrived.
    for (auto& o : objects) {
        im.process_carve(o);
        if (!o.c->bodies_ready) {
            continue;
        }
        for (std::uint32_t i = 0; i < o.set->fragments.size(); ++i) {
            auto& r = o.c->fragments[i];
            if (r.state == static_cast<std::uint8_t>(Comp::FragmentState::Pending) &&
                r.release_tick <= tick) {
                im.release_fragment(o, i);
            }
        }
    }

    if (!im.world) {
        return;
    }

    // D. Finish all carves before sampling. Nearby intact objects need collision
    // bodies even if no damage request has ever referenced them.
    const auto tiles = im.active_tiles(objects);
    im.sync_terrain(tiles);
    im.sync_avatars();
    for (auto& o : objects) {
        if (o.c->stage_value() == Comp::DestructionStage::Intact) {
            if (overlaps_tiles(o, tiles)) {
                im.ensure_bodies(o);
            } else if (o.c->bodies_ready) {
                invalidate_view(*o.c);
            }
        }
    }
    im.process_impacts(objects, m_impacts);

    // E. Read poses back, freeze settled/aged debris, drop lost pieces.
    for (auto& o : objects) {
        if (!o.c->bodies_ready) {
            continue;
        }
        auto& c = *o.c;
        bool in_flight = false;
        for (std::uint32_t i = 0; i < o.set->fragments.size(); ++i) {
            auto& r = c.fragments[i];
            const auto state = static_cast<Comp::FragmentState>(r.state);
            if (state == Comp::FragmentState::Pending) {
                in_flight = true;
                continue;
            }
            if (state != Comp::FragmentState::Free) {
                continue;
            }
            DebrisBodyState s;
            if (!im.read_back(r, s)) {
                r.state = static_cast<std::uint8_t>(Comp::FragmentState::Culled);
                r.runtime_body = 0;
                im.emit(DestructionEventType::FragmentLost, o, static_cast<std::uint8_t>(i), 0);
                continue;
            }
            const auto center = im.world->center_mm(r.runtime_body);
            const auto surface =
                im.height_sampler ? im.height_sampler(center[0], center[2]) : c.ground_y_mm;
            if (static_cast<std::int64_t>(center[1]) + kLostBelowGroundMm < surface) {
                im.world->remove(r.runtime_body);
                r.runtime_body = 0;
                r.state = static_cast<std::uint8_t>(Comp::FragmentState::Culled);
                im.emit(DestructionEventType::FragmentLost, o, static_cast<std::uint8_t>(i), 1);
                continue;
            }
            const bool aged = tick - r.release_tick >= Comp::kDebrisLifetimeTicks;
            if (s.asleep || aged) {
                im.world->freeze(r.runtime_body);
                r.state = static_cast<std::uint8_t>(Comp::FragmentState::Rubble);
                r.release_tick = tick;
                for (int k = 0; k < 3; ++k) {
                    r.lin_vel_mm_s[k] = 0;
                    r.ang_vel_mrad_s[k] = 0;
                }
                im.emit(DestructionEventType::FragmentSettled, o, static_cast<std::uint8_t>(i), 0);
            } else {
                in_flight = true;
            }
        }
        if (c.stage == static_cast<std::uint8_t>(Comp::DestructionStage::Broken) && !in_flight) {
            c.stage = static_cast<std::uint8_t>(Comp::DestructionStage::Settled);
            c.stage_tick = tick;
            if (c.runtime_ground != 0) {
                im.world->remove(c.runtime_ground);
                c.runtime_ground = 0;
            }
            im.emit(DestructionEventType::ObjectSettled, o, 0xFF, 0);
        }
    }

    // F. Rubble cap: cull the oldest-settled first, ties by (stable_id, index).
    std::uint32_t rubble = 0;
    for (auto& o : objects) {
        for (std::uint32_t i = 0; i < o.set->fragments.size(); ++i) {
            if (o.c->fragments[i].state == static_cast<std::uint8_t>(Comp::FragmentState::Rubble)) {
                ++rubble;
            }
        }
    }
    while (rubble > Comp::kMaxRubbleRecords) {
        Object* best_object = nullptr;
        std::uint32_t best_index = 0;
        for (auto& o : objects) {
            for (std::uint32_t i = 0; i < o.set->fragments.size(); ++i) {
                const auto& r = o.c->fragments[i];
                if (r.state != static_cast<std::uint8_t>(Comp::FragmentState::Rubble)) {
                    continue;
                }
                if (best_object == nullptr ||
                    r.release_tick < best_object->c->fragments[best_index].release_tick) {
                    best_object = &o;
                    best_index = i;
                }
            }
        }
        if (best_object == nullptr) {
            break;
        }
        auto& r = best_object->c->fragments[best_index];
        im.world->remove(r.runtime_body);
        r.runtime_body = 0;
        r.state = static_cast<std::uint8_t>(Comp::FragmentState::Culled);
        im.emit(DestructionEventType::RubbleCulled,
                *best_object,
                static_cast<std::uint8_t>(best_index),
                0);
        --rubble;
    }
}

std::uint64_t DestructionSystem::state_hash(const entt::registry& registry,
                                            std::uint64_t seed) const {
    auto view = registry.view<const Comp::DestructibleComponent>();
    if (view.begin() == view.end()) {
        return seed;
    }
    std::vector<std::pair<std::uint64_t, std::uint64_t>> entries;
    for (const auto entity : view) {
        const auto& c = view.get<const Comp::DestructibleComponent>(entity);
        entries.emplace_back(c.stable_id, destructible_hash(c));
    }
    std::sort(entries.begin(), entries.end());
    std::uint64_t h = fold(seed, entries.size());
    for (const auto& [id, digest] : entries) {
        h = fold(h, id);
        h = fold(h, digest);
    }
    return h;
}

DestructionStats DestructionSystem::stats(const entt::registry& registry) const {
    DestructionStats s;
    auto view = registry.view<const Comp::DestructibleComponent>();
    for (const auto entity : view) {
        const auto& c = view.get<const Comp::DestructibleComponent>(entity);
        ++s.objects;
        for (const auto& f : c.fragments) {
            if (f.state == static_cast<std::uint8_t>(Comp::FragmentState::Free)) {
                ++s.free_fragments;
            } else if (f.state == static_cast<std::uint8_t>(Comp::FragmentState::Rubble)) {
                ++s.rubble_fragments;
            }
        }
    }
    s.unresolved_objects = m_impl->unresolved;
    s.dropped_events = m_impl->dropped_events;
    s.debris_world_created = m_impl->world != nullptr;
    return s;
}

} // namespace Luminumbra::Systems
