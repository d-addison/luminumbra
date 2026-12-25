#pragma once

// LREC1 session replay stream (engine-generic; NO client/game deps).
//
// WHY THIS EXISTS (research Area 2 takeaway 8): deterministic lockstep makes
// session replay nearly free -- a recording is just (world boot parameters +
// the per-tick input stream + periodic world_hash checkpoints). The checkpoints
// make a replay SELF-VERIFYING: replaying the recorded inputs from the recorded
// boot parameters must reproduce the exact same world_hash at every checkpoint;
// the first mismatch localizes a desync to a tick (and, via the  sub-
// hashes, to a subsystem). This is precisely Factorio's primary desync-repro
// tool, and  (lockstep transport) will dump LREC1 streams on desync.
//
// DESIGN INVARIANTS (binding, from the deterministic runtime contract sections 7 + 13):
//  - TICK-INDEXED records, NEVER frame-indexed (regression review): the simulation
//    clock's wall-clock catch-up / frame-drop telemetry is excluded by design.
//    A record's tick index is the authoritative simulation tick it applies to.
//  - Deterministic serialization: fixed-width little-endian integers only, no
//    platform-dependent types (no size_t/long on the wire, no struct padding,
//    no float bit-twiddling -- hashes travel as their hex strings).
//  - Append-on-record, sequential read on playback.
//  - Truncation-robust: every record is length-framed AND the stream carries a
//    trailer; a truncated tail is DETECTED (a short/again-truncated read fails
//    loudly) rather than silently accepted.
//  - Versioned: LREC1 streams stamp the engine version; playback refuses a
//    version mismatch loudly (Factorio replays break silently across versions;
//    we refuse instead).
//
// Versions 3–8 retain opaque inputs. The body family validates the entire
// consumed set against the declared boot roster before any world is created.

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <fstream>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../HashCheckpoint.h"
#include "../core/IntegerPrimitives.h"
#include "../mods/PackageIdentity.h"
#include "../world/AuthorityBootDescriptor.h"
#include "RegionScheduleTrace.h"

namespace Luminumbra::Persistence {
class ReplayPairReadGuard;
}

namespace Luminumbra::world {
class GameSession;
struct WorldCalendar;
} // namespace Luminumbra::world

namespace Luminumbra::Replay {

// On-wire constants. Allocate a new version on incompatible layout changes;
// existing version layouts remain frozen (determinism discipline section 13).
inline constexpr char kLrec1Magic[5] = {'L', 'R', 'E', 'C', '1'};
inline constexpr std::uint16_t kLrec1Version = 3;
// Legacy complete/suffix family, with frozen byte-identical layouts.
inline constexpr std::uint16_t kLrec1ElidedVersion = 4;
// Opt-in complete/suffix family with a bounded authority boot descriptor.
// Fresh authority recordings use this family; legacy layouts remain frozen.
inline constexpr std::uint16_t kLrec1BootVersion = 5;
inline constexpr std::uint16_t kLrec1BootElidedVersion = 6;
// Schedule-only complete/suffix family: the frozen 3/4 layout followed by a
// u32 little-endian length and canonical WSC1 bytes after preset_content_hash.
inline constexpr std::uint16_t kLrec1WeatherVersion = 7;
inline constexpr std::uint16_t kLrec1WeatherElidedVersion = 8;
// Consumed body ticks and boot descriptor v2. Version 10 is diagnostic only.
inline constexpr std::uint16_t kLrec1BodyVersion = 9;
inline constexpr std::uint16_t kLrec1BodyElidedVersion = 10;
// In the file only: a header with a package list, which holds one of the versions above.
// ReplayHeader::version is always that inner version. Without packages, files keep it too.
inline constexpr std::uint16_t kLrec1PackagesVersion = 11;
[[nodiscard]] inline bool BodyVersion(std::uint16_t version) {
    return version == kLrec1BodyVersion || version == kLrec1BodyElidedVersion;
}
[[nodiscard]] inline bool HasBootDescriptor(std::uint16_t version) {
    return version == kLrec1BootVersion || version == kLrec1BootElidedVersion ||
           BodyVersion(version);
}
[[nodiscard]] inline bool SupportedVersion(std::uint16_t version) {
    return version >= kLrec1Version && version <= kLrec1BodyElidedVersion;
}
[[nodiscard]] inline bool WeatherVersion(std::uint16_t version) {
    return version == kLrec1WeatherVersion || version == kLrec1WeatherElidedVersion;
}
// Suffixes require separate admission: they cannot boot from a seed.
[[nodiscard]] inline bool PlaybackVersion(std::uint16_t version) {
    return version == kLrec1Version || version == kLrec1ElidedVersion ||
           version == kLrec1BootVersion || version == kLrec1BootElidedVersion ||
           WeatherVersion(version) || version == kLrec1BodyVersion;
}
[[nodiscard]] inline bool ElidedVersion(std::uint16_t version) {
    return version == kLrec1ElidedVersion || version == kLrec1BootElidedVersion ||
           version == kLrec1WeatherElidedVersion || version == kLrec1BodyElidedVersion;
}
inline constexpr char kLrec1Trailer[8] = {'L', 'R', 'E', 'C', 'E', 'N', 'D', '1'};
// Upper word 1 tags a resolved uint32 seed in the existing u64 header slot.
inline constexpr std::uint64_t kResolvedSeedTag = UINT64_C(1) << 32;

// Record type tags (u8 on the wire).
enum class RecordType : std::uint8_t {
    Input = 0x01,        // per-tick input set (may be empty -- valid + compact)
    Checkpoint = 0x02,   // world_hash + authoritative sub-hashes at a tick
    ElidedPrefix = 0x03, // versions 4/6/8/10 diagnostic suffix: tick and removed-prefix digest
};

// Session boot parameters -- everything ServerWorldRunner boots from, so a
// replay can reconstruct the identical session. Stored in the LREC1 header.
struct ReplayHeader {
    std::uint16_t version = kLrec1Version;
    std::uint16_t tick_rate_hz = 30; // canonical fixed tick rate
    // Server recordings store kResolvedSeedTag | resolved uint32 seed (conversion
    // version 1); seed_string preserves the original input. Other headers resolve
    // seed_string with legacy conversion. Legacy strtoull returns 0 or UINT64_MAX
    // when stoull cannot parse the text, so it cannot collide with the tag. A legacy
    // numeric seed with upper word 1 already has the same resolved low word.
    // Engine-generic legacy lockstep callers may store untagged numeric seeds.
    std::uint64_t seed = 0;
    std::string seed_string;
    std::string preset;            // preset name (worlds/atlas/presets/<preset>.json)
    std::uint64_t preset_hash = 0; // fnv1a64 of the preset name (provenance; bump-detect)
    std::string start_world_hash;  // world_hash at tick 0 (post-boot, pre-tick)
    std::uint32_t surface_radius = 4;
    std::uint32_t collision_radius = 2;
    std::string engine_version; // luminumbra::core::GetEngineVersionString()
    std::string system_config_identity;
    // Same opaque content identity as Hello. Preserve the complete captured
    // value, including any simulation binding after the resolved preset hash.
    std::string preset_content_hash;
    // Required only for versions 5/6 and 9/10; absent in every other version.
    std::optional<world::AuthorityBootDescriptor> authority_boot = std::nullopt;
    // Canonical WSC1, at most 856 bytes; present only in versions 7/8.
    std::string weather_schedule;
    // The script packages of the session, in load order. Playback needs the same ones.
    std::vector<luminumbra::mods::PackageIdentity> packages = {};

    [[nodiscard]] const BodyReplayBoot* BodyBoot() const {
        if (!authority_boot.has_value() || !authority_boot->bodies.has_value())
            return nullptr;
        return &*authority_boot->bodies;
    }
};

// Shared producer capture. Workload fields (rosters, anchor policy and parked
// budget) come from the caller; effective simulation settings come from session.
// Schedule-only headers can reconstruct only the default workload. Returns the
// first unsupported workload setting, or an empty view for the default workload.
[[nodiscard]] std::string_view
UnsupportedScheduledWorkload(const world::AuthorityBootDescriptor& workload);
[[nodiscard]] world::AuthorityBootDescriptor
CaptureReplayBoot(const world::GameSession& session,
                  std::uint32_t seed,
                  const world::WorldCalendar& calendar,
                  world::AuthorityBootDescriptor workload = {});
[[nodiscard]] ReplayHeader CaptureReplayHeader(const world::GameSession& session,
                                               std::uint32_t surface_radius,
                                               std::uint32_t collision_radius,
                                               world::AuthorityBootDescriptor workload = {});

// Establish refusal before attempting publication: own a failure companion or
// retire the retained generation. Complete clears only this attempt's companion,
// after payload publication. A failed precondition never attempts publication.
class ReplayFinalization {
public:
    ReplayFinalization(const std::string& destination, const std::string& message);
    ~ReplayFinalization();
    ReplayFinalization(const ReplayFinalization&) = delete;
    ReplayFinalization& operator=(const ReplayFinalization&) = delete;
    [[nodiscard]] bool ready() const;
    [[nodiscard]] bool Complete();

private:
    struct State;
    std::unique_ptr<State> m_state;
};

// Playback admission, required in addition to start/checkpoint hashes.
// Descriptor versions additionally require an exact effective boot comparison by the consumer.
enum class ConfigurationRefusal {
    None,
    IncompatibleConfiguration,
    SimulationContentIdentityMismatch
};

[[nodiscard]] bool ValidBootHeader(const ReplayHeader& header);

[[nodiscard]] inline bool ConfigurationMatches(const ReplayHeader& header,
                                               const std::string& live_identity,
                                               const std::string& live_preset_hash,
                                               ConfigurationRefusal* refusal = nullptr) {
    auto reason = ConfigurationRefusal::None;
    if (!PlaybackVersion(header.version) ||
        HasBootDescriptor(header.version) != header.authority_boot.has_value() ||
        BodyVersion(header.version) != (header.BodyBoot() != nullptr) ||
        (BodyVersion(header.version) && !ValidBootHeader(header)) ||
        (header.authority_boot && header.authority_boot->system_config_identity != live_identity) ||
        WeatherVersion(header.version) != !header.weather_schedule.empty() ||
        live_identity.empty() || header.system_config_identity != live_identity) {
        reason = ConfigurationRefusal::IncompatibleConfiguration;
    } else if (live_preset_hash.empty() || header.preset_content_hash != live_preset_hash) {
        reason = ConfigurationRefusal::SimulationContentIdentityMismatch;
    }
    if (refusal)
        *refusal = reason;
    return reason == ConfigurationRefusal::None;
}

// Versions 3–8 preserve the transport's opaque blob, including zero bytes.
// Body versions require exactly one encoded BodyTickRecord per consumed tick.
struct InputRecord {
    std::uint64_t tick = 0;
    std::vector<std::uint8_t> inputs;
};

// One checkpoint record: the world_hash + authoritative sub-hashes at a tick.
// Mesh is EXCLUDED per the  caveat (it is a derived render artifact that
// legitimately differs across save/load; authoritative state = terrain/water/
// entities). Hashes are stored as their hex strings (no float/endianness risk).
using CheckpointRecord = HashCheckpoint;

// Owns the parsed header and ordered records, with an explicit truncation flag.
struct ReplayContents {
    ReplayHeader header;
    std::vector<InputRecord> inputs;           // tick-ordered as recorded
    std::vector<CheckpointRecord> checkpoints; // tick-ordered as recorded
    std::uint64_t tick_count = 0;              // from the trailer
    bool truncated = false;                    // tail did not parse cleanly
    bool trailer_present = false;              // a valid trailer was found
    std::uint64_t elided_through_tick = 0;     // nonzero => diagnostic suffix only
    std::uint64_t elided_prefix_digest = 0;    // FNV-1a over elided record bytes
};

// --- Writer: append-on-record. ----------------------------------------------
// Usage: construct with the header (writes it immediately), RecordInput once per
// tick, RecordCheckpoint at checkpoint ticks, then Finalize to patch the tick
// count and append the trailer. Recording IO is buffered in memory and flushed
// to disk by Finalize/Close so it never sits on the simulation hot path.
class ReplayWriter {
public:
    ReplayWriter();
    ~ReplayWriter();
    ReplayWriter(const ReplayWriter&) = delete;
    ReplayWriter& operator=(const ReplayWriter&) = delete;

    // Begins a new stream into `path`, writing the header. Returns false on IO
    // failure. The path's parent directory is created if needed.
    bool Open(const std::string& path, const ReplayHeader& header);

    // Recovers and reads an existing replay under the directory guard, then
    // opens an empty writer with its header. Keeps ownership through standalone
    // Finalize; successful Open or destruction also releases it. Paired Finalize
    // refuses this mode and releases ownership.
    // Refusal returns nullopt and leaves the writer closed.
    std::optional<ReplayContents> OpenForReplacement(const std::string& path);

    // Appends a per-tick input record. `inputs` empty is valid.
    void RecordInput(std::uint64_t tick, const std::vector<std::uint8_t>& inputs);

    // Appends a checkpoint record.
    void RecordCheckpoint(const CheckpointRecord& checkpoint);

    // Patches the header tick_count, appends the trailer, and flushes to disk.
    // Returns false on IO failure. After Finalize the writer is closed.
    bool Finalize(std::uint64_t tick_count);
    // Finalizes a recoverable replay/trace pair. Null removes a stale trace;
    // refusal preserves both previous files, including their exact bytes.
    bool Finalize(std::uint64_t tick_count, const RegionScheduleTrace* trace);

    [[nodiscard]] std::uint64_t InputRecordCount() const {
        return m_input_count;
    }
    [[nodiscard]] std::uint64_t CheckpointRecordCount() const {
        return m_checkpoint_count;
    }

private:
    bool Finish(std::uint64_t tick_count, const std::string* trace_bytes, bool paired);
    std::string m_path;
    std::vector<std::uint8_t> m_buffer; // header + records, flushed on Finalize
    std::uint64_t m_input_count = 0;
    std::uint64_t m_checkpoint_count = 0;
    std::optional<BodyTickCursor> m_body_cursor;
    std::uint64_t m_body_checkpoint = 0;
    bool m_open = false;
    std::unique_ptr<const Persistence::ReplayPairReadGuard> m_replacement_guard;
};

// Automatic lockstep diagnostics. Buffered disk segments retain all unconfirmed
// ticks and a rolling suffix (1024 ticks or 64 MiB, whichever is reached first).
// Segments contain at most 1024 ticks / 64 MiB, except a single larger tick.
// No simulation callback or per-record flush is needed. Segments are closed
// before deletion on every platform; destruction removes the working directory.
// Finalize writes a normal LREC1, with an explicit ElidedPrefix record when the
// seed alone cannot reconstruct the suffix. Such an artifact is diagnostic only.
// A whole-tick sink. Calls are serialized by QueuedReplayRecorder; implementations
// may perform blocking I/O here, never in the simulation's enqueue operation.
// Regional recording requires 29 additional private segment bytes per tick within
// max_tick_bytes. Published replay bytes and elided-prefix digests exclude them.
class ReplayTickSink {
public:
    virtual ~ReplayTickSink() = default;
    virtual bool Configure(std::size_t max_tick_bytes, std::uint64_t unconfirmed_ticks) = 0;
    virtual bool
    Open(const std::string& destination, const ReplayHeader& header, bool regions = false) = 0;
    virtual bool RecordTick(std::uint64_t tick,
                            const std::vector<std::uint8_t>& inputs,
                            const std::array<std::string_view, 4>* hashes,
                            std::uint64_t confirmed_tick,
                            std::string_view schedule_digest = {}) = 0;
    virtual bool Finalize(const std::string& destination,
                          std::uint64_t tick_count,
                          std::uint64_t divergence_tick) = 0;
    virtual void Close() = 0;
    [[nodiscard]] virtual std::size_t RetainedBytes() const = 0;
    [[nodiscard]] virtual std::size_t ByteLimit() const = 0;
    [[nodiscard]] virtual std::size_t SegmentCount() const = 0;
    // Bounded text naming the step that refused the most recent Open and the OS
    // error it saw. Empty before the first Open and after every successful Open.
    [[nodiscard]] virtual std::string_view OpenRefusal() const {
        return {};
    }
};

class BoundedReplayRecorder final : public ReplayTickSink {
public:
    static constexpr std::size_t kSegmentTicks = 1024;
    static constexpr std::size_t kSegmentBytes = std::size_t{64} * 1024 * 1024;
    // Fixed capacity of the Open refusal text, including its terminator. Paths
    // and OS messages contribute only a bounded tail so one refusal never
    // allocates or grows and always keeps its error category and code.
    static constexpr std::size_t kOpenRefusalBytes = 512;

    BoundedReplayRecorder() = default;
    ~BoundedReplayRecorder() override;
    BoundedReplayRecorder(const BoundedReplayRecorder&) = delete;
    BoundedReplayRecorder& operator=(const BoundedReplayRecorder&) = delete;

    // Checks the disk bound before any recording allocation: unconfirmed_ticks
    // * max_tick_bytes + three segments (a segment may hold one maximum tick).
    bool Configure(std::size_t max_tick_bytes, std::uint64_t unconfirmed_ticks) override;
    bool
    Open(const std::string& destination, const ReplayHeader& header, bool regions = false) override;
    bool RecordTick(std::uint64_t tick,
                    const std::vector<std::uint8_t>& inputs,
                    const std::array<std::string_view, 4>* hashes,
                    std::uint64_t confirmed_tick,
                    std::string_view schedule_digest = {}) override;
    bool Finalize(const std::string& destination,
                  std::uint64_t tick_count,
                  std::uint64_t divergence_tick) override;
    void Close() override;

    [[nodiscard]] std::size_t RetainedBytes() const override {
        return m_bytes;
    }
    [[nodiscard]] std::size_t ByteLimit() const override {
        return m_byte_limit;
    }
    [[nodiscard]] std::size_t SegmentCount() const override {
        return m_segments.size();
    }
    [[nodiscard]] std::string_view OpenRefusal() const override {
        return {m_open_refusal.data(), m_open_refusal_length};
    }

private:
    struct Segment {
        std::string path;
        std::uint64_t last_tick = 0;
        std::uint64_t digest = 0;
        std::size_t bytes = 0;
        std::size_t ticks = 0;
    };
    bool Prune(std::uint64_t tick, std::uint64_t confirmed_tick);
    // Records the length of the refusal text just formatted into m_open_refusal
    // and returns false so Open can refuse in one statement.
    bool Refused(int formatted);

    bool m_regions = false;
    ReplayHeader m_header;
    std::optional<BodyTickCursor> m_body_cursor;
    std::uint64_t m_body_checkpoint = 0;
    std::string m_directory;
    std::ofstream m_output;
    std::deque<Segment> m_segments;
    std::size_t m_max_tick_bytes = 0;
    std::size_t m_byte_limit = 0;
    std::size_t m_bytes = 0;
    std::uint64_t m_digest = Core::kFnv1a64StandardBasis;
    std::uint64_t m_elided_tick = 0;
    std::uint64_t m_elided_digest = Core::kFnv1a64StandardBasis;
    std::uint64_t m_last_tick = 0;
    std::array<char, kOpenRefusalBytes> m_open_refusal{};
    std::size_t m_open_refusal_length = 0;
};

// Ordered recording on one existing JobSystem worker. Open is a setup operation;
// RecordTick only retains immutable, already-encoded inputs and checkpoint strings.
// Outstanding work (including the active tick) is bounded by both 4096 ticks and
// max(64 MiB, maximum encoded tick) bytes, plus fixed-size queue metadata. Full
// queues latch failure without waiting: simulation never depends on disk progress.
// Finalize drains accepted ticks and establishes refusal with a .incomplete
// companion containing the first rejected/failed tick and reason, or by retiring
// the previous artifact if companion publication fails. Close drains then removes
// working files; an in-sync shutdown does not publish an artifact.
class QueuedReplayRecorder {
public:
    static constexpr std::size_t kQueueTicks = 4096;
    static constexpr std::size_t kQueueBytes = std::size_t{64} * 1024 * 1024;
    struct QueueLimits {
        std::size_t bytes = 0;
        std::size_t ticks = kQueueTicks;
    };

    QueuedReplayRecorder();
    explicit QueuedReplayRecorder(std::unique_ptr<ReplayTickSink> sink);
    ~QueuedReplayRecorder();
    QueuedReplayRecorder(const QueuedReplayRecorder&) = delete;
    QueuedReplayRecorder& operator=(const QueuedReplayRecorder&) = delete;

    // Optional smaller queue budgets are useful for callers with tighter memory
    // limits. Zero bytes selects the default above; ticks must be in [1,4096].
    bool Configure(std::size_t max_tick_bytes, std::uint64_t unconfirmed_ticks);
    bool Configure(std::size_t max_tick_bytes, std::uint64_t unconfirmed_ticks, QueueLimits limits);
    bool Open(const std::string& destination, const ReplayHeader& header, bool regions = false);
    bool RecordTick(std::uint64_t tick,
                    std::shared_ptr<const std::vector<std::uint8_t>> inputs,
                    std::shared_ptr<const CheckpointRecord> checkpoint,
                    std::uint64_t confirmed_tick,
                    std::string_view schedule_digest = {});
    // Explicit blocking lifecycle barrier, never called by the tick path.
    bool Flush();
    bool Finalize(const std::string& destination,
                  std::uint64_t tick_count,
                  std::uint64_t divergence_tick);
    void Close();

    [[nodiscard]] const char* FailureReason() const;
    // Why the most recent Open was refused: this recorder's own precondition or
    // the sink's bounded refusal text. Empty before the first and after a
    // successful Open. Read it on the thread that called Open.
    [[nodiscard]] std::string_view OpenRefusal() const;
    // Const snapshots published after each whole-tick sink operation. Flush
    // before comparing them with files on disk.
    [[nodiscard]] std::size_t RetainedBytes() const;
    [[nodiscard]] std::size_t ByteLimit() const;
    [[nodiscard]] std::size_t SegmentCount() const;
    [[nodiscard]] std::size_t PendingTicks() const;
    [[nodiscard]] std::size_t PendingBytes() const;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

// --- Reader: sequential read on playback. -----------------------------------

// Admission limits for the owned result, independent of encoded file size,
// recorder queues, and opaque input encoding. Defaults support 1 GiB of field
// bytes and one million records; callers can explicitly budget larger recordings.
// Record vectors retain at most twice the record limit in slots (three times
// during growth). No whole-file or per-frame payload buffer is retained.
// Allocator bookkeeping is additional.
struct ReplayReadLimits {
    std::uint64_t field_bytes = std::uint64_t{1} << 30;
    std::size_t records = 1'000'000;
};

// The one-argument ReadReplay uses the defaults above. Frozen versions 3–6, opaque
// blobs (including blobs larger than 64 MiB), sparse ticks, and field encodings
// are unchanged. Limits do not constrain tick values or the encoded file size.
// Admission, resource, seek, read, and allocation failures return nullopt;
// Malformed 3/4/7/8 record tails retain their parsed prefix with truncated=true.
// Versions 5/6 and 9/10 require a valid descriptor and a complete, exact stream.
// Versions 7/8 require a valid canonical WSC1 schedule before publishing any state.
std::optional<ReplayContents> ReadReplay(const std::string& path);
std::optional<ReplayContents> ReadReplay(const std::string& path, ReplayReadLimits limits);

// Reads a seekable binary provider from offset zero through its measured end.
// The caller retains ownership and must prevent concurrent modification. Stream
// exceptions are contained by the same refusal boundary as file reads.
std::optional<ReplayContents> ReadReplay(std::istream& input, ReplayReadLimits limits = {});
// Diagnostic overloads. Versions 5/6 and 9/10 reject every malformed tail atomically;
// versions 3/4/7/8 retain parsed-prefix/truncated behaviour.
std::optional<ReplayContents>
ReadReplay(const std::string& path, ReplayReadLimits limits, std::string& error);
std::optional<ReplayContents>
ReadReplay(std::istream& input, ReplayReadLimits limits, std::string& error);

// Returns the input record for `tick`, or nullptr if none was recorded. O(n)
// scan; replay drives ticks in order so callers typically iterate `inputs`.
const InputRecord* FindInput(const ReplayContents& contents, std::uint64_t tick);

// Returns the checkpoint record for `tick`, or nullptr if none was recorded.
const CheckpointRecord* FindCheckpoint(const ReplayContents& contents, std::uint64_t tick);

// fnv1a-64 over bytes, returned as a 16-char lowercase hex string. Shared so the
// header preset_hash uses the same stable algorithm as the world hashes.
std::string Fnv1a64Hex(const std::string& text);

} // namespace Luminumbra::Replay
