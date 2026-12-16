#pragma once

//  delta-vs-acked snapshot compression (the explicit next replication slice).
// The server sends a client only what CHANGED since the snapshot that client last ACKed,
// instead of a full entity set every tick -- the bandwidth win that makes 20-32+ players
// affordable (memory multiplayer-scale-testing).
//
// These are PURE functions over SnapshotMsg (no wire-format change): MakeSnapshotDelta
// diffs current vs an acked baseline -> a SnapshotMsg carrying only new/changed entities +
// removed ids; ApplySnapshotDelta reconstructs the full snapshot from (baseline + delta).
// Deltaing only against an ACKED baseline keeps it loss-tolerant: a dropped delta never
// strands the client because the server keeps deltaing against the last-acked set until a
// newer ack arrives. Entities are emitted in canonical entity_id order so encode is stable.

#include "ReplicationProtocol.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>

namespace Luminumbra::Net {

namespace ReplicationDeltaDetail {
struct IndexedEntity {
    const ReplEntityState* entity;
    std::size_t ordinal;
};

[[nodiscard]] inline std::vector<IndexedEntity>
LastEntitiesById(const std::vector<ReplEntityState>& entities) {
    std::vector<IndexedEntity> index;
    // Scratch is bounded by the participating input records, never the world set.
    index.reserve(entities.size());
    for (std::size_t ordinal = 0; ordinal < entities.size(); ++ordinal)
        index.push_back({&entities[ordinal], ordinal});
    std::sort(index.begin(), index.end(), [](const IndexedEntity& a, const IndexedEntity& b) {
        if (a.entity->entity_id != b.entity->entity_id)
            return a.entity->entity_id < b.entity->entity_id;
        return a.ordinal > b.ordinal; // keep the last input record for each id
    });
    index.erase(std::unique(index.begin(),
                            index.end(),
                            [](const IndexedEntity& a, const IndexedEntity& b) {
                                return a.entity->entity_id == b.entity->entity_id;
                            }),
                index.end());
    return index;
}

[[nodiscard]] inline auto FindEntity(const std::vector<IndexedEntity>& index, std::uint32_t id) {
    return std::lower_bound(
        index.begin(), index.end(), id, [](const IndexedEntity& entry, std::uint32_t entity_id) {
            return entry.entity->entity_id < entity_id;
        });
}
} // namespace ReplicationDeltaDetail

// Diff `current` against `baseline`: include an entity iff it is NEW or CHANGED; list the
// ids present in `baseline` but absent from `current` as removed. Header fields come from
// `current`. Pure + deterministic (id-ordered).
[[nodiscard]] inline SnapshotMsg MakeSnapshotDelta(const SnapshotMsg& baseline,
                                                   const SnapshotMsg& current) {
    const auto base = ReplicationDeltaDetail::LastEntitiesById(baseline.entities);

    SnapshotMsg delta;
    delta.server_tick = current.server_tick;
    delta.snapshot_seq = current.snapshot_seq;
    delta.acked_usercmd_tick = current.acked_usercmd_tick;
    const auto changed = [&base](const ReplEntityState& entity) {
        const auto it = ReplicationDeltaDetail::FindEntity(base, entity.entity_id);
        return it == base.end() || it->entity->entity_id != entity.entity_id ||
               !(*it->entity == entity);
    };
    std::vector<std::uint32_t> seen;
    // Membership scratch holds one id per current input record.
    seen.reserve(current.entities.size());
    std::size_t changed_count = 0;
    for (const ReplEntityState& e : current.entities) {
        seen.push_back(e.entity_id);
        if (changed(e))
            ++changed_count;
    }
    // Output storage is bounded by emitted records, not the full input snapshots.
    delta.entities.reserve(changed_count);
    for (const ReplEntityState& e : current.entities) {
        if (changed(e)) {
            delta.entities.push_back(e); // new or changed
        }
    }
    std::sort(seen.begin(), seen.end());
    std::size_t removed_count = 0;
    for (const ReplEntityState& e : baseline.entities) {
        if (!std::binary_search(seen.begin(), seen.end(), e.entity_id))
            ++removed_count;
    }
    // Include explicit removals before deduplication; check the sum before allocating.
    if (removed_count > delta.removed_ids.max_size() ||
        current.removed_ids.size() > delta.removed_ids.max_size() - removed_count)
        throw std::length_error("snapshot removal count exceeds capacity");
    delta.removed_ids.reserve(removed_count + current.removed_ids.size());
    for (const ReplEntityState& e : baseline.entities) {
        if (!std::binary_search(seen.begin(), seen.end(), e.entity_id))
            delta.removed_ids.push_back(e.entity_id);
    }
    // ALSO carry the caller-stamped despawns on `current` (explicit/pending removals -- e.g. a
    // spent transient or a disconnected client's avatar whose id is not in the acked baseline's
    // replicated set). Without this, delta mode silently drops those removals that full mode
    // delivers, leaving a stale ghost on the client. Union + dedup keeps full==delta parity.
    for (std::uint32_t id : current.removed_ids)
        delta.removed_ids.push_back(id);
    std::sort(delta.entities.begin(),
              delta.entities.end(),
              [](const ReplEntityState& a, const ReplEntityState& b) {
                  return a.entity_id < b.entity_id;
              });
    std::sort(delta.removed_ids.begin(), delta.removed_ids.end());
    delta.removed_ids.erase(std::unique(delta.removed_ids.begin(), delta.removed_ids.end()),
                            delta.removed_ids.end());
    return delta;
}

// Reconstruct the full snapshot from (baseline + delta): keep baseline entities, drop the
// delta's removed ids, then overwrite/insert the delta's entities. Header fields come from
// `delta`. Pure + deterministic (id-ordered output).
// Bound reconstructed state as well as individual delta frames. Scratch indices
// are bounded by their input record counts; retained state stays within one frame.
[[nodiscard]] inline std::optional<SnapshotMsg> TryApplySnapshotDelta(const SnapshotMsg& baseline,
                                                                      const SnapshotMsg& delta,
                                                                      std::size_t max_frame_bytes) {
    const auto base_bytes = SnapshotEncodedSize(baseline.entities.size(), 0);
    const auto overhead = SnapshotEncodedSize(0, delta.removed_ids.size());
    if (!base_bytes || *base_bytes > max_frame_bytes || !overhead || *overhead > max_frame_bytes)
        return std::nullopt;
    const auto entity_limit = (max_frame_bytes - *overhead) / 23u;
    auto base = ReplicationDeltaDetail::LastEntitiesById(baseline.entities);
    auto removed = delta.removed_ids;
    std::sort(removed.begin(), removed.end());
    base.erase(std::remove_if(base.begin(),
                              base.end(),
                              [&removed](const ReplicationDeltaDetail::IndexedEntity& entry) {
                                  return std::binary_search(
                                      removed.begin(), removed.end(), entry.entity->entity_id);
                              }),
               base.end());
    if (base.size() > entity_limit)
        return std::nullopt;
    const auto updates = ReplicationDeltaDetail::LastEntitiesById(delta.entities);
    std::size_t entity_count = base.size();
    for (const auto& entry : updates) {
        const auto existing = ReplicationDeltaDetail::FindEntity(base, entry.entity->entity_id);
        if (existing == base.end() || existing->entity->entity_id != entry.entity->entity_id) {
            // Check before incrementing or reserving, including at SIZE_MAX.
            if (entity_count >= entity_limit)
                return std::nullopt;
            ++entity_count;
        }
    }

    SnapshotMsg full;
    full.server_tick = delta.server_tick;
    full.snapshot_seq = delta.snapshot_seq;
    full.acked_usercmd_tick = delta.acked_usercmd_tick;
    // Surface this frame's despawns on the reconstructed snapshot, exactly as full-snapshot mode
    // does (ReplicationEndpoint stamps snap.removed_ids). A TRANSIENT removal -- an id never in
    // the entity set (a spent projectile, a just-joined leaver) -- has no entity to drop, so
    // removed_ids is the ONLY signal the consumer gets; dropping it here would leave a stale
    // ghost and break full==delta parity.
    full.removed_ids = delta.removed_ids;
    full.entities.reserve(entity_count);
    auto old = base.begin();
    auto update = updates.begin();
    while (old != base.end() || update != updates.end()) {
        if (update == updates.end() ||
            (old != base.end() && old->entity->entity_id < update->entity->entity_id)) {
            full.entities.push_back(*old->entity);
            ++old;
        } else {
            if (old != base.end() && old->entity->entity_id == update->entity->entity_id)
                ++old;
            full.entities.push_back(*update->entity);
            ++update;
        }
    }
    return full;
}

// In-memory callers retain the original pure reconstruction contract. Network
// admission uses TryApplySnapshotDelta with the transport's complete-frame cap.
[[nodiscard]] inline SnapshotMsg ApplySnapshotDelta(const SnapshotMsg& baseline,
                                                    const SnapshotMsg& delta) {
    return TryApplySnapshotDelta(baseline, delta, (std::numeric_limits<std::size_t>::max)())
        .value_or(SnapshotMsg{});
}

// ---------------------------------------------------------------------------
// Body deltas. Both are lossless and verified: the receiver rebuilds the
// exact full value from an acknowledged baseline, or reports that it cannot, in which
// case it keeps its previous value untouched and asks for a replacement.
// ---------------------------------------------------------------------------

// Owner state: a byte-run delta of the canonical state bytes against `baseline`. The
// result is nullopt when a delta would not be smaller than the full state, in which
// case the caller sends the full state.
[[nodiscard]] inline std::optional<BodyStateMsg>
MakeBodyStateDelta(const std::vector<std::uint8_t>& baseline,
                   std::uint32_t baseline_seq,
                   const BodyStateMsg& full) {
    if (baseline_seq == 0 || full.delta_from_seq != 0 || full.bytes.empty() ||
        full.bytes.size() > kMaxBodyOwnerStateBytes)
        return std::nullopt;
    const auto& target = full.bytes;
    std::vector<std::uint8_t> body;
    const auto put16 = [&body](std::uint16_t v) {
        body.push_back(static_cast<std::uint8_t>(v & 0xFF));
        body.push_back(static_cast<std::uint8_t>(v >> 8));
    };
    put16(static_cast<std::uint16_t>(target.size()));
    put16(0); // run count, patched below
    std::uint16_t runs = 0;
    constexpr std::size_t kMergeGap = 4;
    std::size_t i = 0;
    while (i < target.size()) {
        const bool same = i < baseline.size() && baseline[i] == target[i];
        if (same) {
            ++i;
            continue;
        }
        std::size_t end = i + 1;
        std::size_t last_diff = i;
        while (end < target.size() && end - last_diff <= kMergeGap) {
            if (end >= baseline.size() || baseline[end] != target[end])
                last_diff = end;
            ++end;
        }
        end = last_diff + 1;
        put16(static_cast<std::uint16_t>(i));
        put16(static_cast<std::uint16_t>(end - i));
        body.insert(body.end(),
                    target.begin() + static_cast<std::ptrdiff_t>(i),
                    target.begin() + static_cast<std::ptrdiff_t>(end));
        ++runs;
        i = end;
    }
    body[2] = static_cast<std::uint8_t>(runs & 0xFF);
    body[3] = static_cast<std::uint8_t>(runs >> 8);
    if (body.size() >= target.size())
        return std::nullopt;
    BodyStateMsg delta = full;
    delta.delta_from_seq = baseline_seq;
    delta.baseline_hash = BodyHash64(baseline);
    delta.bytes = std::move(body);
    return delta;
}

// Rebuilds the full canonical state, or nullopt when the baseline is not the one the
// delta was made against, a run is malformed, or the rebuilt bytes do not hash to the
// sender's value. Nothing is partially applied: the baseline is never modified.
[[nodiscard]] inline std::optional<std::vector<std::uint8_t>>
TryApplyBodyStateDelta(const std::vector<std::uint8_t>& baseline, const BodyStateMsg& delta) {
    if (delta.delta_from_seq == 0 || delta.baseline_hash != BodyHash64(baseline) ||
        delta.bytes.size() < 4)
        return std::nullopt;
    const auto& b = delta.bytes;
    const auto get16 = [&b](std::size_t at) {
        return static_cast<std::size_t>(b[at] | (b[at + 1] << 8));
    };
    const std::size_t total = get16(0);
    const std::size_t runs = get16(2);
    if (total == 0 || total > kMaxBodyOwnerStateBytes)
        return std::nullopt;
    std::vector<std::uint8_t> out(total, 0);
    std::copy_n(baseline.begin(), std::min(total, baseline.size()), out.begin());
    std::size_t at = 4;
    std::size_t floor = 0;
    for (std::size_t r = 0; r < runs; ++r) {
        if (at + 4 > b.size())
            return std::nullopt;
        const std::size_t offset = get16(at);
        const std::size_t length = get16(at + 2);
        at += 4;
        if (length == 0 || offset < floor || offset + length > total || at + length > b.size())
            return std::nullopt;
        std::copy_n(b.begin() + static_cast<std::ptrdiff_t>(at),
                    length,
                    out.begin() + static_cast<std::ptrdiff_t>(offset));
        at += length;
        floor = offset + length;
    }
    if (at != b.size() || BodyHash64(out) != delta.target_hash)
        return std::nullopt;
    return out;
}

// Remote snapshot delta of `current` against the acknowledged `baseline`. Nullopt means
// "send a replacement keyframe": the interest changed, an id was reused with a new
// generation, a current record has no parent, or the set is not well formed.
[[nodiscard]] inline std::optional<BodySnapshotMsg>
MakeBodySnapshotDelta(const BodySnapshotMsg& baseline, const BodySnapshotMsg& current) {
    if (baseline.delta_from_seq != 0 || current.delta_from_seq != 0 || baseline.snapshot_seq == 0 ||
        baseline.interest_epoch != current.interest_epoch ||
        !BodyRecordSetValid(baseline.records) || !BodyRecordSetValid(current.records))
        return std::nullopt;
    BodySnapshotMsg delta;
    delta.snapshot_seq = current.snapshot_seq;
    delta.delta_from_seq = baseline.snapshot_seq;
    delta.server_tick = current.server_tick;
    delta.interest_epoch = current.interest_epoch;
    delta.target_hash = BodyRecordSetHash(current.records);
    std::size_t b = 0;
    for (const auto& record : current.records) {
        while (b < baseline.records.size() && baseline.records[b].net_id < record.net_id) {
            delta.removed.push_back(baseline.records[b].net_id);
            ++b;
        }
        if (b < baseline.records.size() && baseline.records[b].net_id == record.net_id) {
            if (baseline.records[b].generation != record.generation)
                return std::nullopt; // an id reused for another body needs a replacement
            if (!(baseline.records[b] == record))
                delta.records.push_back(record);
            ++b;
        } else {
            delta.records.push_back(record);
        }
    }
    for (; b < baseline.records.size(); ++b)
        delta.removed.push_back(baseline.records[b].net_id);
    return delta;
}

// Rebuilds the full set, or nullopt (replacement requested, nothing applied) when the
// interest differs, the delta names an id the baseline does not hold or reuses an id
// under a new generation, a parent is missing, or the result does not hash to the
// sender's value. The baseline is never modified.
[[nodiscard]] inline std::optional<std::vector<BodyRecord>>
TryApplyBodySnapshotDelta(const std::vector<BodyRecord>& baseline,
                          std::uint32_t baseline_interest_epoch,
                          const BodySnapshotMsg& delta) {
    if (delta.delta_from_seq == 0 || delta.interest_epoch != baseline_interest_epoch ||
        !BodyRecordSetValid(baseline))
        return std::nullopt;
    std::vector<BodyRecord> out = baseline;
    const auto find = [&out](std::uint32_t id) {
        return std::lower_bound(out.begin(),
                                out.end(),
                                id,
                                [](const BodyRecord& r, std::uint32_t v) { return r.net_id < v; });
    };
    for (const auto id : delta.removed) {
        const auto it = find(id);
        if (it == out.end() || it->net_id != id)
            return std::nullopt;
        out.erase(it);
    }
    for (const auto& record : delta.records) {
        const auto it = find(record.net_id);
        if (it != out.end() && it->net_id == record.net_id) {
            if (it->generation != record.generation)
                return std::nullopt;
            *it = record;
        } else {
            out.insert(it, record);
        }
    }
    if (!BodyRecordSetValid(out) || BodyRecordSetHash(out) != delta.target_hash)
        return std::nullopt;
    return out;
}

} // namespace Luminumbra::Net
