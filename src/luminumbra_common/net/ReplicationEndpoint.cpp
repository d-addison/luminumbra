#include "ReplicationEndpoint.h"

#include "BodyPrediction.h"
#include "ReplicationDelta.h"
#include "body/BodyCodec.h"

#include <algorithm>
#include <cmath>
#include <cstdlib> // std::llabs
#include <limits>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace Luminumbra::Net {

namespace {

// A non-owning range for generated sources. Production broadcasts instantiate
// BroadcastSnapshotEntities with std::vector and iterate its entities directly.
struct GeneratedEntities {
    std::size_t count;
    const std::function<const ReplEntityState&(std::size_t)>& read;

    struct Iterator {
        const GeneratedEntities* source;
        std::size_t index;

        const ReplEntityState& operator*() const {
            return source->read(index);
        }
        Iterator& operator++() {
            ++index;
            return *this;
        }
        bool operator!=(const Iterator& other) const {
            return index != other.index;
        }
    };

    Iterator begin() const {
        return {this, 0};
    }
    Iterator end() const {
        return {this, count};
    }
    std::size_t size() const {
        return count;
    }
};

std::vector<std::uint8_t> EncodeEntityRange(const SnapshotMsg& snapshot,
                                            const std::vector<ReplEntityState>& entities) {
    return EncodeSnapshot(snapshot, entities);
}

std::vector<std::uint8_t> EncodeEntityRange(const SnapshotMsg& snapshot,
                                            const GeneratedEntities& entities) {
    return EncodeSnapshot(snapshot, entities.count, entities.read);
}

} // namespace

void ReplicationServer::AddClient(std::uint32_t client_id, ILockstepTransport* transport) {
    ClientLink link;
    link.transport = transport;
    m_clients[client_id] = link;
}

void ReplicationServer::RemoveClient(std::uint32_t client_id) {
    m_clients.erase(client_id);
}

std::vector<std::uint32_t> ReplicationServer::PruneDisconnectedClients() {
    FrameReceiveBudget work;
    std::vector<std::uint32_t> removed;
    for (auto it = m_clients.begin(); it != m_clients.end();) {
        if (it->second.transport &&
            (it->second.close_pending || !it->second.transport->IsPeerConnected()) &&
            CloseClientTransport(it->second, work)) {
            removed.push_back(it->first);
            //  polish: PRUNE-INTO-TICK. Enqueue the leaver's avatar id (id ==
            // client_id) so the very next BroadcastSnapshot folds it into removed_ids
            // and tells surviving clients to despawn the ghost -- in the same tick the
            // disconnect was detected, repeated for unreliable-delivery robustness.
            m_pending_removed_ids[it->first] = kRemovalRepeatBroadcasts;
            it = m_clients.erase(it);
        } else {
            ++it;
        }
    }
    return removed;
}

void ReplicationServer::BroadcastSnapshot(std::uint64_t server_tick,
                                          const std::vector<ReplEntityState>& entities,
                                          const std::vector<std::uint32_t>& removed_ids) {
    BroadcastSnapshotEntities(server_tick, entities, removed_ids);
}

void ReplicationServer::BroadcastSnapshot(
    std::uint64_t server_tick,
    std::size_t entity_count,
    const std::function<const ReplEntityState&(std::size_t)>& read_entity,
    const std::vector<std::uint32_t>& removed_ids) {
    BroadcastSnapshotEntities(
        server_tick, GeneratedEntities{entity_count, read_entity}, removed_ids);
}

template<typename EntityRange>
void ReplicationServer::BroadcastSnapshotEntities(std::uint64_t server_tick,
                                                  const EntityRange& entities,
                                                  const std::vector<std::uint32_t>& removed_ids) {
    FrameReceiveBudget work;
    m_last_broadcast_total_bytes = 0;
    m_last_broadcast_max_client_bytes = 0;
    m_disconnected_this_broadcast.clear();
    // Clients disconnected by send failures or the backpressure policy. Collected
    // in-loop (so the broadcast iterator stays valid) and erased after the loop.
    std::vector<std::uint32_t> to_disconnect;

    //  polish: PRUNE-INTO-TICK. Merge the caller's explicit despawns (e.g. a
    // spent arrow) with the pending leaver despawns enqueued by
    // PruneDisconnectedClients, deduped + sorted for a deterministic wire order.
    std::vector<std::uint32_t> merged_removed;
    {
        std::set<std::uint32_t> ids(removed_ids.begin(), removed_ids.end());
        for (const auto& [id, count] : m_pending_removed_ids) {
            if (count > 0)
                ids.insert(id);
        }
        merged_removed.assign(ids.begin(), ids.end()); // std::set -> sorted ascending
    }

    //  polish: CHUNK-INDEX AOI. Bucket every entity by its horizontal (X/Z)
    // streaming chunk ONCE, so each client's scope is a cheap neighbourhood gather
    // instead of an all-entities distance scan. floor-divide handles negative
    // coordinates so chunk boundaries are stable across the origin.
    const bool chunk_aoi = m_aoi_chunk_radius >= 0 && m_aoi_chunk_size_mm > 0;
    auto chunk_idx = [](std::int64_t v, std::int64_t cs) -> std::int64_t {
        return (v >= 0) ? (v / cs) : -((-v + cs - 1) / cs);
    };
    std::map<std::pair<std::int64_t, std::int64_t>, std::vector<const ReplEntityState*>> buckets;
    if (chunk_aoi) {
        for (const ReplEntityState& e : entities) {
            const std::pair<std::int64_t, std::int64_t> key{
                chunk_idx(e.px_mm, m_aoi_chunk_size_mm), chunk_idx(e.pz_mm, m_aoi_chunk_size_mm)};
            buckets[key].push_back(&e);
        }
    }

    for (auto& [client_id, link] : m_clients) {
        if (!link.transport)
            continue;
        if (link.close_pending) {
            if (CloseClientTransport(link, work))
                to_disconnect.push_back(client_id);
            continue;
        }

        // Capture a plain copy: the analyzer cannot track structured bindings captured by lambdas.
        const auto link_id = client_id;
        const auto flush_outbound = [&] {
            while (!link.outbound.empty()) {
                const bool oversized =
                    link.outbound.front().size() >
                    std::min(kMaxFramePayloadBytes, link.transport->MaxFramePayloadBytes());
                if (oversized ||
                    !link.transport->SendFrame(link.outbound.front(), FrameDelivery::Unreliable)) {
                    // Retry temporary backpressure, but never retain an unsendable frame.
                    DrainClientInbound(link, work);
                    if (oversized || !link.transport->IsPeerConnected()) {
                        if (CloseClientTransport(link, work))
                            to_disconnect.push_back(link_id);
                    }
                    return;
                }
                link.outbound.pop_front();
            }
        };

        // OUTBOUND BACKPRESSURE POLICY (default-OFF -> this whole block is
        // skipped and the send path below is byte-identical to the pre-policy code). Assess the
        // client's LIVE queue depth BEFORE producing anything: a backed-up client is escalated
        // (throttle -> keyframe -> disconnect) instead of having another frame piled on. backed_up
        // latches at the high-water mark and clears only once the queue fully drains (hysteresis).
        bool force_keyframe = false;
        if (m_backpressure_policy) {
            const std::uint32_t depth = static_cast<std::uint32_t>(link.outbound.size());
            if (!link.backed_up && depth >= kThrottleHighWaterMark) {
                link.backed_up = true;
                link.over_hwm_streak = 0;
            } else if (link.backed_up && depth <= kBackpressureLowWaterMark) {
                link.backed_up = false;
                link.over_hwm_streak = 0;
            }
            if (link.backed_up) {
                ++link.over_hwm_streak;
                if (link.over_hwm_streak >= kDisconnectDeadlineStreak) {
                    // (3) DISCONNECT the hopeless: never drained past the deadline. Signal the peer
                    // (Close) and mark for server-side removal after the loop. On loopback the
                    // server's own IsPeerConnected would stay true, so the POLICY -- not
                    // PruneDisconnectedClients -- owns this drop.
                    if (CloseClientTransport(link, work))
                        to_disconnect.push_back(client_id);
                    continue;
                }
                if (link.over_hwm_streak == kKeyframeResyncStreak) {
                    // (2) DROP TO KEYFRAME: discard the piled (undeliverable) delta backlog -- it
                    // is superseded by a single full resync frame -- and fall through to build that
                    // frame as a FULL snapshot (force_keyframe below).
                    link.dropped_frames += link.outbound.size();
                    link.outbound.clear();
                    force_keyframe = true;
                } else {
                    // (1) THROTTLE: skip producing a new snapshot to space this client's cadence;
                    // still try to drain what is queued. Freezing next_snapshot_seq here (nothing
                    // was sent) is deliberate -- SnapshotAge must not climb on frames we withheld.
                    ++link.throttled_frames;
                    flush_outbound();
                    const std::uint32_t d = static_cast<std::uint32_t>(link.outbound.size());
                    if (d > link.peak_queue_depth)
                        link.peak_queue_depth = d;
                    continue;
                }
            }
        }

        SnapshotMsg snap;
        bool borrowed_entities = false;
        snap.server_tick = server_tick;
        snap.snapshot_seq = link.next_snapshot_seq++;
        snap.acked_usercmd_tick = link.inbound.has_command() ? link.inbound.latest().tick : 0u;

        // Locate this client's own avatar (entity_id == client_id) -- the AOI centre;
        // it is ALWAYS included even if scoping would exclude it.
        const ReplEntityState* center = nullptr;
        for (const ReplEntityState& e : entities) {
            if (e.entity_id == client_id) {
                center = &e;
                break;
            }
        }

        if (center != nullptr && chunk_aoi) {
            // Gather the (2r+1)^2 chunk neighbourhood of the centre, then sort by
            // entity_id to reproduce the canonical (network-id) wire order.
            const std::int64_t ccx = chunk_idx(center->px_mm, m_aoi_chunk_size_mm);
            const std::int64_t ccz = chunk_idx(center->pz_mm, m_aoi_chunk_size_mm);
            const int r = m_aoi_chunk_radius;
            std::vector<const ReplEntityState*> gathered;
            for (int dx = -r; dx <= r; ++dx) {
                for (int dz = -r; dz <= r; ++dz) {
                    const auto it = buckets.find({ccx + dx, ccz + dz});
                    if (it == buckets.end())
                        continue;
                    for (const ReplEntityState* p : it->second)
                        gathered.push_back(p);
                }
            }
            std::sort(gathered.begin(),
                      gathered.end(),
                      [](const ReplEntityState* a, const ReplEntityState* b) {
                          return a->entity_id < b->entity_id;
                      });
            snap.entities.reserve(gathered.size());
            for (const ReplEntityState* p : gathered)
                snap.entities.push_back(*p);
        } else if (center != nullptr && m_aoi_radius_mm > 0) {
            //  mm-radius AOI. Box-cull before the squared compare to keep
            // the int64 distance math overflow-safe at large world coordinates.
            const std::int64_t rr = m_aoi_radius_mm;
            const std::int64_t r2 = rr * rr;
            for (const ReplEntityState& e : entities) {
                const bool is_self = e.entity_id == client_id;
                const std::int64_t dx = static_cast<std::int64_t>(e.px_mm) - center->px_mm;
                const std::int64_t dy = static_cast<std::int64_t>(e.py_mm) - center->py_mm;
                const std::int64_t dz = static_cast<std::int64_t>(e.pz_mm) - center->pz_mm;
                if (is_self || (std::llabs(dx) <= rr && std::llabs(dy) <= rr &&
                                std::llabs(dz) <= rr && dx * dx + dy * dy + dz * dz <= r2)) {
                    snap.entities.push_back(e);
                }
            }
        } else {
            // Without a retained delta baseline, the encoder can read the caller's
            // full set directly for the duration of this synchronous broadcast.
            if (m_delta) {
                snap.entities.reserve(entities.size());
                for (const ReplEntityState& e : entities)
                    snap.entities.push_back(e);
            } else {
                borrowed_entities = true;
            }
        }
        snap.removed_ids = merged_removed;

        //  ack-driven delta-vs-acked compression. `snap` is this client's
        // FULL post-AOI set at this seq. In delta mode we send only what changed since
        // the baseline the client last ACKed (MakeSnapshotDelta auto-derives removed_ids
        // from the baseline diff, so despawns ride along); the FULL set is retained as
        // the next baseline. With no usable acked baseline yet we send a full snapshot
        // (delta_from_seq == 0). Off -> wire-identical to .
        SnapshotMsg outgoing;
        if (force_keyframe) {
            // forced FULL keyframe (delta_from_seq==0) resyncs a persistently-behind
            // client -- a standalone frame it can apply without any baseline. Retain it as the new
            // delta baseline so normal delta-vs-acked resumes once the client catches up.
            outgoing = snap;
            outgoing.delta_from_seq = 0;
            if (m_delta) {
                link.sent_history[snap.snapshot_seq] = snap;
                while (link.sent_history.size() > kServerHistoryCap) {
                    link.sent_history.erase(link.sent_history.begin());
                }
            }
            ++link.forced_keyframes;
        } else if (m_delta) {
            const std::uint32_t acked = link.inbound.acked_snapshot_seq();
            const auto base_it =
                (acked != 0) ? link.sent_history.find(acked) : link.sent_history.end();
            if (base_it != link.sent_history.end()) {
                outgoing = MakeSnapshotDelta(base_it->second, snap); // header from snap
                outgoing.delta_from_seq = acked;
            } else {
                outgoing = snap; // no baseline the client can apply -> full
                outgoing.delta_from_seq = 0;
            }
            link.sent_history[snap.snapshot_seq] = snap;
            for (auto it = link.sent_history.begin(); it != link.sent_history.end();) {
                if (it->first < acked)
                    it = link.sent_history.erase(it);
                else
                    ++it;
            }
            while (link.sent_history.size() > kServerHistoryCap) {
                link.sent_history.erase(link.sent_history.begin());
            }
        } else {
            outgoing = std::move(snap); // full-snapshot mode needs no retained baseline
        }

        // State snapshots are UNRELIABLE: a dropped one is superseded by the next
        // (most-recent-wins). Over Steam this maps to k_nSteamNetworkingSend_Unreliable.
        // route the produced frame through this client's OUTBOUND queue
        // (the backpressure substrate), then flush as far as the transport accepts. A
        // connected loopback/TCP peer accepts immediately, so the queue drains fully and
        // the wire bytes are byte-identical to the prior direct-send path; temporary
        // backpressure leaves frames buffered -> outbound.size is the live queue-depth
        // metric. Oversized frames and lost peers disconnect. On overflow drop the OLDEST
        // (unreliable / most-recent-wins) and count it.
        const auto frame_size =
            SnapshotEncodedSize(borrowed_entities ? entities.size() : outgoing.entities.size(),
                                outgoing.removed_ids.size());
        const auto reported_size = frame_size.value_or(std::numeric_limits<std::size_t>::max());
        // Saturate telemetry rather than overflowing even when sizing refused a frame.
        m_last_broadcast_total_bytes += std::min(
            reported_size, std::numeric_limits<std::size_t>::max() - m_last_broadcast_total_bytes);
        if (reported_size > m_last_broadcast_max_client_bytes) {
            m_last_broadcast_max_client_bytes = reported_size;
        }
        if (reported_size >
            std::min(kMaxFramePayloadBytes, link.transport->MaxFramePayloadBytes())) {
            if (CloseClientTransport(link, work))
                to_disconnect.push_back(client_id);
            continue;
        }
        std::vector<std::uint8_t> frame =
            borrowed_entities ? EncodeEntityRange(outgoing, entities) : EncodeSnapshot(outgoing);
        if (frame.empty()) {
            if (CloseClientTransport(link, work))
                to_disconnect.push_back(client_id);
            continue;
        }
        link.outbound.push_back(std::move(frame));
        while (link.outbound.size() > kOutboundQueueCap) {
            link.outbound.pop_front();
            ++link.dropped_frames;
        }
        flush_outbound();
        const std::uint32_t depth = static_cast<std::uint32_t>(link.outbound.size());
        if (depth > link.peak_queue_depth)
            link.peak_queue_depth = depth;
    }

    // Decay the pending despawns: each was just sent to every surviving client this
    // broadcast; drop the repeat count and erase exhausted ids. Repeating across a
    // few unreliable snapshots makes a dropped despawn vanishingly unlikely.
    for (auto it = m_pending_removed_ids.begin(); it != m_pending_removed_ids.end();) {
        if (--it->second <= 0) {
            it = m_pending_removed_ids.erase(it);
        } else {
            ++it;
        }
    }

    // Finalize disconnects AFTER the decay pass, so a freshly-dropped
    // client's avatar-despawn gets the FULL kRemovalRepeatBroadcasts repeats (not decremented
    // this tick). Removing the client here (not in-loop) kept the broadcast iterator valid; the
    // caller reads DisconnectedClientsLastBroadcast to free the player's server-side state.
    for (std::uint32_t id : to_disconnect) {
        m_pending_removed_ids[id] = kRemovalRepeatBroadcasts;
        m_disconnected_this_broadcast.push_back(id);
        m_clients.erase(id);
    }
}

void ReplicationServer::PumpInbound() {
    FrameReceiveBudget work;
    auto it =
        m_last_inbound_client ? m_clients.upper_bound(*m_last_inbound_client) : m_clients.begin();
    // Rotate the starting link so a continuously refilling peer cannot starve
    // another client's commands. At most one visit per registered link per call.
    for (std::size_t remaining = m_clients.size(); remaining != 0 && work.CanPoll(); --remaining) {
        if (it == m_clients.end())
            it = m_clients.begin();
        auto& link = it->second;
        m_last_inbound_client = it->first;
        if (link.close_pending)
            CloseClientTransport(link, work);
        else {
            DrainClientInbound(link, work);
            FlushBody(link); // edge refusals found at admission, and any queued results
        }
        ++it;
    }
}

bool ReplicationServer::DrainClientInbound(ClientLink& link, FrameReceiveBudget& work) {
    if (!link.transport || link.closed)
        return true;
    std::vector<std::uint8_t> frame;
    while (work.CanPoll()) {
        FrameDelivery delivery = FrameDelivery::Reliable;
        const auto result =
            link.transport->TryReceiveFrameWithDeliveryBounded(frame, delivery, work);
        if (result != FrameReceiveResult::Frame)
            return result == FrameReceiveResult::Empty;
        if (frame.size() >
            std::min(kMaxFramePayloadBytes, link.transport->MaxReceiveFramePayloadBytes()))
            continue;
        ReplMessageType type;
        if (!PeekReplMessageType(frame, type))
            continue;
        if (type == ReplMessageType::Usercmd) {
            UsercmdMsg cmd;
            if (DecodeUsercmd(frame, cmd))
                link.inbound.Receive(cmd);
        } else if (type == ReplMessageType::Ack) {
            AckMsg ack;
            if (DecodeAck(frame, ack))
                link.inbound.ApplyAck(ack);
        } else if (type == ReplMessageType::ContainerAck) {
            std::vector<std::uint8_t> payload;
            Containers::ContainerAckMsg ack;
            if (DecodeContainerFrame(frame, ReplMessageType::ContainerAck, payload) &&
                Containers::DecodeContainerAck(payload, ack))
                Containers::ApplyContainerAck(link.container_acked, ack);
        } else if (type == ReplMessageType::TraceAck) {
            std::vector<std::uint8_t> payload;
            world::TraceAckMsg ack;
            if (DecodeTraceFrame(frame, ReplMessageType::TraceAck, payload) &&
                world::DecodeTraceAck(payload, ack))
                world::ApplyTraceAck(link.trace_acked, ack);
        } else if (IsBodyReplMessageType(type)) {
            DrainBodyFrame(link, type, frame, delivery);
        }
        // Snapshot frames are server->client only; ignore if echoed back.
    }
    return false; // A quota yield is not an empty receive source.
}

void ReplicationServer::DrainBodyFrame(ClientLink& link,
                                       ReplMessageType type,
                                       const std::vector<std::uint8_t>& frame,
                                       FrameDelivery delivery) {
    // Only a registered body client, and only on the tag's own delivery class.
    if (!link.body || BodyTagIsReliable(type) != (delivery == FrameDelivery::Reliable))
        return;
    if (type == ReplMessageType::BodyCommand) {
        (void)link.body->OnCommandFrame(frame);
    } else if (type == ReplMessageType::BodyAck) {
        // Only state and snapshot acknowledgements come from a client.
        BodyAckMsg ack;
        if (DecodeBodyAck(frame, ack) && ack.kind != BodyAckKind::Consumed && link.body_out)
            link.body_out->OnAck(ack);
    }
    // The rest are server->client only.
}

void ReplicationServer::FlushBody(ClientLink& link) {
    if (!link.body || !link.transport || link.closed)
        return;
    for (auto& result : link.body->TakeResults())
        link.body_reliable.push_back(std::move(result));
    // Reliable results keep their order and stay queued until the transport takes them.
    while (!link.body_reliable.empty()) {
        if (!link.transport->SendFrame(link.body_reliable.front(), FrameDelivery::Reliable))
            break;
        link.body_reliable.pop_front();
    }
    // The acknowledgement is superseded by the next one, so a refused send is dropped.
    if (const auto ack = link.body->TakeConsumptionAck())
        (void)link.transport->SendFrame(*ack, FrameDelivery::Unreliable);
}

bool ReplicationServer::AddBodyClient(std::uint32_t client_id, const BodyInboxConfig& config) {
    const auto it = m_clients.find(client_id);
    if (it == m_clients.end() || it->second.body)
        return false;
    it->second.body = std::make_shared<BodyCommandInbox>(config);
    it->second.body_out = std::make_shared<BodyReplicationOut>();
    return true;
}

const BodyReplicationOut* ReplicationServer::BodyOut(std::uint32_t client_id) const {
    const auto it = m_clients.find(client_id);
    return it == m_clients.end() ? nullptr : it->second.body_out.get();
}

ReplicationServer::BodySend
ReplicationServer::SendBodyControl(std::uint32_t client_id,
                                   BodyControlKind kind,
                                   std::uint64_t controlled_key,
                                   const std::vector<std::uint8_t>& payload) {
    const auto it = m_clients.find(client_id);
    if (it == m_clients.end() || !it->second.body || !it->second.body_out || !it->second.transport)
        return BodySend::NotBodyClient;
    ClientLink& link = it->second;
    if (controlled_key == 0 || payload.size() > kMaxBodyControlPayloadBytes ||
        (kind != BodyControlKind::Setup && kind != BodyControlKind::Effect))
        return BodySend::Refused;
    if (kind == BodyControlKind::Effect && link.body_controlled_key == 0)
        return BodySend::NoControl;
    const auto epoch = link.body->ledger().state().control_epoch;
    if (kind == BodyControlKind::Setup) {
        link.body_controlled_key = controlled_key;
        link.body_out->BeginControl(epoch);
    }
    const auto ident = link.body_out->ids().Acquire(link.body_controlled_key);
    BodyControlMsg message;
    message.message_sequence = link.body->ReserveReliableSequence();
    message.control_epoch = epoch;
    message.kind = kind;
    message.net_id = ident.net_id;
    message.generation = ident.generation;
    message.payload = payload;
    auto frame = EncodeBodyControl(message);
    if (frame.empty())
        return BodySend::Refused;
    link.body_reliable.push_back(std::move(frame));
    FlushBody(link);
    return link.body_reliable.empty() ? BodySend::Sent : BodySend::TransportBusy;
}

ReplicationServer::BodySend
ReplicationServer::SendBodyState(std::uint32_t client_id,
                                 const std::vector<std::uint8_t>& canonical,
                                 std::uint64_t server_tick) {
    const auto it = m_clients.find(client_id);
    if (it == m_clients.end() || !it->second.body || !it->second.body_out || !it->second.transport)
        return BodySend::NotBodyClient;
    ClientLink& link = it->second;
    if (link.body_controlled_key == 0)
        return BodySend::NoControl;
    const auto ident = link.body_out->ids().Find(link.body_controlled_key);
    if (!ident)
        return BodySend::NoControl;
    const auto frame = link.body_out->MakeState(canonical,
                                                server_tick,
                                                link.body->consumed_tick(),
                                                link.body->ledger().state().control_epoch,
                                                *ident);
    if (frame.empty())
        return BodySend::Refused;
    return link.transport->SendFrame(frame, FrameDelivery::Unreliable) ? BodySend::Sent
                                                                       : BodySend::TransportBusy;
}

ReplicationServer::BodyBroadcastStats
ReplicationServer::BroadcastBodySnapshots(std::uint64_t server_tick,
                                          const std::vector<BodyInterestCandidate>& candidates,
                                          std::int64_t radius_mm) {
    BodyBroadcastStats stats;
    m_last_broadcast_total_bytes = 0;
    m_last_broadcast_max_client_bytes = 0;
    for (auto& [id, link] : m_clients) {
        (void)id;
        if (!link.body || !link.body_out || !link.transport || link.closed ||
            link.body_controlled_key == 0) {
            ++stats.skipped;
            continue;
        }
        BodyInterestRequest request;
        request.controlled_key = link.body_controlled_key;
        request.radius_mm = radius_mm;
        const auto chosen = SelectBodyInterest(candidates, request);
        if (!chosen) {
            ++stats.refused; // the controlled group does not fit a page: never truncated
            continue;
        }
        const auto records = BuildBodyRecords(link.body_out->ids(), candidates, *chosen);
        const auto frame = records.empty() ? std::vector<std::uint8_t>{}
                                           : link.body_out->MakeSnapshot(records, server_tick);
        if (frame.empty()) {
            ++stats.refused;
            continue;
        }
        m_last_broadcast_total_bytes += frame.size();
        m_last_broadcast_max_client_bytes =
            std::max(m_last_broadcast_max_client_bytes, frame.size());
        if (link.transport->SendFrame(frame, FrameDelivery::Unreliable))
            ++stats.sent;
        else
            ++stats.skipped;
    }
    return stats;
}

BodyCommandInbox* ReplicationServer::BodyInbox(std::uint32_t client_id) {
    const auto it = m_clients.find(client_id);
    return it == m_clients.end() ? nullptr : it->second.body.get();
}

bool ReplicationServer::CommitBodyTick(std::uint32_t client_id, body::ResolvedTick&& resolved) {
    const auto it = m_clients.find(client_id);
    if (it == m_clients.end() || !it->second.body)
        return false;
    if (!it->second.body->Commit(std::move(resolved)))
        return false;
    FlushBody(it->second);
    return true;
}

bool ReplicationServer::CloseClientTransport(ClientLink& link, FrameReceiveBudget& work) {
    link.close_pending = true;
    if (link.closed)
        return true;
    // Keep the link and its message storage until commands/ACKs finish draining.
    if (!DrainClientInbound(link, work))
        return false;
    link.transport->Close();
    link.closed = true;
    return true;
}

const UsercmdMsg* ReplicationServer::LatestUsercmd(std::uint32_t client_id) const {
    const auto it = m_clients.find(client_id);
    if (it == m_clients.end() || !it->second.inbound.has_command())
        return nullptr;
    return &it->second.inbound.latest();
}

std::size_t ReplicationServer::BroadcastDestruction(const entt::registry& registry,
                                                    std::size_t budget) {
    if (m_clients.empty() || budget <= kDestructionHeaderBytes)
        return 0;
    const auto objects = Persistence::sorted_destructibles(registry);
    std::size_t sent = 0;
    for (auto& entry : m_clients) {
        auto& link = entry.second;
        if (!link.transport || link.close_pending || link.closed)
            continue;
        const auto limit = std::min(budget, link.transport->MaxFramePayloadBytes());
        if (limit <= kDestructionHeaderBytes)
            continue;
        const auto capacity = std::min(limit - kDestructionHeaderBytes, kMaxDestructionPacketBytes);
        auto& pending = link.destruction_pending;
        auto& offset = link.destruction_offset;
        if (pending.empty()) {
            // The cursor advances into a retained queue. A refused send leaves the
            // exact same bytes at the front for the next broadcast.
            auto packet =
                Persistence::encode_replication(objects, link.destruction_cursor, capacity);
            link.destruction_has_stages = packet.has_stages;
            pending = std::move(packet.bytes);
            if (pending.empty())
                continue;
        } else if (!link.destruction_has_stages && capacity >= Persistence::kStageDeltaBytes) {
            // Complete stage frames may overtake an unfinished rubble snapshot.
            auto next = link.destruction_cursor;
            const auto stages = Persistence::encode_replication(objects, next, capacity, true);
            if (!stages.bytes.empty()) {
                const auto frame = EncodeDestructionFrame(stages.bytes, 0, limit);
                if (link.transport->SendFrame(frame, FrameDelivery::Reliable)) {
                    link.destruction_cursor = std::move(next);
                    ++sent;
                }
                continue;
            }
        }
        const auto frame = EncodeDestructionFrame(pending, offset, limit);
        if (frame.empty() || !link.transport->SendFrame(frame, FrameDelivery::Reliable))
            continue;
        ++sent;
        offset += frame.size() - kDestructionHeaderBytes;
        if (offset == pending.size()) {
            pending.clear();
            offset = 0;
        }
    }
    return sent;
}

std::size_t
ReplicationServer::BroadcastContainerDeltas(std::uint64_t server_tick,
                                            const entt::registry& registry,
                                            const Containers::ContainerReplBudgets& budgets,
                                            const ContainerInterestFactory& interest_for) {
    std::size_t sent = 0;
    for (auto& [client_id, link] : m_clients) {
        if (!link.transport || link.close_pending || link.closed)
            continue;
        const auto interest = interest_for ? interest_for(client_id) : Containers::InterestFilter{};
        const auto delta = Containers::BuildContainerDelta(
            registry, server_tick, link.container_acked, budgets, interest);
        if (delta.empty())
            continue;
        const auto frame = EncodeContainerFrame(ReplMessageType::ContainerDelta,
                                                Containers::EncodeContainerDelta(delta));
        if (frame.empty() ||
            frame.size() > std::min(kMaxFramePayloadBytes, link.transport->MaxFramePayloadBytes()))
            continue;
        if (link.transport->SendFrame(frame, FrameDelivery::Unreliable))
            ++sent;
    }
    return sent;
}

const Containers::AckedRevisions* ReplicationServer::ContainerAcked(std::uint32_t client_id) const {
    const auto it = m_clients.find(client_id);
    return it == m_clients.end() ? nullptr : &it->second.container_acked;
}

std::size_t ReplicationServer::BroadcastTraceDeltas(std::uint64_t server_tick,
                                                    const world::SimulatedTraceField& field,
                                                    const world::TraceReplBudgets& budgets,
                                                    const TraceInterestFactory& interest_for) {
    std::size_t sent = 0;
    for (auto& [client_id, link] : m_clients) {
        if (!link.transport || link.close_pending || link.closed)
            continue;
        const auto interest = interest_for ? interest_for(client_id) : world::TraceInterestFilter{};
        const auto delta =
            world::BuildTraceDelta(field, server_tick, link.trace_acked, budgets, interest);
        if (delta.empty())
            continue;
        const auto frame =
            EncodeTraceFrame(ReplMessageType::TraceDelta, world::EncodeTraceDelta(delta));
        if (frame.empty() ||
            frame.size() > std::min(kMaxFramePayloadBytes, link.transport->MaxFramePayloadBytes()))
            continue;
        if (link.transport->SendFrame(frame, FrameDelivery::Unreliable))
            ++sent;
    }
    return sent;
}

std::size_t ReplicationServer::BroadcastComponents(std::uint64_t server_tick,
                                                   const ComponentRegistry& components,
                                                   const entt::registry& registry,
                                                   std::string& error,
                                                   std::size_t budget) {
    if (m_clients.empty())
        return 0;
    auto schema = components.Schema(ComponentScope::Required);
    if (schema.empty() && !m_component_state)
        return 0;
    std::string bytes;
    if (!components.Encode(registry, ComponentScope::Required, bytes, error))
        return 0;
    if (!m_component_state || m_component_state->schema != schema ||
        m_component_state->bytes != bytes) {
        auto state = std::make_shared<ComponentState>();
        if (!DecodeComponentBlocks(bytes, state->blocks, error))
            return 0;
        state->schema = std::move(schema);
        state->bytes = std::move(bytes);
        m_component_state = std::move(state);
    }
    std::size_t sent = 0;
    for (auto& [client_id, link] : m_clients) {
        (void)client_id;
        if (!link.transport || link.close_pending || link.closed)
            continue;
        link.components.Update(server_tick, m_component_state);
        const auto frame = link.components.Frame(
            std::min({budget, kMaxFramePayloadBytes, link.transport->MaxFramePayloadBytes()}));
        // A refused frame stays at the front for the next broadcast.
        if (frame.empty() || !link.transport->SendFrame(frame, FrameDelivery::Reliable))
            continue;
        link.components.FrameSent(frame.size());
        ++sent;
    }
    return sent;
}

const world::TraceAckedRevisions* ReplicationServer::TraceAcked(std::uint32_t client_id) const {
    const auto it = m_clients.find(client_id);
    return it == m_clients.end() ? nullptr : &it->second.trace_acked;
}

std::uint32_t ReplicationServer::AckedSnapshotSeq(std::uint32_t client_id) const {
    const auto it = m_clients.find(client_id);
    if (it == m_clients.end())
        return 0u;
    const auto& link = it->second;
    return link.body_out ? link.body_out->newest_acked_snapshot()
                         : link.inbound.acked_snapshot_seq();
}

// backpressure + snapshot-aging telemetry. All derived from live
// transport/ack state -- additive, world_hash-neutral.
namespace {
// last_sent_seq (next_snapshot_seq-1) - acked_seq, floored at 0. Shared form so the
// per-client getter and the p95 gather agree exactly.
std::uint32_t SeqAge(std::uint32_t next_snapshot_seq, std::uint32_t acked) {
    const std::uint32_t last_sent = next_snapshot_seq > 0 ? next_snapshot_seq - 1u : 0u;
    return last_sent >= acked ? last_sent - acked : 0u;
}
// A body client is served by its own snapshot stream, with its own acknowledgements.
template<class Link>
std::uint32_t LinkAge(const Link& link) {
    return link.body_out ? link.body_out->snapshot_age()
                         : SeqAge(link.next_snapshot_seq, link.inbound.acked_snapshot_seq());
}
// Nearest-rank p95 over an unsorted value set (sorts a copy); 0 for an empty set.
std::uint32_t Percentile95U32(std::vector<std::uint32_t> v) {
    if (v.empty())
        return 0u;
    std::sort(v.begin(), v.end());
    const std::size_t idx = (v.size() - 1) * 95 / 100;
    return v[idx];
}
} // namespace

std::uint32_t ReplicationServer::OutboundQueueDepth(std::uint32_t client_id) const {
    const auto it = m_clients.find(client_id);
    return it == m_clients.end() ? 0u : static_cast<std::uint32_t>(it->second.outbound.size());
}

std::uint32_t ReplicationServer::SnapshotAge(std::uint32_t client_id) const {
    const auto it = m_clients.find(client_id);
    if (it == m_clients.end())
        return 0u;
    return LinkAge(it->second);
}

std::uint32_t ReplicationServer::PeakOutboundQueueDepth(std::uint32_t client_id) const {
    const auto it = m_clients.find(client_id);
    return it == m_clients.end() ? 0u : it->second.peak_queue_depth;
}

std::uint64_t ReplicationServer::DroppedFrames(std::uint32_t client_id) const {
    const auto it = m_clients.find(client_id);
    return it == m_clients.end() ? 0u : it->second.dropped_frames;
}

std::uint64_t ReplicationServer::ThrottledFrames(std::uint32_t client_id) const {
    const auto it = m_clients.find(client_id);
    return it == m_clients.end() ? 0u : it->second.throttled_frames;
}

std::uint64_t ReplicationServer::ForcedKeyframes(std::uint32_t client_id) const {
    const auto it = m_clients.find(client_id);
    return it == m_clients.end() ? 0u : it->second.forced_keyframes;
}

std::uint32_t ReplicationServer::QueueDepthP95() const {
    std::vector<std::uint32_t> depths;
    depths.reserve(m_clients.size());
    for (const auto& [id, link] : m_clients) {
        (void)id;
        depths.push_back(static_cast<std::uint32_t>(link.outbound.size()));
    }
    return Percentile95U32(std::move(depths));
}

std::uint32_t ReplicationServer::SnapshotAgeP95() const {
    std::vector<std::uint32_t> ages;
    ages.reserve(m_clients.size());
    for (const auto& [id, link] : m_clients) {
        (void)id;
        ages.push_back(LinkAge(link));
    }
    return Percentile95U32(std::move(ages));
}

void ReplicationClient::BindBodyPrediction(std::shared_ptr<BodyPrediction> prediction) {
    m_prediction = std::move(prediction);
    m_remotes = m_prediction ? std::make_shared<BodySnapshotInterpolator>() : nullptr;
    // Setup may have arrived before the new roster was available. Retain
    // that binding, but never trust bytes previously accepted as opaque.
    if (m_prediction && m_owner_id.net_id != 0) {
        m_body_in = {};
        m_body_in.BeginControl(m_owner_epoch);
        m_prediction->Suspend(PredictionStatus::Discontinuity);
        RequestBodyBaseline();
    }
}

void ReplicationClient::RequestBodyBaseline() {
    if (!m_body || !m_prediction || !m_transport || m_disconnected)
        return;
    const auto epoch = m_owner_id.net_id ? m_owner_epoch : m_prediction->owner().control_epoch;
    const BodyAckMsg request{BodyAckKind::State, epoch, 0, 0};
    (void)m_transport->SendFrame(EncodeBodyAck(request), FrameDelivery::Unreliable);
}

void ReplicationClient::ReceiveOwner(const BodyStateMsg& state) {
    if (!m_prediction) {
        if (const auto ack = m_body_in.OnState(state))
            (void)m_transport->SendFrame(*ack, FrameDelivery::Unreliable);
        return;
    }
    if (m_owner_id.net_id == 0 || state.net_id != m_owner_id.net_id ||
        state.generation != m_owner_id.generation || state.control_epoch != m_owner_epoch ||
        state.state_seq == UINT32_MAX ||
        state.control_epoch != m_prediction->owner().control_epoch ||
        state.consumed_tick > state.server_tick ||
        state.consumed_tick < m_body_in.state_consumed_tick() ||
        state.delta_from_seq >= state.state_seq)
        return;
    // Stage reconstruction too: invalid inner state must never become the
    // acknowledged baseline for a later byte delta.
    auto pending = m_body_in;
    const auto ack = pending.OnState(state);
    if (!ack)
        return;
    if (pending.state_seq() != state.state_seq) {
        m_prediction->Suspend(PredictionStatus::MissingHistory);
        RequestBodyBaseline();
        return;
    }
    const auto correction = m_prediction->Reconcile(
        state.server_tick, pending.state_bytes(), state.delta_from_seq == 0);
    if (m_prediction->suspended()) {
        RequestBodyBaseline();
        return;
    }
    if (correction.status == PredictionStatus::Stale)
        return;
    m_body_in = std::move(pending);
    m_body_sender.OnConsumed(state.consumed_tick);
    (void)m_transport->SendFrame(*ack, FrameDelivery::Unreliable);
}

void ReplicationClient::ReceiveRemotes(const BodySnapshotMsg& snapshot) {
    if (!m_remotes) {
        if (const auto ack = m_body_in.OnSnapshot(snapshot))
            (void)m_transport->SendFrame(*ack, FrameDelivery::Unreliable);
        return;
    }
    if (m_owner_id.net_id == 0 || snapshot.delta_from_seq >= snapshot.snapshot_seq ||
        snapshot.snapshot_seq == UINT32_MAX || m_owner_epoch != m_prediction->owner().control_epoch)
        return;
    auto pending = m_body_in;
    const auto ack = pending.OnSnapshot(snapshot);
    if (!ack)
        return;
    const auto& records = pending.records();
    const bool includes_owner = std::any_of(records.begin(), records.end(), [&](const auto& r) {
        return r.net_id == m_owner_id.net_id && r.generation == m_owner_id.generation &&
               MatchesBodyControl(r, m_prediction->owner());
    });
    if (pending.snapshot_seq() != snapshot.snapshot_seq || !includes_owner ||
        !m_remotes->Push(snapshot.server_tick, snapshot.interest_epoch, records)) {
        const BodyAckMsg request{BodyAckKind::Snapshot, snapshot.interest_epoch, 0, 0};
        (void)m_transport->SendFrame(EncodeBodyAck(request), FrameDelivery::Unreliable);
        return;
    }
    m_body_in = std::move(pending);
    (void)m_transport->SendFrame(*ack, FrameDelivery::Unreliable);
}

bool ReplicationClient::SendBodyCommand(const body::BodyIntentV1& sealed,
                                        std::uint32_t last_applied_state_seq) {
    if (!m_body || !m_transport || m_disconnected || m_disconnect_pending)
        return false;
    if (m_prediction) {
        std::vector<std::uint8_t> checked;
        if (m_owner_id.net_id == 0 || sealed.control_epoch != m_owner_epoch ||
            sealed.key != m_prediction->owner().key ||
            sealed.control_epoch != m_prediction->owner().control_epoch ||
            sealed.session_epoch != m_prediction->owner().session_epoch ||
            sealed.command_sequence == 0 || sealed.command_sequence == UINT32_MAX ||
            sealed.tick > UINT64_MAX - body::kMaxCommandLeadTicks ||
            sealed.tick <= m_latest_body_input ||
            m_body_sender.sealed_count() >= kBodyHistoryTicks ||
            sealed.edges.size() > body::kMaxNewEdgesPerCommand ||
            m_body_sender.outstanding().size() + sealed.edges.size() > kMaxBodyEnvelopeEdges ||
            !body::EncodeIntent(sealed, checked).ok())
            return false;
    }
    if (!m_body_sender.Push(sealed))
        return false; // not newer than what we already hold
    if (m_prediction)
        m_latest_body_input = sealed.tick;
    const auto frame = EncodeBodyCommand(m_body_sender.Build(last_applied_state_seq));
    if (frame.empty() ||
        frame.size() > std::min(kMaxFramePayloadBytes, m_transport->MaxFramePayloadBytes()))
        return false;
    return m_transport->SendFrame(frame, FrameDelivery::Unreliable);
}

std::vector<body::EdgeReceipt> ReplicationClient::TakeBodyResults() {
    return std::exchange(m_body_ready, {});
}

std::vector<BodyControlMsg> ReplicationClient::TakeBodyControls() {
    return std::exchange(m_body_controls, {});
}

void ReplicationClient::SendUsercmd(const UsercmdMsg& cmd) {
    if (!m_transport || m_disconnected)
        return;
    FrameReceiveBudget work;
    if (m_disconnect_pending) {
        TransportDisconnected(work);
        return;
    }
    // Usercmds are UNRELIABLE: newest tick wins on the server (UsercmdReceiver),
    // a dropped one is superseded by the next tick's input.
    const auto frame = EncodeUsercmd(cmd);
    const bool oversized =
        frame.size() > std::min(kMaxFramePayloadBytes, m_transport->MaxFramePayloadBytes());
    if (oversized || !m_transport->SendFrame(frame, FrameDelivery::Unreliable)) {
        DrainInbound(work);
        if (oversized || !m_transport->IsPeerConnected())
            TransportDisconnected(work);
        return;
    }
    m_latest_usercmd_tick = cmd.tick;
    m_sent_any_usercmd = true;
}

void SnapshotInterpolator::Push(const SnapshotMsg& snap) {
    // Insert keeping the buffer sorted ascending by server_tick; replace on an
    // equal tick (newest wins for that tick).
    auto it = std::lower_bound(
        m_buf.begin(), m_buf.end(), snap.server_tick, [](const SnapshotMsg& s, std::uint64_t t) {
            return s.server_tick < t;
        });
    if (it != m_buf.end() && it->server_tick == snap.server_tick) {
        *it = snap;
    } else {
        m_buf.insert(it, snap);
    }
    // Evict the oldest beyond the cap.
    while (m_buf.size() > m_max) {
        m_buf.erase(m_buf.begin());
    }
}

std::vector<ReplEntityState> SnapshotInterpolator::Sample(double tick_time) const {
    if (m_buf.empty())
        return {};
    // Clamp outside the buffered range (no extrapolation).
    if (tick_time <= static_cast<double>(m_buf.front().server_tick))
        return m_buf.front().entities;
    if (tick_time >= static_cast<double>(m_buf.back().server_tick))
        return m_buf.back().entities;

    // Find the bracketing pair a.tick <= tick_time < b.tick.
    std::size_t bi = 0;
    while (bi < m_buf.size() && static_cast<double>(m_buf[bi].server_tick) <= tick_time)
        ++bi;
    const SnapshotMsg& a = m_buf[bi - 1];
    const SnapshotMsg& b = m_buf[bi];
    const double span = static_cast<double>(b.server_tick) - static_cast<double>(a.server_tick);
    const double frac = span > 0.0 ? (tick_time - static_cast<double>(a.server_tick)) / span : 0.0;

    auto lerp_i32 = [frac](std::int32_t lo, std::int32_t hi) {
        return static_cast<std::int32_t>(std::llround(
            static_cast<double>(lo) + frac * (static_cast<double>(hi) - static_cast<double>(lo))));
    };
    auto lerp_i16 = [frac](std::int16_t lo, std::int16_t hi) {
        return static_cast<std::int16_t>(std::llround(
            static_cast<double>(lo) + frac * (static_cast<double>(hi) - static_cast<double>(lo))));
    };

    // Lerp entities present in BOTH; pass through entities only in `b` (newer).
    std::vector<ReplEntityState> out;
    out.reserve(b.entities.size());
    for (const ReplEntityState& be : b.entities) {
        const ReplEntityState* ae = nullptr;
        for (const ReplEntityState& cand : a.entities) {
            if (cand.entity_id == be.entity_id) {
                ae = &cand;
                break;
            }
        }
        if (ae == nullptr) {
            out.push_back(be);
            continue;
        }
        ReplEntityState e = be;
        e.px_mm = lerp_i32(ae->px_mm, be.px_mm);
        e.py_mm = lerp_i32(ae->py_mm, be.py_mm);
        e.pz_mm = lerp_i32(ae->pz_mm, be.pz_mm);
        // NOTE: linear yaw lerp (no shortest-arc wrap); fine for the small per-
        // snapshot deltas at 15-20 Hz, revisit if a wrap glitch ever shows.
        e.yaw_mrad = lerp_i16(ae->yaw_mrad, be.yaw_mrad);
        out.push_back(e);
    }
    return out;
}

void ReplicationClient::DrainInbound(FrameReceiveBudget& work) {
    std::vector<std::uint8_t> frame;
    m_receive_drain_pending = true;
    while (work.CanPoll()) {
        FrameDelivery delivery = FrameDelivery::Reliable;
        const auto result = m_transport->TryReceiveFrameWithDeliveryBounded(frame, delivery, work);
        if (result != FrameReceiveResult::Frame) {
            m_receive_drain_pending = result == FrameReceiveResult::Yield;
            break;
        }
        ReplMessageType type;
        if (!PeekReplMessageType(frame, type))
            continue;
        if (type == ReplMessageType::Snapshot) {
            const auto limit =
                std::min(kMaxFramePayloadBytes, m_transport->MaxReceiveFramePayloadBytes());
            if (frame.size() > limit)
                continue;
            //  reconstruct the full set. delta_from_seq==0 is a complete
            // snapshot (use directly); otherwise apply the delta onto the baseline we
            // reconstructed at that seq. A missing baseline (e.g. heavy loss pruned it)
            // means we can't apply this frame -- drop it; the server keeps deltaing
            // against the last-acked baseline, so a later frame re-converges us.
            SnapshotMsg raw;
            if (!DecodeSnapshot(frame, raw))
                continue;
            SnapshotMsg full;
            if (raw.delta_from_seq == 0) {
                full = std::move(raw);
            } else {
                const auto it = m_recon_history.find(raw.delta_from_seq);
                if (it == m_recon_history.end())
                    continue;
                auto reconstructed = TryApplySnapshotDelta(it->second, raw, limit);
                if (!reconstructed)
                    continue;
                full = std::move(*reconstructed);
            }
            if (m_receiver.Receive(full)) {
                m_ack_pending = true;
                m_recon_history[full.snapshot_seq] = full;
                while (m_recon_history.size() > kClientHistoryCap) {
                    m_recon_history.erase(m_recon_history.begin());
                }
            }
        } else if (type == ReplMessageType::Destruction) {
            if (delivery == FrameDelivery::Reliable &&
                frame.size() <= m_transport->MaxReceiveFramePayloadBytes())
                ApplyDestructionFrame(frame);
        } else if (type == ReplMessageType::Components) {
            if (delivery == FrameDelivery::Reliable &&
                frame.size() <= m_transport->MaxReceiveFramePayloadBytes())
                m_components.Receive(frame);
        } else if (type == ReplMessageType::ContainerDelta) {
            if (frame.size() <=
                std::min(kMaxFramePayloadBytes, m_transport->MaxReceiveFramePayloadBytes()))
                ApplyContainerFrame(frame);
        } else if (type == ReplMessageType::TraceDelta) {
            if (frame.size() <=
                std::min(kMaxFramePayloadBytes, m_transport->MaxReceiveFramePayloadBytes()))
                ApplyTraceFrame(frame);
        }
        if (m_body && IsBodyReplMessageType(type) &&
            BodyTagIsReliable(type) == (delivery == FrameDelivery::Reliable)) {
            if (m_prediction && frame.size() > std::min(kMaxFramePayloadBytes,
                                                        m_transport->MaxReceiveFramePayloadBytes()))
                continue;
            if (type == ReplMessageType::BodyAck) {
                BodyAckMsg ack;
                if (DecodeBodyAck(frame, ack) && ack.kind == BodyAckKind::Consumed &&
                    ack.control_epoch == m_body_sender.control_epoch() &&
                    (!m_prediction || ack.tick <= m_latest_body_input))
                    m_body_sender.OnConsumed(ack.tick);
            } else if (type == ReplMessageType::BodyResult) {
                // Every result takes its place in the sequence, whatever its epoch, so a
                // stale one can never leave a hole that blocks the ones behind it.
                BodyResultMsg body_result;
                constexpr auto result_limit =
                    5 + 8 + 3 + kMaxBodyResultReceipts * body::kEncodedReceiptBytes;
                if (frame.size() <= result_limit && DecodeBodyResult(frame, body_result) &&
                    m_body_results.Receive(body_result))
                    ReleaseBodyReliable();
            } else if (type == ReplMessageType::BodyControl) {
                BodyControlMsg control;
                if (DecodeBodyControl(frame, control) && m_body_results.ReceiveControl(control))
                    ReleaseBodyReliable();
            } else if (type == ReplMessageType::BodyState) {
                BodyStateMsg state;
                if (DecodeBodyState(frame, state))
                    ReceiveOwner(state);
            } else if (type == ReplMessageType::BodySnapshot) {
                BodySnapshotMsg snapshot;
                if (DecodeBodySnapshot(frame, snapshot))
                    ReceiveRemotes(snapshot);
            }
        }
        // Usercmd/Ack are client->server only; ignore if echoed back.
    }
}

void ReplicationClient::ApplyDestructionFrame(const std::vector<std::uint8_t>& frame) {
    std::vector<std::uint8_t> bytes;
    Persistence::DecodedReplication decoded;
    if (!DecodeDestructionFrame(frame, m_destruction_partial, bytes) ||
        !Persistence::decode_replication(bytes, decoded))
        return;
    std::set<std::uint64_t> stages;
    for (const auto& delta : decoded.deltas) {
        if (!stages.insert(delta.stable_id).second)
            return;
    }
    for (const auto& snapshot : decoded.snapshots)
        if (!stages.contains(snapshot.stable_id) &&
            !m_destruction_mirror.contains(snapshot.stable_id))
            return;
    const auto added = std::count_if(stages.begin(), stages.end(), [this](auto id) {
        return !m_destruction_mirror.contains(id);
    });
    constexpr std::size_t max_mirrored_destructibles = 8192;
    if (m_destruction_mirror.size() + static_cast<std::size_t>(added) > max_mirrored_destructibles)
        return;
    for (const auto& delta : decoded.deltas) {
        auto& object = m_destruction_mirror[delta.stable_id];
        object.stable_id = delta.stable_id;
        Persistence::apply_stage_delta(object, delta);
    }
    // The mirror has no physics bodies. An omitted suffix means attached fragments.
    for (const auto& snapshot : decoded.snapshots) {
        auto& object = m_destruction_mirror.at(snapshot.stable_id);
        object.fragments = {};
        Persistence::apply_snapshot(object, snapshot);
    }
}

void ReplicationClient::ApplyContainerFrame(const std::vector<std::uint8_t>& frame) {
    std::vector<std::uint8_t> payload;
    Containers::ContainerDeltaMsg delta;
    if (!DecodeContainerFrame(frame, ReplMessageType::ContainerDelta, payload)) {
        return;
    }
    if (!Containers::DecodeContainerDelta(
            payload, delta, m_containerItems ? &*m_containerItems : nullptr)) {
        // A peer on the earlier layout, or damage: counted so it is seen, never applied.
        ++m_container_refused_frames;
        return;
    }
    if (delta.empty()) {
        return;
    }
    // Deltas are unreliable and can reorder: an older tick must not regress newer state.
    if (delta.server_tick < m_container_last_tick)
        return;
    std::size_t added = 0;
    for (const auto& state : delta.changed)
        added += m_container_mirror.contains(state.id) ? 0 : 1;
    if (m_container_mirror.size() + added > Containers::kMaxAckedContainers)
        return;
    m_container_last_tick = delta.server_tick;
    Containers::ApplyContainerDelta(m_container_mirror, delta);
    for (const auto& state : delta.changed) {
        m_container_ack_removed.erase(state.id);
        m_container_ack_changed[state.id] = state.revision;
    }
    for (const std::uint64_t id : delta.removed) {
        m_container_ack_changed.erase(id);
        m_container_ack_removed.insert(id);
    }
}

void ReplicationClient::SendContainerAck() {
    if (m_container_ack_changed.empty() && m_container_ack_removed.empty())
        return;
    // One ack frame carries at most kMaxReplRecords entries; the rest follow on later pumps.
    Containers::ContainerAckMsg ack;
    for (const auto& [id, revision] : m_container_ack_changed) {
        if (ack.changed.size() + ack.removed.size() >= Containers::kMaxReplRecords)
            break;
        ack.changed.emplace_back(id, revision);
    }
    for (const std::uint64_t id : m_container_ack_removed) {
        if (ack.changed.size() + ack.removed.size() >= Containers::kMaxReplRecords)
            break;
        ack.removed.push_back(id);
    }
    const auto frame =
        EncodeContainerFrame(ReplMessageType::ContainerAck, Containers::EncodeContainerAck(ack));
    if (frame.empty() ||
        frame.size() > std::min(kMaxFramePayloadBytes, m_transport->MaxFramePayloadBytes()) ||
        !m_transport->SendFrame(frame, FrameDelivery::Unreliable))
        return; // Retained: the next pump retries.
    for (const auto& [id, revision] : ack.changed) {
        (void)revision;
        m_container_ack_changed.erase(id);
    }
    for (const std::uint64_t id : ack.removed)
        m_container_ack_removed.erase(id);
}

void ReplicationClient::ApplyTraceFrame(const std::vector<std::uint8_t>& frame) {
    std::vector<std::uint8_t> payload;
    world::TraceDeltaMsg delta;
    if (!DecodeTraceFrame(frame, ReplMessageType::TraceDelta, payload) ||
        !world::DecodeTraceDelta(payload, delta) || delta.empty())
        return;
    // Deltas are unreliable and can reorder: an older tick must not regress newer state.
    if (delta.server_tick < m_trace_last_tick)
        return;
    std::size_t removed_existing = 0;
    for (const world::TraceCellKey key : delta.removed)
        removed_existing += m_trace_mirror.find_cell(key) ? 1u : 0u;
    std::size_t added = 0;
    for (const auto& entry : delta.changed)
        added += m_trace_mirror.find_cell(entry.key) ? 0u : 1u;
    if (m_trace_mirror.cell_count() - removed_existing + added > world::kMaxAckedTraceCells)
        return;
    m_trace_last_tick = delta.server_tick;
    world::ApplyTraceDelta(m_trace_mirror, delta);
    for (const auto& entry : delta.changed) {
        m_trace_ack_removed.erase(entry.key);
        m_trace_ack_changed[entry.key] = entry.state.revision;
    }
    for (const world::TraceCellKey key : delta.removed) {
        m_trace_ack_changed.erase(key);
        m_trace_ack_removed.insert(key);
    }
}

void ReplicationClient::SendTraceAck() {
    if (m_trace_ack_changed.empty() && m_trace_ack_removed.empty())
        return;
    world::TraceAckMsg ack;
    for (const auto& [key, revision] : m_trace_ack_changed) {
        if (ack.changed.size() + ack.removed.size() >= world::kMaxTraceReplRecords)
            break;
        ack.changed.emplace_back(key, revision);
    }
    for (const world::TraceCellKey key : m_trace_ack_removed) {
        if (ack.changed.size() + ack.removed.size() >= world::kMaxTraceReplRecords)
            break;
        ack.removed.push_back(key);
    }
    const auto frame = EncodeTraceFrame(ReplMessageType::TraceAck, world::EncodeTraceAck(ack));
    if (frame.empty() ||
        frame.size() > std::min(kMaxFramePayloadBytes, m_transport->MaxFramePayloadBytes()) ||
        !m_transport->SendFrame(frame, FrameDelivery::Unreliable))
        return; // Retained: the next pump retries.
    for (const auto& [key, revision] : ack.changed) {
        (void)revision;
        m_trace_ack_changed.erase(key);
    }
    for (const world::TraceCellKey key : ack.removed)
        m_trace_ack_removed.erase(key);
}

void ReplicationClient::ReleaseBodyReliable() {
    auto released = m_body_results.Take(m_body_sender.control_epoch());
    if (m_prediction) {
        std::erase_if(released, [&](const auto& receipt) {
            return !m_body_sender.outstanding().contains(receipt.sequence);
        });
        if (m_body_ready.size() + released.size() > kBodyResultDedupeCap) {
            m_prediction->Suspend(PredictionStatus::StepRefused);
            RequestBodyBaseline();
            return;
        }
        m_prediction->NoteResults(released);
    }
    m_body_sender.OnResults(released);
    m_body_ready.insert(m_body_ready.end(), released.begin(), released.end());
    for (auto& control : m_body_results.TakeControls()) {
        if (m_prediction && m_body_controls.size() >= kBodyResultReorderWindow) {
            m_prediction->Suspend(PredictionStatus::StepRefused);
            RequestBodyBaseline();
            return;
        }
        if (control.kind == BodyControlKind::Setup) {
            if (m_prediction) {
                if (control.net_id == 0 || control.generation == 0 ||
                    control.control_epoch < m_prediction->owner().control_epoch ||
                    (m_owner_id.net_id && control.control_epoch <= m_owner_epoch))
                    continue;
                if (m_owner_id.net_id ||
                    control.control_epoch != m_prediction->owner().control_epoch) {
                    m_prediction->Suspend(PredictionStatus::Discontinuity);
                    *m_remotes = {};
                    m_body_sender = {};
                    m_body_ready.clear();
                    m_latest_body_input = 0;
                    m_body_in = {};
                }
            }
            m_owner_id = {control.net_id, control.generation};
            m_owner_epoch = control.control_epoch;
            if (m_prediction && m_prediction->suspended())
                RequestBodyBaseline();
            m_body_in.BeginControl(control.control_epoch);
        }
        m_body_controls.push_back(std::move(control));
    }
}

void ReplicationClient::TransportDisconnected(FrameReceiveBudget& work) {
    m_disconnect_pending = true;
    // A failed usercmd or ACK can leave authoritative snapshots in read-ahead.
    // Apply every available frame before releasing the transport's receive buffer.
    DrainInbound(work);
    if (m_receive_drain_pending)
        return;
    m_transport->Close();
    m_disconnected = true;
}

void ReplicationClient::PumpInbound() {
    if (!m_transport || m_disconnected)
        return;
    FrameReceiveBudget work;
    if (m_disconnect_pending) {
        TransportDisconnected(work);
        return;
    }
    DrainInbound(work);
    if (!m_transport->IsPeerConnected()) {
        TransportDisconnected(work);
        return;
    }
    // Ack the newest snapshot applied (carries the newest usercmd we produced so
    // the server can reconcile). Only bother once we have something to report.
    if (m_ack_pending || m_sent_any_usercmd) {
        // Acks are UNRELIABLE: the newest ack supersedes (monotonic on the server).
        const auto ack = EncodeAck(m_receiver.make_ack(m_latest_usercmd_tick));
        const bool oversized =
            ack.size() > std::min(kMaxFramePayloadBytes, m_transport->MaxFramePayloadBytes());
        if (oversized || !m_transport->SendFrame(ack, FrameDelivery::Unreliable)) {
            DrainInbound(work);
            if (oversized || !m_transport->IsPeerConnected())
                TransportDisconnected(work);
        } else {
            m_ack_pending = false;
        }
    }
    if (!m_disconnected && !m_disconnect_pending) {
        SendContainerAck();
        SendTraceAck();
    }
}

} // namespace Luminumbra::Net
