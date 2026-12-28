#include "body/BodyCodec.h"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <utility>

namespace luminumbra::body {
namespace {

constexpr std::uint8_t kEdgeFlagTarget = 1;
constexpr std::uint8_t kEdgeFlagSeat = 2;
constexpr std::uint8_t kEdgeFlagAddressed = 4;
constexpr std::uint8_t kEdgeFlagMask = kEdgeFlagTarget | kEdgeFlagSeat | kEdgeFlagAddressed;
constexpr std::uint8_t kQueueFlagTap = 1;
// Only a boundary captured between late admission and resolution has this
// block. Ordinary cursors retain their original canonical bytes.
constexpr std::uint8_t kHasReleases = 0x80;
static_assert(kEdgeSequenceWindow < kHasReleases);

constexpr std::size_t kEdgeFixedBytes = 11;
constexpr std::size_t kIntentFixedBytes = 63;

constexpr CodecResult Fail(CodecStatus status, const char* field) noexcept {
    return CodecResult{status, field};
}

class Writer {
public:
    explicit Writer(std::vector<std::uint8_t>& sink)
        : out_(sink) {}
    void U8(std::uint8_t v) {
        out_.push_back(v);
    }
    void U16(std::uint16_t v) {
        Raw(v, 2);
    }
    void U32(std::uint32_t v) {
        Raw(v, 4);
    }
    void U64(std::uint64_t v) {
        Raw(v, 8);
    }
    void I16(std::int16_t v) {
        U16(static_cast<std::uint16_t>(v));
    }
    void I32(std::int32_t v) {
        U32(static_cast<std::uint32_t>(v));
    }
    void I64(std::int64_t v) {
        U64(static_cast<std::uint64_t>(v));
    }
    void Key(const BodyKey& key) {
        U8(static_cast<std::uint8_t>(key.kind));
        U64(key.id);
        U32(key.generation);
    }

private:
    void Raw(std::uint64_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) {
            out_.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
        }
    }
    std::vector<std::uint8_t>& out_;
};

class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> bytes)
        : bytes_(bytes) {}
    [[nodiscard]] std::size_t remaining() const noexcept {
        return bytes_.size() - pos_;
    }
    [[nodiscard]] bool failed() const noexcept {
        return failed_;
    }
    std::uint8_t U8() {
        return static_cast<std::uint8_t>(Raw(1));
    }
    std::uint16_t U16() {
        return static_cast<std::uint16_t>(Raw(2));
    }
    std::uint32_t U32() {
        return static_cast<std::uint32_t>(Raw(4));
    }
    std::uint64_t U64() {
        return Raw(8);
    }
    std::int16_t I16() {
        return static_cast<std::int16_t>(U16());
    }
    std::int32_t I32() {
        return static_cast<std::int32_t>(U32());
    }
    std::int64_t I64() {
        return static_cast<std::int64_t>(U64());
    }
    // Reads the raw kind byte so the caller can report BadKey against its field.
    BodyKey Key(std::uint8_t& raw_kind) {
        raw_kind = U8();
        BodyKey key;
        key.kind = static_cast<BodyKind>(raw_kind);
        key.id = U64();
        key.generation = U32();
        return key;
    }
    bool Need(std::size_t n) {
        if (remaining() < n) {
            failed_ = true;
            return false;
        }
        return true;
    }
    std::span<const std::uint8_t> Take(std::size_t n) {
        if (!Need(n)) {
            return {};
        }
        const auto view = bytes_.subspan(pos_, n);
        pos_ += n;
        return view;
    }

private:
    std::uint64_t Raw(int bytes) {
        if (!Need(static_cast<std::size_t>(bytes))) {
            return 0;
        }
        std::uint64_t v = 0;
        for (int i = 0; i < bytes; ++i) {
            v |= static_cast<std::uint64_t>(bytes_[pos_ + static_cast<std::size_t>(i)]) << (8 * i);
        }
        pos_ += static_cast<std::size_t>(bytes);
        return v;
    }
    std::span<const std::uint8_t> bytes_;
    std::size_t pos_ = 0;
    bool failed_ = false;
};

constexpr bool PayloadAllows(Payload rule, bool present) noexcept {
    switch (rule) {
        case Payload::Forbidden:
            return !present;
        case Payload::Required:
            return present;
        case Payload::Optional:
            return true;
    }
    return false;
}

CodecResult ValidateKey(const BodyKey& key, const char* field) {
    return key.valid() ? CodecResult{} : Fail(CodecStatus::BadKey, field);
}

void WriteEdge(Writer& w, const BodyEdge& edge) {
    w.U32(edge.sequence);
    w.U8(edge.verb_namespace);
    w.U8(edge.verb);
    w.U16(edge.module);
    w.U8(static_cast<std::uint8_t>(edge.direction));
    w.U8(edge.sector);
    std::uint8_t flags = 0;
    if (edge.target) {
        flags |= kEdgeFlagTarget;
    }
    if (edge.seat) {
        flags |= kEdgeFlagSeat;
    }
    if (edge.addressed) {
        flags |= kEdgeFlagAddressed;
    }
    w.U8(flags);
    if (edge.target) {
        w.Key(*edge.target);
    }
    if (edge.seat) {
        w.U32(*edge.seat);
    }
    if (edge.addressed) {
        w.U32(*edge.addressed);
    }
}

CodecResult ReadEdge(Reader& r, BodyEdge& edge) {
    edge.sequence = r.U32();
    edge.verb_namespace = r.U8();
    edge.verb = r.U8();
    edge.module = r.U16();
    const std::uint8_t direction = r.U8();
    edge.sector = r.U8();
    const std::uint8_t flags = r.U8();
    if (r.failed()) {
        return Fail(CodecStatus::Truncated, "edge");
    }
    if (direction != static_cast<std::uint8_t>(EdgeDirection::Down) &&
        direction != static_cast<std::uint8_t>(EdgeDirection::Up)) {
        return Fail(CodecStatus::BadEdge, "edge.direction");
    }
    edge.direction = static_cast<EdgeDirection>(direction);
    if ((flags & ~kEdgeFlagMask) != 0) {
        return Fail(CodecStatus::BadEdge, "edge.flags");
    }
    edge.target.reset();
    edge.seat.reset();
    edge.addressed.reset();
    if ((flags & kEdgeFlagTarget) != 0) {
        std::uint8_t raw = 0;
        const BodyKey key = r.Key(raw);
        if (r.failed()) {
            return Fail(CodecStatus::Truncated, "edge.target");
        }
        edge.target = key;
    }
    if ((flags & kEdgeFlagSeat) != 0) {
        const std::uint32_t seat = r.U32();
        if (r.failed()) {
            return Fail(CodecStatus::Truncated, "edge.seat");
        }
        edge.seat = seat;
    }
    if ((flags & kEdgeFlagAddressed) != 0) {
        const std::uint32_t addressed = r.U32();
        if (r.failed()) {
            return Fail(CodecStatus::Truncated, "edge.addressed");
        }
        edge.addressed = addressed;
    }
    return ValidateEdge(edge);
}

} // namespace

CodecResult ValidateEdge(const BodyEdge& edge) {
    if (edge.sequence == 0) {
        return Fail(CodecStatus::BadEdge, "edge.sequence");
    }
    const VerbSpec* spec = FindVerbSpec(edge.verb_namespace, edge.verb);
    if (spec == nullptr) {
        return Fail(CodecStatus::BadEdge, "edge.verb");
    }
    if (edge.verb_namespace == verbs::kModule ? edge.module == 0 : edge.module != 0) {
        return Fail(CodecStatus::BadEdge, "edge.module");
    }
    if (edge.direction != EdgeDirection::Down && edge.direction != EdgeDirection::Up) {
        return Fail(CodecStatus::BadEdge, "edge.direction");
    }
    if (edge.sector > kSectorMax) {
        return Fail(CodecStatus::BadEdge, "edge.sector");
    }
    if (edge.target) {
        if (const auto key = ValidateKey(*edge.target, "edge.target"); !key.ok()) {
            return key;
        }
    }
    // The very first press may let go of what was in the hands before it. Any other press names
    // an earlier one.
    const bool names_first_hold = edge.verb_namespace == verbs::kModule && edge.sequence == 1 &&
                                  edge.addressed == kHeldBeforeFirstPress;
    if (edge.addressed && !names_first_hold &&
        (*edge.addressed == 0 || *edge.addressed >= edge.sequence)) {
        return Fail(CodecStatus::BadEdge, "edge.addressed");
    }
    if (edge.direction == EdgeDirection::Up) {
        // A release names only the verb it releases.
        if (!spec->hold) {
            return Fail(CodecStatus::BadEdge, "edge.direction");
        }
        if (edge.sector != 0 || edge.target || edge.seat || edge.addressed) {
            return Fail(CodecStatus::BadEdge, "edge.payload");
        }
        return {};
    }
    if (!PayloadAllows(spec->sector, edge.sector != 0)) {
        return Fail(CodecStatus::BadEdge, "edge.sector");
    }
    if (!PayloadAllows(spec->target, edge.target.has_value())) {
        return Fail(CodecStatus::BadEdge, "edge.target");
    }
    if (!PayloadAllows(spec->seat, edge.seat.has_value())) {
        return Fail(CodecStatus::BadEdge, "edge.seat");
    }
    if (!PayloadAllows(spec->addressed, edge.addressed.has_value())) {
        return Fail(CodecStatus::BadEdge, "edge.addressed");
    }
    return {};
}

std::size_t EncodedEdgeSize(const BodyEdge& edge) noexcept {
    return kEdgeFixedBytes + (edge.target ? kEncodedKeyBytes : 0) + (edge.seat ? 4 : 0) +
           (edge.addressed ? 4 : 0);
}

std::size_t EncodedIntentSize(const BodyIntentV1& intent) noexcept {
    std::size_t size = kIntentFixedBytes;
    for (const BodyEdge& edge : intent.edges) {
        size += EncodedEdgeSize(edge);
    }
    return size;
}

CodecResult EncodeIntent(const BodyIntentV1& intent, std::vector<std::uint8_t>& out) {
    if (const auto key = ValidateKey(intent.key, "key.kind"); !key.ok()) {
        return key;
    }
    for (const std::int16_t axis : intent.axes) {
        if (axis == std::numeric_limits<std::int16_t>::min()) {
            return Fail(CodecStatus::AxisOutOfRange, "axes");
        }
    }
    if (intent.look_yaw > kLookDeltaMax || intent.look_yaw < -kLookDeltaMax) {
        return Fail(CodecStatus::LookOutOfRange, "look_yaw");
    }
    if (intent.look_pitch > kLookDeltaMax || intent.look_pitch < -kLookDeltaMax) {
        return Fail(CodecStatus::LookOutOfRange, "look_pitch");
    }
    if (intent.edges.size() > kMaxNewEdgesPerCommand) {
        return Fail(CodecStatus::TooManyEdges, "edges");
    }
    for (const BodyEdge& edge : intent.edges) {
        if (const auto checked = ValidateEdge(edge); !checked.ok()) {
            return checked;
        }
    }
    if (EncodedIntentSize(intent) > kMaxCommandBytes) {
        return Fail(CodecStatus::TooLarge, "command");
    }

    std::vector<std::uint8_t> bytes;
    bytes.reserve(EncodedIntentSize(intent));
    Writer w(bytes);
    w.U8(kIntentWireVersion);
    w.U32(intent.session_epoch);
    w.Key(intent.key);
    w.U32(intent.control_epoch);
    w.U64(intent.tick);
    w.U32(intent.command_sequence);
    for (const std::int16_t axis : intent.axes) {
        w.I16(axis);
    }
    w.U16(intent.pace);
    w.U16(intent.effort);
    w.I16(intent.look_yaw);
    w.I16(intent.look_pitch);
    w.U64(intent.held);
    w.U8(static_cast<std::uint8_t>(intent.edges.size()));
    for (const BodyEdge& edge : intent.edges) {
        WriteEdge(w, edge);
    }
    out = std::move(bytes);
    return {};
}

CodecResult DecodeIntent(std::span<const std::uint8_t> bytes, BodyIntentV1& out) {
    // Length is checked before anything is read or allocated.
    if (bytes.size() > kMaxCommandBytes) {
        return Fail(CodecStatus::TooLarge, "command");
    }
    Reader r(bytes);
    BodyIntentV1 intent;
    const std::uint8_t version = r.U8();
    if (r.failed()) {
        return Fail(CodecStatus::Truncated, "version");
    }
    if (version != kIntentWireVersion) {
        return Fail(CodecStatus::BadVersion, "version");
    }
    intent.session_epoch = r.U32();
    std::uint8_t raw_kind = 0;
    intent.key = r.Key(raw_kind);
    intent.control_epoch = r.U32();
    intent.tick = r.U64();
    intent.command_sequence = r.U32();
    for (std::int16_t& axis : intent.axes) {
        axis = r.I16();
    }
    intent.pace = r.U16();
    intent.effort = r.U16();
    intent.look_yaw = r.I16();
    intent.look_pitch = r.I16();
    intent.held = r.U64();
    const std::uint8_t edge_count = r.U8();
    if (r.failed()) {
        return Fail(CodecStatus::Truncated, "header");
    }
    if (!IsValidKind(raw_kind)) {
        return Fail(CodecStatus::BadKey, "key.kind");
    }
    for (const std::int16_t axis : intent.axes) {
        if (axis == std::numeric_limits<std::int16_t>::min()) {
            return Fail(CodecStatus::AxisOutOfRange, "axes");
        }
    }
    if (intent.look_yaw > kLookDeltaMax || intent.look_yaw < -kLookDeltaMax) {
        return Fail(CodecStatus::LookOutOfRange, "look_yaw");
    }
    if (intent.look_pitch > kLookDeltaMax || intent.look_pitch < -kLookDeltaMax) {
        return Fail(CodecStatus::LookOutOfRange, "look_pitch");
    }
    if (edge_count > kMaxNewEdgesPerCommand) {
        return Fail(CodecStatus::TooManyEdges, "edges");
    }
    intent.edges.reserve(edge_count);
    for (std::uint8_t i = 0; i < edge_count; ++i) {
        BodyEdge edge;
        if (const auto read = ReadEdge(r, edge); !read.ok()) {
            return read;
        }
        intent.edges.push_back(edge);
    }
    if (r.remaining() != 0) {
        return Fail(CodecStatus::TrailingBytes, "command");
    }
    out = std::move(intent);
    return {};
}

// ---- State ------------------------------------------------------------------

namespace {

CodecResult ValidateState(const BodyState& s) {
    if (const auto key = ValidateKey(s.key, "key.kind"); !key.ok()) {
        return key;
    }
    for (const std::int32_t residual : s.position_residual) {
        if (std::abs(static_cast<std::int64_t>(residual)) >= kTickDivisor) {
            return Fail(CodecStatus::BadRange, "position_residual");
        }
    }
    if (s.yaw < 0 || s.yaw >= kYawUnitsPerTurn) {
        return Fail(CodecStatus::BadRange, "yaw");
    }
    if (s.pitch < -kPitchMax || s.pitch > kPitchMax) {
        return Fail(CodecStatus::BadRange, "pitch");
    }
    if (static_cast<std::uint8_t>(s.support.kind) > static_cast<std::uint8_t>(SupportKind::Rigid)) {
        return Fail(CodecStatus::BadRange, "support.kind");
    }
    for (const std::int16_t n : s.support.normal) {
        if (n == std::numeric_limits<std::int16_t>::min()) {
            return Fail(CodecStatus::BadRange, "support.normal");
        }
    }
    if (s.posture > kPostureMax) {
        return Fail(CodecStatus::BadRange, "posture");
    }
    if (s.gait > kGaitMax) {
        return Fail(CodecStatus::BadRange, "gait");
    }
    if (s.medium > kMediumMax) {
        return Fail(CodecStatus::BadRange, "medium");
    }
    const LedgerCursor& l = s.ledger;
    for (const std::int16_t axis : l.carry.axes) {
        if (axis == std::numeric_limits<std::int16_t>::min()) {
            return Fail(CodecStatus::AxisOutOfRange, "ledger.carry.axes");
        }
    }
    if (l.terminal_ahead.size() > kEdgeSequenceWindow) {
        return Fail(CodecStatus::BadRange, "ledger.terminal_ahead");
    }
    std::uint64_t floor_seq = static_cast<std::uint64_t>(l.receipt_cursor) + 1;
    for (const std::uint32_t seq : l.terminal_ahead) {
        // Strictly ascending, never the contiguous successor (the cursor absorbs it).
        if (seq <= floor_seq ||
            seq > static_cast<std::uint64_t>(l.receipt_cursor) + kEdgeSequenceWindow) {
            return Fail(CodecStatus::BadOrder, "ledger.terminal_ahead");
        }
        floor_seq = seq;
    }
    if (l.queue.size() > kMaxQueuedEdges) {
        return Fail(CodecStatus::TooManyEdges, "ledger.queue");
    }
    if (l.releases.size() > kEdgeSequenceWindow)
        return Fail(CodecStatus::TooManyEdges, "ledger.releases");
    for (auto it = l.releases.begin(); it != l.releases.end(); ++it) {
        if (it->direction != EdgeDirection::Up || !ValidateEdge(*it).ok() ||
            (it->sequence > l.receipt_cursor &&
             !std::binary_search(l.terminal_ahead.begin(), l.terminal_ahead.end(), it->sequence)) ||
            std::find_if(l.releases.begin(), it, [&](const auto& prior) {
                return prior.sequence == it->sequence;
            }) != it)
            return Fail(CodecStatus::BadEdge, "ledger.releases");
    }
    for (std::size_t i = 0; i < l.queue.size(); ++i) {
        const QueuedEdge& q = l.queue[i];
        if (const auto checked = ValidateEdge(q.edge); !checked.ok()) {
            return checked;
        }
        if (q.window_ticks == 0 || q.receipt_tick == 0) {
            return Fail(CodecStatus::BadRange, "ledger.queue.window");
        }
        if (i > 0) {
            const QueuedEdge& p = l.queue[i - 1];
            if (std::pair{q.receipt_tick, q.edge.sequence} <=
                std::pair{p.receipt_tick, p.edge.sequence}) {
                return Fail(CodecStatus::BadOrder, "ledger.queue");
            }
        }
    }
    if (s.modules.size() > kMaxModuleSlices) {
        return Fail(CodecStatus::TooManyEdges, "modules");
    }
    std::uint32_t last_module = 0;
    for (const ModuleSlice& m : s.modules) {
        if (m.module_id == 0 || m.module_id <= last_module) {
            return Fail(CodecStatus::BadOrder, "modules");
        }
        if (m.bytes.size() > kMaxStateBytes) {
            return Fail(CodecStatus::TooLarge, "modules.bytes");
        }
        last_module = m.module_id;
    }
    return {};
}

} // namespace

CodecResult EncodeState(const BodyState& s, std::vector<std::uint8_t>& out) {
    if (const auto valid = ValidateState(s); !valid.ok()) {
        return valid;
    }
    std::vector<std::uint8_t> bytes;
    Writer w(bytes);
    w.U8(kStateWireVersion);
    w.Key(s.key);
    w.U32(s.session_epoch);
    w.U32(s.control_epoch);
    w.U64(s.tick);
    w.U64(s.rng_ordinal);
    for (const std::int64_t v : s.position_mm) {
        w.I64(v);
    }
    for (const std::int32_t v : s.velocity_mm_s) {
        w.I32(v);
    }
    for (const std::int32_t v : s.position_residual) {
        w.I32(v);
    }
    w.I32(s.yaw);
    w.I32(s.pitch);
    w.U8(static_cast<std::uint8_t>(s.support.kind));
    w.U64(s.support.support_id);
    for (const std::int32_t v : s.support.local_mm) {
        w.I32(v);
    }
    for (const std::int16_t v : s.support.normal) {
        w.I16(v);
    }
    w.U16(s.support.contact_age_ticks);
    w.U8(s.posture);
    w.U8(s.gait);
    w.U8(s.medium);
    w.U16(s.gait_phase);
    w.U16(s.stamina);
    w.U16(s.fatigue);
    w.U16(s.energy);
    w.U32(s.action_id);
    w.U64(s.action_start_tick);
    w.U16(s.action_phase);

    const LedgerCursor& l = s.ledger;
    w.U32(l.last_command_sequence);
    w.U32(l.receipt_cursor);
    for (const std::int16_t axis : l.carry.axes) {
        w.I16(axis);
    }
    w.U16(l.carry.pace);
    w.U16(l.carry.effort);
    w.U64(l.carry.held);
    w.U8(l.carry.gap_run);
    w.U64(l.carry.active_holds);
    w.U8(static_cast<std::uint8_t>(l.terminal_ahead.size() |
                                   (l.releases.empty() ? 0U : kHasReleases)));
    for (const std::uint32_t seq : l.terminal_ahead) {
        w.U32(seq);
    }
    if (!l.releases.empty()) {
        w.U8(static_cast<std::uint8_t>(l.releases.size()));
        for (const auto& release : l.releases)
            WriteEdge(w, release);
    }
    w.U8(static_cast<std::uint8_t>(l.queue.size()));
    for (const QueuedEdge& q : l.queue) {
        WriteEdge(w, q.edge);
        w.U64(q.receipt_tick);
        w.U8(q.window_ticks);
        w.U8(q.tap ? kQueueFlagTap : 0);
    }
    w.U8(static_cast<std::uint8_t>(s.modules.size()));
    for (const ModuleSlice& m : s.modules) {
        w.U16(m.module_id);
        w.U16(m.version);
        w.U16(static_cast<std::uint16_t>(m.bytes.size()));
        bytes.insert(bytes.end(), m.bytes.begin(), m.bytes.end());
    }
    if (bytes.size() > kMaxStateBytes) {
        return Fail(CodecStatus::TooLarge, "state");
    }
    out = std::move(bytes);
    return {};
}

CodecResult DecodeState(std::span<const std::uint8_t> bytes, BodyState& out) {
    if (bytes.size() > kMaxStateBytes) {
        return Fail(CodecStatus::TooLarge, "state");
    }
    Reader r(bytes);
    BodyState s;
    const std::uint8_t version = r.U8();
    if (r.failed()) {
        return Fail(CodecStatus::Truncated, "version");
    }
    if (version != kStateWireVersion) {
        return Fail(CodecStatus::BadVersion, "version");
    }
    std::uint8_t raw_kind = 0;
    s.key = r.Key(raw_kind);
    s.session_epoch = r.U32();
    s.control_epoch = r.U32();
    s.tick = r.U64();
    s.rng_ordinal = r.U64();
    for (std::int64_t& v : s.position_mm) {
        v = r.I64();
    }
    for (std::int32_t& v : s.velocity_mm_s) {
        v = r.I32();
    }
    for (std::int32_t& v : s.position_residual) {
        v = r.I32();
    }
    s.yaw = r.I32();
    s.pitch = r.I32();
    s.support.kind = static_cast<SupportKind>(r.U8());
    s.support.support_id = r.U64();
    for (std::int32_t& v : s.support.local_mm) {
        v = r.I32();
    }
    for (std::int16_t& v : s.support.normal) {
        v = r.I16();
    }
    s.support.contact_age_ticks = r.U16();
    s.posture = r.U8();
    s.gait = r.U8();
    s.medium = r.U8();
    s.gait_phase = r.U16();
    s.stamina = r.U16();
    s.fatigue = r.U16();
    s.energy = r.U16();
    s.action_id = r.U32();
    s.action_start_tick = r.U64();
    s.action_phase = r.U16();

    LedgerCursor& l = s.ledger;
    l.last_command_sequence = r.U32();
    l.receipt_cursor = r.U32();
    for (std::int16_t& axis : l.carry.axes) {
        axis = r.I16();
    }
    l.carry.pace = r.U16();
    l.carry.effort = r.U16();
    l.carry.held = r.U64();
    l.carry.gap_run = r.U8();
    l.carry.active_holds = r.U64();
    const auto cursor_flags = r.U8();
    const auto ahead_count = static_cast<std::uint8_t>(cursor_flags & ~kHasReleases);
    if (r.failed()) {
        return Fail(CodecStatus::Truncated, "state");
    }
    if (!IsValidKind(raw_kind)) {
        return Fail(CodecStatus::BadKey, "key.kind");
    }
    if (ahead_count > kEdgeSequenceWindow) {
        return Fail(CodecStatus::BadRange, "ledger.terminal_ahead");
    }
    if (!r.Need(static_cast<std::size_t>(ahead_count) * 4)) {
        return Fail(CodecStatus::Truncated, "ledger.terminal_ahead");
    }
    l.terminal_ahead.reserve(ahead_count);
    for (std::uint8_t i = 0; i < ahead_count; ++i) {
        l.terminal_ahead.push_back(r.U32());
    }
    if (cursor_flags & kHasReleases) {
        const auto count = r.U8();
        if (!count || count > kEdgeSequenceWindow)
            return Fail(CodecStatus::BadRange, "ledger.releases");
        for (std::uint8_t i = 0; i < count; ++i)
            if (const auto read = ReadEdge(r, l.releases.emplace_back()); !read.ok())
                return read;
    }
    const std::uint8_t queue_count = r.U8();
    if (r.failed()) {
        return Fail(CodecStatus::Truncated, "ledger.queue");
    }
    if (queue_count > kMaxQueuedEdges) {
        return Fail(CodecStatus::TooManyEdges, "ledger.queue");
    }
    l.queue.reserve(queue_count);
    for (std::uint8_t i = 0; i < queue_count; ++i) {
        QueuedEdge q;
        if (const auto read = ReadEdge(r, q.edge); !read.ok()) {
            return read;
        }
        q.receipt_tick = r.U64();
        q.window_ticks = r.U8();
        const std::uint8_t flags = r.U8();
        if (r.failed()) {
            return Fail(CodecStatus::Truncated, "ledger.queue");
        }
        if ((flags & ~kQueueFlagTap) != 0) {
            return Fail(CodecStatus::BadEdge, "ledger.queue.flags");
        }
        q.tap = (flags & kQueueFlagTap) != 0;
        l.queue.push_back(q);
    }
    const std::uint8_t module_count = r.U8();
    if (r.failed()) {
        return Fail(CodecStatus::Truncated, "modules");
    }
    if (module_count > kMaxModuleSlices) {
        return Fail(CodecStatus::TooManyEdges, "modules");
    }
    s.modules.reserve(module_count);
    for (std::uint8_t i = 0; i < module_count; ++i) {
        ModuleSlice m;
        m.module_id = r.U16();
        m.version = r.U16();
        const std::uint16_t length = r.U16();
        if (r.failed()) {
            return Fail(CodecStatus::Truncated, "modules");
        }
        // The length is checked against what is left before any allocation.
        const auto view = r.Take(length);
        if (r.failed()) {
            return Fail(CodecStatus::Truncated, "modules.bytes");
        }
        m.bytes.assign(view.begin(), view.end());
        s.modules.push_back(std::move(m));
    }
    if (r.remaining() != 0) {
        return Fail(CodecStatus::TrailingBytes, "state");
    }
    if (const auto valid = ValidateState(s); !valid.ok()) {
        return valid;
    }
    out = std::move(s);
    return {};
}

// ---- Receipts ---------------------------------------------------------------

CodecResult EncodeReceipts(std::span<const EdgeReceipt> receipts, std::vector<std::uint8_t>& out) {
    if (receipts.size() > kMaxReceiptsPerBlock) {
        return Fail(CodecStatus::TooLarge, "receipts");
    }
    for (const EdgeReceipt& receipt : receipts) {
        if (receipt.sequence == 0) {
            return Fail(CodecStatus::BadRange, "receipt.sequence");
        }
        const auto status = static_cast<std::uint8_t>(receipt.status);
        if (status < static_cast<std::uint8_t>(EdgeStatus::Pending) ||
            status > static_cast<std::uint8_t>(EdgeStatus::Refused)) {
            return Fail(CodecStatus::BadRange, "receipt.status");
        }
        if (static_cast<std::uint8_t>(receipt.reason) >
            static_cast<std::uint8_t>(EdgeReason::HostRefused)) {
            return Fail(CodecStatus::BadRange, "receipt.reason");
        }
    }
    std::vector<std::uint8_t> bytes;
    bytes.reserve(3 + receipts.size() * kEncodedReceiptBytes);
    Writer w(bytes);
    w.U8(kReceiptWireVersion);
    w.U16(static_cast<std::uint16_t>(receipts.size()));
    for (const EdgeReceipt& receipt : receipts) {
        w.U32(receipt.sequence);
        w.U8(static_cast<std::uint8_t>(receipt.status));
        w.U8(static_cast<std::uint8_t>(receipt.reason));
        w.U8(receipt.host_code);
        w.U64(receipt.tick);
        w.U64(receipt.deadline);
    }
    out = std::move(bytes);
    return {};
}

CodecResult DecodeReceipts(std::span<const std::uint8_t> bytes, std::vector<EdgeReceipt>& out) {
    Reader r(bytes);
    const std::uint8_t version = r.U8();
    const std::uint16_t count = r.U16();
    if (r.failed()) {
        return Fail(CodecStatus::Truncated, "header");
    }
    if (version != kReceiptWireVersion) {
        return Fail(CodecStatus::BadVersion, "version");
    }
    if (count > kMaxReceiptsPerBlock) {
        return Fail(CodecStatus::TooLarge, "receipts");
    }
    if (r.remaining() != static_cast<std::size_t>(count) * kEncodedReceiptBytes) {
        return Fail(r.remaining() < static_cast<std::size_t>(count) * kEncodedReceiptBytes
                        ? CodecStatus::Truncated
                        : CodecStatus::TrailingBytes,
                    "receipts");
    }
    std::vector<EdgeReceipt> parsed;
    parsed.reserve(count);
    for (std::uint16_t i = 0; i < count; ++i) {
        EdgeReceipt receipt;
        receipt.sequence = r.U32();
        const std::uint8_t status = r.U8();
        const std::uint8_t reason = r.U8();
        receipt.host_code = r.U8();
        receipt.tick = r.U64();
        receipt.deadline = r.U64();
        if (receipt.sequence == 0) {
            return Fail(CodecStatus::BadRange, "receipt.sequence");
        }
        if (status < static_cast<std::uint8_t>(EdgeStatus::Pending) ||
            status > static_cast<std::uint8_t>(EdgeStatus::Refused)) {
            return Fail(CodecStatus::BadRange, "receipt.status");
        }
        if (reason > static_cast<std::uint8_t>(EdgeReason::HostRefused)) {
            return Fail(CodecStatus::BadRange, "receipt.reason");
        }
        receipt.status = static_cast<EdgeStatus>(status);
        receipt.reason = static_cast<EdgeReason>(reason);
        parsed.push_back(receipt);
    }
    out = std::move(parsed);
    return {};
}

std::uint64_t HashBytes(std::span<const std::uint8_t> bytes) noexcept {
    std::uint64_t hash = 14695981039346656037ull;
    for (const std::uint8_t byte : bytes) {
        hash ^= byte;
        hash *= 1099511628211ull;
    }
    return hash;
}

} // namespace luminumbra::body
