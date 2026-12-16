#pragma once

// Immutable body profiles (luminumbra.body_profile.v1).
//
// A profile is compiled once from layered JSON documents against a semantic rig
// (RigGeometry.h) and the intent ledger's verb table (BodyIntent.h):
//
//   built-in defaults -> base chain (root first) -> profile -> game mode -> server
//
// Base and profile layers may add, replace or disable features. The game mode
// and server layers are restriction layers (luminumbra.body_restriction.v1):
// each can only narrow what the layers before it permit, and any attempt to
// widen (re-enable a denied feature, raise a limit, add a camera mode, medium or
// capability) refuses the whole compile. A feature that loses a requirement
// (a denial, a missing rig role or socket, a missing capability, a disabled
// required feature or an unprovided service) is disabled with a diagnostic when
// it is optional and refuses the profile when it is mandatory.
//
// Compilation is transactional: a refusal leaves the destination untouched. The
// resolved authority (identity, rig pin, physical policy, effective
// capabilities, enabled features with their versions and parameters, policy,
// limits and verb support) is written as canonical little-endian bytes and
// hashed with SHA-256. Equivalent documents (reordered keys, reordered sets)
// produce identical bytes; meaningful arrays (materials, presentation clips)
// keep their order. Presentation never enters the authority digest and has its
// own visual digest.
//
// Neutral engine code: no client, renderer or gameplay header is included.

#include "body/IntentLedger.h"
#include "body/RigGeometry.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace luminumbra::body {

inline constexpr std::string_view kProfileSchema = "luminumbra.body_profile.v1";
inline constexpr std::string_view kRestrictionSchema = "luminumbra.body_restriction.v1";

// Feature API version the engine implements. A profile may declare an equal
// major and a minor no greater than this.
inline constexpr std::uint16_t kFeatureApiMajor = 1;
inline constexpr std::uint16_t kFeatureApiMinor = 0;

// Work limits for profile admission. A profile may lower these, never raise them.
inline constexpr std::size_t kMaxProfileFeatures = kMaxModuleSlices; // 32 active modules
inline constexpr std::size_t kMaxProfileDocumentBytes = 256 * 1024;
inline constexpr std::size_t kMaxProfileBaseDepth = 8;
inline constexpr std::size_t kMaxProfileCatalogue = 64;
inline constexpr std::size_t kMaxFeatureQueries = 64; // world casts per body per tick
inline constexpr std::size_t kMaxFeatureParams = 32;
inline constexpr std::size_t kMaxFeatureLinks = 16; // per list: after, before, requires, ...

// Per-session feature caps. The session hands one FeatureCaps value to profile
// compilation (ProfileInputs::caps) and to native plugin admission
// (NativePluginPolicy::caps), alongside its rules revision and residency, and
// both peers must use the same value. The defaults are the former fixed caps,
// so a session that sets nothing behaves exactly as before. A session may raise
// or lower each cap; zero or a value above its absolute ceiling refuses. A
// compiled profile binds non-default caps into its authority digest, so peers
// whose caps differ disagree on the body digest at admission.
inline constexpr std::uint16_t kDefaultPluginFeatures = 32;      // features one plugin registers
inline constexpr std::uint16_t kDefaultFeatureStateBytes = 1024; // declared state per feature
inline constexpr std::uint16_t kDefaultFeatureIdLength = 64;     // bytes in any profile/feature ID
inline constexpr std::uint16_t kDefaultFeatureEvents = 16; // events one feature settles per tick

// Absolute ceilings bound memory whatever the session asks for. One feature's
// state cannot exceed the owner state budget; IDs stay within the text bound.
inline constexpr std::uint16_t kPluginFeaturesCeiling = 256;
inline constexpr std::uint16_t kFeatureStateBytesCeiling =
    static_cast<std::uint16_t>(kMaxStateBytes);
inline constexpr std::uint16_t kFeatureIdLengthCeiling = 128;
inline constexpr std::uint16_t kFeatureEventsCeiling = 256;

struct FeatureCaps {
    std::uint16_t plugin_features = kDefaultPluginFeatures;
    std::uint16_t state_bytes = kDefaultFeatureStateBytes;
    std::uint16_t id_length = kDefaultFeatureIdLength;
    std::uint16_t events = kDefaultFeatureEvents;
    friend bool operator==(const FeatureCaps&, const FeatureCaps&) = default;
};

// Empty when every cap is within 1..ceiling; otherwise names the first bad cap.
[[nodiscard]] std::string FeatureCapsProblem(const FeatureCaps& caps);

// Fixed feature phases, in execution order. Ties inside a phase use ascending ID.
inline constexpr std::array<std::string_view, 5> kFeaturePhases{
    "intent", "motion", "action", "constraint", "cost"};

// Write channels. Root motion is arbitrated: several features may propose it
// and one proposal wins each tick. Exclusive channels admit one writer per
// profile. Shared channels combine in stable order (additive forces,
// intersected constraints, costs charged once).
enum FeatureWrite : std::uint32_t {
    kWriteRoot = 1u << 0,    // arbitrated: one root motion proposal per tick
    kWritePosture = 1u << 1, // exclusive
    kWriteGait = 1u << 2,    // exclusive
    kWriteAction = 1u << 3,  // exclusive
    kWriteCamera = 1u << 4,  // exclusive
    kWriteAdditive = 1u << 5,
    kWriteConstraint = 1u << 6,
    kWriteCost = 1u << 7,
};
inline constexpr std::uint32_t kExclusiveWrites =
    kWritePosture | kWriteGait | kWriteAction | kWriteCamera;
inline constexpr std::uint32_t kAllWrites = 0xFFu;

enum class FeatureResidency : std::uint8_t {
    Cosmetic = 0, // client presentation only; never part of authority
    Authority = 1,
};

enum BodyMedium : std::uint8_t {
    kMediumGround = 1u << 0,
    kMediumWater = 1u << 1,
    kMediumAir = 1u << 2,
};

enum CameraMode : std::uint8_t {
    kCameraFirstPerson = 1u << 0,
    kCameraThirdPerson = 1u << 1,
    kCameraFreeLook = 1u << 2,
    kCameraFixed = 1u << 3,
};
inline constexpr std::uint8_t kAllCameraModes = 0x0Fu;

struct ProfilePhysical {
    std::int32_t height_mm = 0;
    std::int32_t radius_mm = 0;
    std::int32_t step_mm = 0;
    std::int64_t mass_g = 0;
    std::uint8_t media = 0;               // BodyMedium bits
    std::vector<std::uint32_t> materials; // meaningful order (first is the default)
    friend bool operator==(const ProfilePhysical&, const ProfilePhysical&) = default;
};

struct ProfilePolicy {
    std::uint8_t camera = kAllCameraModes; // CameraMode bits
    std::int32_t assist_max_ppm = 1'000'000;
    friend bool operator==(const ProfilePolicy&, const ProfilePolicy&) = default;
};

struct ProfileLimits {
    std::uint32_t modules = kMaxProfileFeatures;
    std::uint32_t queued_edges = kMaxQueuedEdges;
    std::uint32_t edges_per_command = kMaxNewEdgesPerCommand;
    std::uint32_t command_bytes = kMaxCommandBytes;
    std::uint32_t state_bytes = kMaxStateBytes;
    std::uint32_t queries_per_tick = kMaxFeatureQueries;
    friend bool operator==(const ProfileLimits&, const ProfileLimits&) = default;
};

// Cosmetic only; hashed into the visual digest.
struct ProfilePresentation {
    std::vector<std::string> clips; // meaningful order
    std::string retarget;
    std::int32_t comfort_gain_ppm = 1'000'000;
    friend bool operator==(const ProfilePresentation&, const ProfilePresentation&) = default;
};

struct ProfileParam {
    std::string name; // ends in an explicit unit suffix (_mm, _mm_s, _g, _ticks, _ppm, ...)
    std::int64_t value = 0;
    friend bool operator==(const ProfileParam&, const ProfileParam&) = default;
};

// One enabled feature, resolved and sorted. Lists of IDs are sorted and unique.
struct ResolvedFeature {
    std::string id;
    std::uint16_t module = 0; // ledger module ID: ModuleSlice::module_id and BodyEdge::module
    std::uint16_t api_major = 0;
    std::uint16_t api_minor = 0;
    std::uint16_t state_schema = 0;
    std::uint16_t state_bytes = 0;
    FeatureResidency residency = FeatureResidency::Authority;
    std::uint8_t phase = 0;   // index into kFeaturePhases
    std::uint32_t writes = 0; // FeatureWrite bits
    std::uint16_t queries = 0;
    std::uint16_t events = 0;
    std::int32_t cost = 0;
    bool optional = false;
    std::uint64_t verbs = 0; // core/handling verbs by VerbIndex
    bool module_verbs = false;
    std::vector<std::string> after;
    std::vector<std::string> before;
    std::vector<std::string> requires_features;
    std::vector<std::string> excludes;
    std::vector<std::string> services; // required services
    std::vector<std::string> provides;
    std::vector<std::uint16_t> roles;   // indices into RigGeometry::roles, ascending
    std::vector<std::uint16_t> sockets; // indices into RigGeometry::sockets, ascending
    std::uint32_t capabilities = 0;     // RigCapability bits it requires
    std::vector<ProfileParam> params;   // sorted by name
    friend bool operator==(const ResolvedFeature&, const ResolvedFeature&) = default;
};

struct ProfileDiagnostic {
    std::string rule;    // e.g. "feature.denied", "rig.socket", "feature.requires"
    std::string feature; // the feature that was disabled
    std::string detail;
    friend bool operator==(const ProfileDiagnostic&, const ProfileDiagnostic&) = default;
};

struct BodyProfile {
    std::string id;
    std::uint32_t revision = 0;
    std::vector<std::string> lineage; // base chain, root first, ending with this profile
    RigPlan plan = RigPlan::Biped;
    std::string rig_authority; // pinned rig authority digest (lowercase SHA-256 hex)
    ProfilePhysical physical;
    std::uint32_t capabilities = 0;        // effective: requested & rig & restrictions
    std::vector<ResolvedFeature> features; // enabled only, ascending ID
    std::vector<std::string> disabled;     // ascending ID
    std::vector<ProfileDiagnostic> diagnostics;
    ProfilePolicy policy;
    ProfileLimits limits;
    FeatureCaps caps; // the session caps it was compiled under
    ProfilePresentation presentation;
    VerbSupport verbs; // effective verb support handed to the intent ledger

    std::vector<std::uint8_t> authority_bytes;
    std::string authority_sha256;
    std::vector<std::uint8_t> visual_bytes;
    std::string visual_sha256;

    [[nodiscard]] const ResolvedFeature* find(std::string_view feature_id) const noexcept;
};

struct ProfileError {
    std::string rule;
    std::string message;
};

struct ProfileInputs {
    std::string_view profile; // the profile document
    // Candidate base documents, looked up by ID. Unreferenced entries are still
    // parsed strictly; duplicate IDs refuse.
    std::span<const std::string_view> catalogue;
    std::string_view mode;   // optional restriction layer; empty when absent
    std::string_view server; // optional restriction layer; empty when absent
    const RigGeometry* rig = nullptr;
    std::string_view rig_authority;                  // the companion's authority digest for `rig`
    std::span<const std::string_view> host_services; // services the session host provides
    FeatureCaps caps;                                // the session's feature caps
};

// Compiles one immutable profile. On refusal `out` is unchanged.
[[nodiscard]] bool CompileBodyProfile(const ProfileInputs& inputs,
                                      std::shared_ptr<const BodyProfile>& out,
                                      ProfileError& error);

} // namespace luminumbra::body
