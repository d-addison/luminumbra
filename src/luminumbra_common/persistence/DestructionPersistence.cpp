#include "persistence/DestructionPersistence.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string_view>

#include "authoring/KitJson.h"
#include "authoring/PrefabDigest.h"
#include "core/FilesystemPath.h"
#include "core/IntegerPrimitives.h"
#include "persistence/PublicationFilesystem.h"

namespace Luminumbra::Persistence {

namespace Comp = ::Luminumbra::Components;
using Json = nlohmann::json;

namespace {

void fail(std::string* error, const char* rule) {
    if (error != nullptr) {
        *error = rule;
    }
}

bool int_in(const Json& v, std::int64_t lo, std::int64_t hi, std::int64_t& out) {
    if (!v.is_number_integer()) {
        return false;
    }
    if (v.is_number_unsigned()) {
        const auto u = v.get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>(hi)) {
            return false;
        }
        out = static_cast<std::int64_t>(u);
        return out >= lo;
    }
    out = v.get<std::int64_t>();
    return out >= lo && out <= hi;
}

bool read_int(
    const Json& obj, const char* key, std::int64_t lo, std::int64_t hi, std::int64_t& out) {
    const auto it = obj.find(key);
    return it != obj.end() && int_in(*it, lo, hi, out);
}

bool read_vec(
    const Json& obj, const char* key, std::int64_t lo, std::int64_t hi, std::int32_t out[3]) {
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_array() || it->size() != 3) {
        return false;
    }
    for (std::size_t i = 0; i < 3; ++i) {
        std::int64_t v = 0;
        if (!int_in((*it)[i], lo, hi, v)) {
            return false;
        }
        out[i] = static_cast<std::int32_t>(v);
    }
    return true;
}

// ---- little-endian byte helpers ----
void put(std::vector<std::uint8_t>& b, std::uint64_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) {
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}
struct Reader {
    const std::vector<std::uint8_t>& b;
    std::size_t at = 0;
    bool ok = true;
    std::uint64_t get(int bytes) {
        if (at + static_cast<std::size_t>(bytes) > b.size()) {
            ok = false;
            return 0;
        }
        std::uint64_t v = 0;
        for (int i = 0; i < bytes; ++i) {
            v |= static_cast<std::uint64_t>(b[at + static_cast<std::size_t>(i)]) << (8 * i);
        }
        at += static_cast<std::size_t>(bytes);
        return v;
    }
    std::int32_t s32() {
        return static_cast<std::int32_t>(static_cast<std::uint32_t>(get(4)));
    }
    std::int16_t s16() {
        return static_cast<std::int16_t>(static_cast<std::uint16_t>(get(2)));
    }
};

void put_s32(std::vector<std::uint8_t>& b, std::int32_t v) {
    put(b, static_cast<std::uint32_t>(v), 4);
}
void put_s16(std::vector<std::uint8_t>& b, std::int16_t v) {
    put(b, static_cast<std::uint16_t>(v), 2);
}

constexpr std::uint8_t kRecordStage = 1;
constexpr std::uint8_t kRecordSnapshot = 2;

std::size_t snapshot_bytes(const Comp::DestructibleComponent& c, std::size_t count) {
    std::size_t size = 1 + 8 + 1 + (count + 7) / 8;
    for (std::size_t i = 0; i < count; ++i) {
        const auto s = static_cast<Comp::FragmentState>(c.fragments[i].state);
        if (s == Comp::FragmentState::Attached || s == Comp::FragmentState::Culled) {
            size += 1;
        } else {
            size += 1 + 4 + 12 + 8 + 12 + 12;
        }
    }
    return size;
}

std::uint64_t fragments_hash(const Comp::DestructibleComponent& c) {
    std::uint64_t h = Core::kFnv1a64StandardBasis;
    for (const auto& f : c.fragments) {
        std::uint8_t raw[1 + 4 + 12 + 8 + 12 + 12];
        std::size_t n = 0;
        auto add = [&](const void* p, std::size_t len) {
            std::memcpy(raw + n, p, len);
            n += len;
        };
        add(&f.state, 1);
        add(&f.release_tick, 4);
        add(f.pos_mm, 12);
        add(f.rot_q, 8);
        add(f.lin_vel_mm_s, 12);
        add(f.ang_vel_mrad_s, 12);
        h = Core::Fnv1a64(raw, n, h);
    }
    return h;
}

} // namespace

Json encode_destructible(const Comp::DestructibleComponent& c) {
    Json out = Json::object();
    out["version"] = kDestructionSaveVersion;
    out["id"] = c.stable_id;
    out["digest"] = c.fracture_digest;
    out["origin"] = Json::array({c.origin_mm[0], c.origin_mm[1], c.origin_mm[2]});
    out["yaw"] = c.yaw_quarter;
    out["ground"] = c.ground_y_mm;
    out["damage"] = c.damage;
    out["crack"] = c.crack_threshold;
    out["break"] = c.break_threshold;
    out["cut_radius"] = c.cut_radius_mm;
    out["impulse"] = c.impulse_mm_s;
    out["stage"] = c.stage;
    out["carve"] = Json::array({c.carve_state, c.carve_applied_mask, c.carve_retries});
    out["stage_tick"] = c.stage_tick;
    out["break_tick"] = c.break_tick;
    out["hit"] = Json::array({c.hit_mm[0], c.hit_mm[1], c.hit_mm[2]});
    out["dir"] = Json::array({c.hit_dir_milli[0], c.hit_dir_milli[1], c.hit_dir_milli[2]});
    out["cut"] = Json::array({c.link_cut[0], c.link_cut[1], c.link_cut[2], c.link_cut[3]});
    // Fragment records: only the populated prefix is meaningful; the set size is
    // implied by the digest and checked on load.
    std::size_t used = Comp::kMaxFracturePieces;
    while (used > 0 && c.fragments[used - 1].state == 0) {
        --used;
    }
    Json frags = Json::array();
    for (std::size_t i = 0; i < used; ++i) {
        const auto& f = c.fragments[i];
        Json rec = Json::array({f.state});
        const auto s = static_cast<Comp::FragmentState>(f.state);
        if (s != Comp::FragmentState::Attached && s != Comp::FragmentState::Culled) {
            rec.push_back(f.release_tick);
            for (int k = 0; k < 3; ++k)
                rec.push_back(f.pos_mm[k]);
            for (int k = 0; k < 4; ++k)
                rec.push_back(f.rot_q[k]);
            for (int k = 0; k < 3; ++k)
                rec.push_back(f.lin_vel_mm_s[k]);
            for (int k = 0; k < 3; ++k)
                rec.push_back(f.ang_vel_mrad_s[k]);
        }
        frags.push_back(std::move(rec));
    }
    out["frags"] = std::move(frags);
    return out;
}

bool decode_destructible(const Json& r,
                         const Destruction::FractureSet& set,
                         Comp::DestructibleComponent& out,
                         std::string* error) {
    if (!r.is_object()) {
        fail(error, "destruction.shape");
        return false;
    }
    std::int64_t v = 0;
    if (!read_int(r, "version", 0, 1u << 20, v) || v != kDestructionSaveVersion) {
        fail(error, "destruction.version");
        return false;
    }
    Comp::DestructibleComponent c;
    const std::size_t count = set.fragments.size();
    if (count == 0 || count > Comp::kMaxFracturePieces) {
        fail(error, "destruction.fracture");
        return false;
    }
    const auto id_it = r.find("id");
    const auto digest_it = r.find("digest");
    if (id_it == r.end() || !id_it->is_number_unsigned() || digest_it == r.end() ||
        !digest_it->is_number_unsigned()) {
        fail(error, "destruction.shape");
        return false;
    }
    c.stable_id = id_it->get<std::uint64_t>();
    c.fracture_digest = digest_it->get<std::uint64_t>();
    if (c.fracture_digest != set.digest) {
        fail(error, "destruction.digest");
        return false;
    }
    if (!read_vec(r, "origin", -kMaxCoordinateMm, kMaxCoordinateMm, c.origin_mm) ||
        !read_vec(r, "hit", -kMaxCoordinateMm, kMaxCoordinateMm, c.hit_mm) ||
        !read_vec(r, "dir", -100000, 100000, c.hit_dir_milli)) {
        fail(error, "destruction.range");
        return false;
    }
    std::int64_t yaw = 0, ground = 0, damage = 0, crack = 0, brk = 0, cut_radius = 0, impulse = 0,
                 stage = 0;
    std::int64_t stage_tick = 0, break_tick = 0;
    if (!read_int(r, "yaw", 0, 3, yaw) ||
        !read_int(r, "ground", -kMaxCoordinateMm, kMaxCoordinateMm, ground) ||
        !read_int(r, "damage", 0, 2147483647, damage) ||
        !read_int(r, "crack", 0, 2147483647, crack) || !read_int(r, "break", 0, 2147483647, brk) ||
        !read_int(r, "cut_radius", 1, 100000, cut_radius) ||
        !read_int(r, "impulse", 0, 100000, impulse) || !read_int(r, "stage", 0, 3, stage) ||
        !read_int(r, "stage_tick", 0, 4294967295LL, stage_tick) ||
        !read_int(r, "break_tick", 0, 4294967295LL, break_tick) || crack > brk) {
        fail(error, "destruction.range");
        return false;
    }
    c.yaw_quarter = static_cast<std::uint8_t>(yaw);
    c.ground_y_mm = static_cast<std::int32_t>(ground);
    c.damage = static_cast<std::int32_t>(damage);
    c.crack_threshold = static_cast<std::int32_t>(crack);
    c.break_threshold = static_cast<std::int32_t>(brk);
    c.cut_radius_mm = static_cast<std::int32_t>(cut_radius);
    c.impulse_mm_s = static_cast<std::int32_t>(impulse);
    c.stage = static_cast<std::uint8_t>(stage);
    c.stage_tick = static_cast<std::uint32_t>(stage_tick);
    c.break_tick = static_cast<std::uint32_t>(break_tick);

    const auto carve = r.find("carve");
    if (carve == r.end() || !carve->is_array() || carve->size() != 3) {
        fail(error, "destruction.carve");
        return false;
    }
    std::int64_t cs = 0, cm = 0, cr = 0;
    if (!int_in((*carve)[0], 0, 3, cs) || !int_in((*carve)[1], 0, 255, cm) ||
        !int_in((*carve)[2], 0, 255, cr)) {
        fail(error, "destruction.carve");
        return false;
    }
    const std::size_t spheres = set.carve.size();
    if ((spheres == 0 && (cs != 0 || cm != 0)) || (cm >> spheres) != 0 ||
        (cs == static_cast<std::int64_t>(Comp::CarveState::Applied) &&
         cm != ((1 << spheres) - 1)) ||
        (cs == static_cast<std::int64_t>(Comp::CarveState::Pending) && stage < 2) ||
        (stage < 2 && cs != 0)) {
        fail(error, "destruction.carve");
        return false;
    }
    c.carve_state = static_cast<std::uint8_t>(cs);
    c.carve_applied_mask = static_cast<std::uint8_t>(cm);
    c.carve_retries = static_cast<std::uint8_t>(cr);

    const auto cut = r.find("cut");
    if (cut == r.end() || !cut->is_array() || cut->size() != 4) {
        fail(error, "destruction.cut");
        return false;
    }
    for (std::size_t i = 0; i < 4; ++i) {
        if (!(*cut)[i].is_number_unsigned()) {
            fail(error, "destruction.cut");
            return false;
        }
        c.link_cut[i] = (*cut)[i].get<std::uint64_t>();
    }
    for (std::size_t li = set.links.size(); li < 256; ++li) {
        if ((c.link_cut[li >> 6] >> (li & 63u)) & 1u) {
            fail(error, "destruction.cut");
            return false;
        }
    }

    const auto frags = r.find("frags");
    if (frags == r.end() || !frags->is_array() || frags->size() > count) {
        fail(error, "destruction.fragments");
        return false;
    }
    for (std::size_t i = 0; i < frags->size(); ++i) {
        const Json& rec = (*frags)[i];
        std::int64_t state = 0;
        if (!rec.is_array() || rec.empty() || !int_in(rec[0], 0, 4, state)) {
            fail(error, "destruction.fragments");
            return false;
        }
        auto& f = c.fragments[i];
        f.state = static_cast<std::uint8_t>(state);
        const auto fs = static_cast<Comp::FragmentState>(state);
        const bool posed = fs != Comp::FragmentState::Attached && fs != Comp::FragmentState::Culled;
        if (rec.size() != (posed ? 15u : 1u)) {
            fail(error, "destruction.fragments");
            return false;
        }
        if (set.fragments[i].grounded && fs != Comp::FragmentState::Attached) {
            fail(error, "destruction.grounded");
            return false;
        }
        if (stage == 0 && fs != Comp::FragmentState::Attached) {
            fail(error, "destruction.stage");
            return false;
        }
        if (!posed) {
            continue;
        }
        std::int64_t tick = 0;
        if (!int_in(rec[1], 0, 4294967295LL, tick)) {
            fail(error, "destruction.range");
            return false;
        }
        f.release_tick = static_cast<std::uint32_t>(tick);
        for (std::size_t k = 0; k < 3; ++k) {
            std::int64_t x = 0;
            if (!int_in(rec[2 + k], -kMaxCoordinateMm, kMaxCoordinateMm, x)) {
                fail(error, "destruction.range");
                return false;
            }
            f.pos_mm[k] = static_cast<std::int32_t>(x);
        }
        for (std::size_t k = 0; k < 4; ++k) {
            std::int64_t x = 0;
            if (!int_in(rec[5 + k], -32767, 32767, x)) {
                fail(error, "destruction.range");
                return false;
            }
            f.rot_q[k] = static_cast<std::int16_t>(x);
        }
        for (std::size_t k = 0; k < 3; ++k) {
            std::int64_t x = 0, y = 0;
            if (!int_in(rec[9 + k], -1'000'000, 1'000'000, x) ||
                !int_in(rec[12 + k], -1'000'000, 1'000'000, y)) {
                fail(error, "destruction.range");
                return false;
            }
            f.lin_vel_mm_s[k] = static_cast<std::int32_t>(x);
            f.ang_vel_mrad_s[k] = static_cast<std::int32_t>(y);
        }
    }
    out = c;
    return true;
}

StageDelta make_stage_delta(const Comp::DestructibleComponent& c) {
    StageDelta d;
    d.stable_id = c.stable_id;
    d.stage = c.stage;
    d.carve_state = c.carve_state;
    d.carve_applied_mask = c.carve_applied_mask;
    d.damage = c.damage;
    d.stage_tick = c.stage_tick;
    d.break_tick = c.break_tick;
    for (int i = 0; i < 3; ++i) {
        d.hit_mm[i] = c.hit_mm[i];
        d.hit_dir_milli[i] =
            static_cast<std::int16_t>(std::clamp(c.hit_dir_milli[i], -32767, 32767));
    }
    for (int i = 0; i < 4; ++i) {
        d.link_cut[i] = c.link_cut[i];
    }
    return d;
}

void apply_stage_delta(Comp::DestructibleComponent& c, const StageDelta& d) {
    c.stage = d.stage;
    c.carve_state = d.carve_state;
    c.carve_applied_mask = d.carve_applied_mask;
    c.damage = d.damage;
    c.stage_tick = d.stage_tick;
    c.break_tick = d.break_tick;
    for (int i = 0; i < 3; ++i) {
        c.hit_mm[i] = d.hit_mm[i];
        c.hit_dir_milli[i] = d.hit_dir_milli[i];
    }
    for (int i = 0; i < 4; ++i) {
        c.link_cut[i] = d.link_cut[i];
    }
}

void apply_snapshot(Comp::DestructibleComponent& c, const RubbleSnapshot& s) {
    const std::size_t n = std::min<std::size_t>(s.fragments.size(), Comp::kMaxFracturePieces);
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint32_t body = c.fragments[i].runtime_body;
        c.fragments[i] = s.fragments[i];
        c.fragments[i].runtime_body = body;
    }
}

ReplicationPacket encode_replication(const std::vector<const Comp::DestructibleComponent*>& objects,
                                     ReplicationCursor& cursor,
                                     std::size_t budget,
                                     bool stages_only) {
    ReplicationPacket packet;
    std::vector<std::uint64_t> stage_hashes(objects.size());
    auto stage_hash_of = [](const Comp::DestructibleComponent& c) {
        std::vector<std::uint8_t> tmp;
        const StageDelta d = make_stage_delta(c);
        tmp.reserve(kStageDeltaBytes);
        put(tmp, d.stable_id, 8);
        put(tmp, d.stage, 1);
        put(tmp, d.carve_state, 1);
        put(tmp, d.carve_applied_mask, 1);
        put_s32(tmp, d.damage);
        put(tmp, d.stage_tick, 4);
        put(tmp, d.break_tick, 4);
        for (int i = 0; i < 3; ++i)
            put_s32(tmp, d.hit_mm[i]);
        for (int i = 0; i < 3; ++i)
            put_s16(tmp, d.hit_dir_milli[i]);
        for (int i = 0; i < 4; ++i)
            put(tmp, d.link_cut[i], 8);
        return Core::Fnv1a64(tmp.data(), tmp.size(), Core::kFnv1a64StandardBasis);
    };
    // Pass 1: stage deltas.
    for (std::size_t i = 0; i < objects.size(); ++i) {
        const auto& c = *objects[i];
        stage_hashes[i] = stage_hash_of(c);
        auto& sent = cursor.sent[c.stable_id];
        if (sent.sent_stage && sent.stage_hash == stage_hashes[i]) {
            continue;
        }
        if (packet.bytes.size() + kStageDeltaBytes > budget && !packet.bytes.empty()) {
            ++packet.deferred_records;
            continue;
        }
        const StageDelta d = make_stage_delta(c);
        put(packet.bytes, kRecordStage, 1);
        put(packet.bytes, d.stable_id, 8);
        put(packet.bytes, d.stage, 1);
        put(packet.bytes, d.carve_state, 1);
        put(packet.bytes, d.carve_applied_mask, 1);
        put_s32(packet.bytes, d.damage);
        put(packet.bytes, d.stage_tick, 4);
        put(packet.bytes, d.break_tick, 4);
        for (int k = 0; k < 3; ++k)
            put_s32(packet.bytes, d.hit_mm[k]);
        for (int k = 0; k < 3; ++k)
            put_s16(packet.bytes, d.hit_dir_milli[k]);
        for (int k = 0; k < 4; ++k)
            put(packet.bytes, d.link_cut[k], 8);
        packet.has_stages = true;
        sent.sent_stage = true;
        sent.stage_hash = stage_hashes[i];
    }
    // Do not spend a short tail on rubble while another object's stage is deferred.
    if (stages_only)
        return packet;
    const bool defer_snapshots = packet.deferred_records != 0;
    // Pass 2: snapshots for objects that have left the intact stage.
    for (std::size_t i = 0; i < objects.size(); ++i) {
        const auto& c = *objects[i];
        if (c.stage == static_cast<std::uint8_t>(Comp::DestructionStage::Intact)) {
            continue;
        }
        auto& sent = cursor.sent[c.stable_id];
        const auto fragment_hash = fragments_hash(c);
        if (sent.sent_fragments && sent.fragment_hash == fragment_hash) {
            continue;
        }
        // The stage delta must reach the peer before its snapshot does.
        if (defer_snapshots || !sent.sent_stage || sent.stage_hash != stage_hashes[i]) {
            ++packet.deferred_records;
            continue;
        }
        std::size_t used = Comp::kMaxFracturePieces;
        while (used > 0 && c.fragments[used - 1].state == 0) {
            --used;
        }
        const std::size_t size = snapshot_bytes(c, used);
        if (packet.bytes.size() + size > budget && !packet.bytes.empty()) {
            ++packet.deferred_records;
            continue;
        }
        put(packet.bytes, kRecordSnapshot, 1);
        put(packet.bytes, c.stable_id, 8);
        put(packet.bytes, used, 1);
        std::vector<std::uint8_t> bitmap((used + 7) / 8, 0);
        for (std::size_t k = 0; k < used; ++k) {
            const auto s = static_cast<Comp::FragmentState>(c.fragments[k].state);
            if (s != Comp::FragmentState::Attached && s != Comp::FragmentState::Culled) {
                bitmap[k / 8] = static_cast<std::uint8_t>(bitmap[k / 8] | (1u << (k % 8)));
            }
        }
        packet.bytes.insert(packet.bytes.end(), bitmap.begin(), bitmap.end());
        for (std::size_t k = 0; k < used; ++k) {
            const auto& f = c.fragments[k];
            put(packet.bytes, f.state, 1);
            if (!((bitmap[k / 8] >> (k % 8)) & 1u)) {
                continue;
            }
            put(packet.bytes, f.release_tick, 4);
            for (int q = 0; q < 3; ++q)
                put_s32(packet.bytes, f.pos_mm[q]);
            for (int q = 0; q < 4; ++q)
                put_s16(packet.bytes, f.rot_q[q]);
            for (int q = 0; q < 3; ++q)
                put_s32(packet.bytes, f.lin_vel_mm_s[q]);
            for (int q = 0; q < 3; ++q)
                put_s32(packet.bytes, f.ang_vel_mrad_s[q]);
        }
        sent.sent_fragments = true;
        sent.fragment_hash = fragment_hash;
    }
    return packet;
}

bool decode_replication(const std::vector<std::uint8_t>& bytes, DecodedReplication& out) {
    DecodedReplication result;
    Reader r{bytes};
    while (r.at < bytes.size()) {
        const auto kind = static_cast<std::uint8_t>(r.get(1));
        if (kind == kRecordStage) {
            StageDelta d;
            d.stable_id = r.get(8);
            d.stage = static_cast<std::uint8_t>(r.get(1));
            d.carve_state = static_cast<std::uint8_t>(r.get(1));
            d.carve_applied_mask = static_cast<std::uint8_t>(r.get(1));
            d.damage = r.s32();
            d.stage_tick = static_cast<std::uint32_t>(r.get(4));
            d.break_tick = static_cast<std::uint32_t>(r.get(4));
            for (int k = 0; k < 3; ++k)
                d.hit_mm[k] = r.s32();
            for (int k = 0; k < 3; ++k)
                d.hit_dir_milli[k] = r.s16();
            for (int k = 0; k < 4; ++k)
                d.link_cut[k] = r.get(8);
            if (!r.ok || d.stage > 3 || d.carve_state > 3) {
                return false;
            }
            result.deltas.push_back(d);
        } else if (kind == kRecordSnapshot) {
            RubbleSnapshot s;
            s.stable_id = r.get(8);
            s.fragment_count = static_cast<std::uint8_t>(r.get(1));
            if (!r.ok || s.fragment_count > Comp::kMaxFracturePieces) {
                return false;
            }
            const std::size_t n = s.fragment_count;
            std::vector<std::uint8_t> bitmap((n + 7) / 8);
            for (auto& byte : bitmap) {
                byte = static_cast<std::uint8_t>(r.get(1));
            }
            s.fragments.resize(n);
            for (std::size_t k = 0; k < n && r.ok; ++k) {
                auto& f = s.fragments[k];
                f.state = static_cast<std::uint8_t>(r.get(1));
                if (f.state > 4) {
                    return false;
                }
                const bool posed = (bitmap[k / 8] >> (k % 8)) & 1u;
                const bool expect = f.state != 0 && f.state != 4;
                if (posed != expect) {
                    return false;
                }
                if (!posed) {
                    continue;
                }
                f.release_tick = static_cast<std::uint32_t>(r.get(4));
                for (int q = 0; q < 3; ++q)
                    f.pos_mm[q] = r.s32();
                for (int q = 0; q < 4; ++q)
                    f.rot_q[q] = r.s16();
                for (int q = 0; q < 3; ++q)
                    f.lin_vel_mm_s[q] = r.s32();
                for (int q = 0; q < 3; ++q)
                    f.ang_vel_mrad_s[q] = r.s32();
            }
            if (!r.ok) {
                return false;
            }
            result.snapshots.push_back(std::move(s));
        } else {
            return false;
        }
        if (!r.ok) {
            return false;
        }
    }
    out = std::move(result);
    return true;
}

namespace {
bool kit_key_valid(std::string_view key) {
    const auto lower = [](char c) {
        return c >= 'a' && c <= 'z';
    };
    const auto digit = [](char c) {
        return c >= '0' && c <= '9';
    };
    const auto split = key.rfind("-v");
    if (key.size() > 64 || split == std::string_view::npos || split == 0 || !lower(key.front())) {
        return false;
    }
    for (const char c : key.substr(0, split)) {
        if (!lower(c) && !digit(c) && c != '_' && c != '-') {
            return false;
        }
    }
    const auto version = key.substr(split + 2);
    bool seen_digit = false;
    for (const char c : version) {
        if (c == '.' && seen_digit) {
            seen_digit = false;
        } else if (digit(c)) {
            seen_digit = true;
        } else {
            return false;
        }
    }
    return seen_digit;
}

bool pin_valid(std::string_view pin) {
    return pin.size() == 64 && pin.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

std::string read_bounded_kit_file(const std::filesystem::path& path, std::size_t limit) {
    const auto status = PublicationFilesystem::symlink_status(path);
    if (PublicationFilesystem::is_symlink(status) ||
        !PublicationFilesystem::is_regular_file(status)) {
        throw std::invalid_argument("missing, linked, nonregular or oversized " +
                                    path.filename().string());
    }
    std::ifstream input(Luminumbra::Filesystem::NativeFilePath(path), std::ios::binary);
    std::string bytes(limit + 1, '\0');
    input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    bytes.resize(static_cast<std::size_t>(input.gcount()));
    if (input.bad() || (!input.eof() && input.fail()) || bytes.size() > limit) {
        throw std::invalid_argument("unreadable " + path.filename().string());
    }
    return bytes;
}
} // namespace

bool load_installed_fractures(const std::filesystem::path& root,
                              Destruction::FractureLibrary& library,
                              std::string& error) {
    namespace fs = std::filesystem;
    constexpr std::size_t kMaxKitJsonBytes = 4u * 1024u * 1024u;
    const auto bytes = [](const std::string& text) {
        return std::span<const std::uint8_t>{reinterpret_cast<const std::uint8_t*>(text.data()),
                                             text.size()};
    };
    try {
        const auto index = root / "parts-library";
        const auto installed = root / "build" / "parts-library";
        const auto pins =
            Authoring::KitJson::Parse(read_bounded_kit_file(index / "pins.json", kMaxKitJsonBytes));
        const auto bundles = Authoring::KitJson::Parse(
            read_bounded_kit_file(index / "bundles.json", kMaxKitJsonBytes));
        Destruction::FractureLibrary staged;
        for (const auto& [key, pin] : pins.items()) {
            const auto& members = pin.at("members");
            const auto digest = bundles.at(key).at("sha256").get<std::string>();
            if (!kit_key_valid(key) || !pin_valid(digest)) {
                throw std::invalid_argument("invalid kit identity");
            }
            const auto directory = installed / key / digest;
            if (!PublicationFilesystem::exists(directory)) {
                continue;
            }
            if (PublicationFilesystem::is_symlink(installed / key) ||
                PublicationFilesystem::is_symlink(directory)) {
                throw std::invalid_argument("linked kit directory");
            }
            const auto read = [&](const std::string& name, std::size_t limit) {
                auto path = directory;
                if (name.empty() || name.size() > 255 || name.front() == '/' ||
                    name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-./") !=
                        std::string::npos) {
                    throw std::invalid_argument("invalid kit member");
                }
                for (const auto& part : fs::path(name)) {
                    path /= part;
                    if (part == ".." || part == "." || PublicationFilesystem::is_symlink(path)) {
                        throw std::invalid_argument("invalid kit member path");
                    }
                }
                auto data = read_bounded_kit_file(path, limit);
                const auto& identity = members.at(name);
                if (identity.at("size") != data.size() ||
                    identity.at("sha256") != Authoring::Detail::Sha256(bytes(data))) {
                    throw std::invalid_argument("kit member pin mismatch: " + name);
                }
                return data;
            };
            const auto manifest =
                Authoring::KitJson::Parse(read("manifest.json", kMaxKitJsonBytes));
            for (const auto& part : manifest.at("parts")) {
                if (!part.contains("prop") || !part.at("prop").contains("fracture")) {
                    continue;
                }
                const auto glb = part.at("prop").at("fracture").get<std::string>();
                if (!glb.ends_with(".glb") || manifest.at("schema") != "luminumbra.asset_kit.v2") {
                    throw std::invalid_argument("invalid fracture member");
                }
                const auto name = glb.substr(0, glb.size() - 4) + ".fracture.json";
                if (manifest.at("fracture_sidecars").at(name) != members.at(name).at("sha256") ||
                    manifest.at("glbs").at(glb) != members.at(glb).at("sha256")) {
                    throw std::invalid_argument("fracture manifest pin mismatch");
                }
                const auto sidecar = read(name, Destruction::kMaxSidecarBytes);
                const auto mesh = read(glb, Destruction::kMaxFractureGlbBytes);
                const auto loaded = Destruction::load_fracture_set(sidecar, bytes(mesh));
                if (!loaded.ok()) {
                    throw std::invalid_argument("invalid fracture set: " + name);
                }
                staged.emplace(loaded.set->digest, loaded.set);
            }
        }
        library.merge(staged);
        error.clear();
        return true;
    } catch (const std::exception& exception) {
        error = std::string("destruction.unregistered: ") + exception.what();
        return false;
    }
}

} // namespace Luminumbra::Persistence
