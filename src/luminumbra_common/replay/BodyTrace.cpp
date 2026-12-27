#include "replay/BodyTrace.h"

#include "animation/RigCompanion.h"
#include "body/BipedGaits.h"
#include "core/EngineVersion.h"
#include "core/IntegerPrimitives.h"
#include "props/PropCodec.h"

#include <algorithm>
#include <stdexcept>

namespace Luminumbra::Replay {
namespace {
using namespace luminumbra::body;
using Props::Codec::Require;
using Props::Codec::Writer;
using Bytes = std::vector<std::uint8_t>;
constexpr std::array<std::string_view, 3> kPresets{"balanced", "agile", "milsim"};
constexpr std::size_t kBuildBytes = 256;
// Magic/version, two blob lengths, profile digest, frame count and integrity digest.
constexpr std::size_t kHeaderBytes = 6 + 8 + 64 + 4 + 64;

std::size_t FrameBytes(std::size_t input, std::size_t owners, bool edit) {
    // Tick blob, three view revisions and geometry, edit flag and optional edit.
    return 4 + input + 4 * 8 + 1 + (edit ? 4 + 64 : 0) + owners * 4;
}

const RigGeometry& Rig() {
    static const auto rig = [] {
        RigGeometry value;
        value.roles.resize(2);
        value.roles[0].id = "base";
        value.roles[1].id = "view";
        value.roles[1].parent = 0;
        value.eyeRoles = {1};
        value.viewOrigin = {0, 1700000, 90000};
        value.roles[1].local.position = value.viewOrigin;
        value.capabilities = kCapView | kCapBipedGait;
        value.envelope = {1800000, 150000, 350000};
        value.gait.push_back({"step", 1200000, {}});
        for (const auto height : {1800, 1200, 600}) {
            RigShape shape;
            shape.local.position.y = height * 500;
            shape.dimensions = {150000, height * 500 - 150000, 0};
            value.stances.push_back({std::to_string(height), {shape}});
        }
        return value;
    }();
    return rig;
}

const std::string& Modules() {
    static const auto digest = Sha256Hex(
        "grants.v1:patrol.v1:" + std::string(kBipedMovementPolicy) + ":stamina.v1:use.v1");
    return digest;
}

bool Valid(BodyTraceEdit edit) {
    return edit.use_ticks > 0 && edit.use_ticks <= 120 && edit.turn_mdeg > 0 &&
           edit.turn_mdeg <= 30000;
}

// Keep authority in the profile compiler. The trace only describes the
// arguments to this generated fixture. The mode and server are never editable.
struct Document {
    std::string json;
    ProfileInputs inputs{};

    Document(BipedPreset preset, std::uint32_t revision, BodyTraceEdit edit) {
        static const auto rig = Sha256Hex("base.view:1700,90/1800,1200,600/r150/stride1200");
        const auto name = kPresets.at(static_cast<std::size_t>(preset));
        json = "{\"schema\":\"luminumbra.body_profile.v1\",\"id\":\"trace.biped\",\"revision\":" +
               std::to_string(revision) + ",\"rig\":{\"plan\":\"biped\",\"authority\":\"" + rig +
               "\"},\"physical\":{\"mass_g\":80000,\"materials\":[1]},"
               "\"capabilities\":[\"biped_gait\"],"
               "\"features\":[{\"id\":\"motion." +
               std::string(name) +
               "\",\"module\":42,\"api\":{\"major\":1,\"minor\":0},"
               "\"state\":{\"schema\":1,\"bytes\":52},\"phase\":\"motion\",\"queries\":8,"
               "\"writes\":[\"root\",\"posture\",\"gait\",\"camera\",\"cost\"],"
               "\"params\":{\"turn_mdeg\":" +
               std::to_string(edit.turn_mdeg) +
               "}}, "
               "{\"id\":\"stamina\",\"module\":2,\"api\":{\"major\":1,\"minor\":0},\"phase\":"
               "\"cost\"},"
               "{\"id\":\"neutral\",\"module\":1,\"api\":{\"major\":1,\"minor\":0},"
               "\"state\":{\"schema\":1,\"bytes\":24},\"phase\":\"action\",\"cost\":100,"
               "\"params\":{\"use_ticks\":" +
               std::to_string(edit.use_ticks) +
               "},\"verbs\":[\"core.jump\",\"core.traverse\",\"handling.use\",\"handling.guard\","
               "\"handling.melee\"]}]}";
        inputs.profile = json;
        inputs.rig = &Rig();
        inputs.rig_authority = rig;
        inputs.mode = "{\"schema\":\"luminumbra.body_restriction.v1\",\"id\":\"dev\",\"assist_max_"
                      "ppm\":500000}";
        inputs.server =
            preset == BipedPreset::Milsim
                ? "{\"schema\":\"luminumbra.body_restriction.v1\",\"id\":\"server\",\"assist_max_"
                  "ppm\":0,\"camera\":[\"first_person\",\"free_look\"]}"
                : "{\"schema\":\"luminumbra.body_restriction.v1\",\"id\":\"server\",\"assist_max_"
                  "ppm\":250000,\"camera\":[\"first_person\",\"free_look\"]}";
    }
};

std::string Pins(std::uint32_t revision, BodyTraceEdit edit) {
    std::string pins = Modules();
    for (const auto preset : {BipedPreset::Balanced, BipedPreset::Agile, BipedPreset::Milsim}) {
        Document doc(preset, revision, edit);
        std::shared_ptr<const BodyProfile> profile;
        ProfileError error;
        if (!CompileBodyProfile(doc.inputs, profile, error))
            throw std::logic_error(error.rule + " " + error.message);
        pins += profile->authority_sha256;
    }
    return Sha256Hex(pins);
}

std::string_view AsText(const Bytes& bytes) {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

std::span<const std::uint8_t> AsBytes(std::string_view bytes) {
    return {reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()};
}

bool ValidView(Net::BodyProxyRevision view) {
    return view.terrain && view.supports && view.fields;
}

// Include the integer geometry, even when the revision IDs match. Conflicting
// duplicates would otherwise make FinalizeCandidates depend on gather order.
std::uint64_t Geometry(const Net::BodyPredictionProxy& proxy) {
    if (!ValidView(proxy.revision) || proxy.candidates.size() > kSweepCandidateBudget)
        return 0;
    auto sorted = proxy.candidates;
    std::ranges::sort(sorted, [](const auto& a, const auto& b) {
        return CompareTargets(a.target, b.target) < 0;
    });
    Writer out;
    out.put(proxy.revision.terrain);
    out.put(proxy.revision.supports);
    out.put(proxy.revision.fields);
    const SweepCandidate* last = nullptr;
    for (const auto& c : sorted) {
        if (last && last->target == c.target) {
            if (*last != c)
                return 0;
            continue;
        }
        last = &c;
        out.put(TargetDigest(c.target));
        out.put(static_cast<std::uint8_t>(c.kind));
        out.put(static_cast<std::uint8_t>(c.priority));
        for (auto axis : c.origin_mm)
            out.put(axis);
        out.put(c.yaw);
        for (auto point : {c.p, c.q, c.half_mm}) {
            out.put(point.x);
            out.put(point.y);
            out.put(point.z);
        }
        out.put(c.radius);
        for (auto axis : c.delta_mm)
            out.put(axis);
        out.put(c.delta_yaw);
    }
    return HashBytes(AsBytes(out.bytes));
}

bool Validate(const BodyTrace& trace, std::string& error) {
    Bytes boot;
    error = "trace.boot";
    if (!trace.boot.bodies || !world::EncodeAuthorityBootDescriptor(trace.boot, boot, error))
        return false;
    error = "trace.build";
    if (trace.build != luminumbra::core::GetEngineVersionString())
        return false;
    error = "trace.profiles";
    if (trace.profiles != Pins(1, {}))
        return false;
    error = "trace.count";
    if (trace.frames.empty() || trace.frames.size() > kMaxTraceTicks)
        return false;
    std::uint32_t epoch = 1;
    std::uint64_t tick = 0;
    std::size_t total = kHeaderBytes + trace.build.size() + boot.size();
    for (const auto& frame : trace.frames) {
        const auto where = " at tick " + std::to_string(++tick);
        error = "trace.tick" + where;
        if (frame.input.tick != tick)
            return false;
        error = "trace.edit" + where;
        if (frame.edit)
            ++epoch;
        if (frame.input.policy_epoch != epoch ||
            (frame.edit ? !Valid(*frame.edit) || frame.profiles != Pins(epoch, *frame.edit)
                        : !frame.profiles.empty()))
            return false;
        error = "trace.action_revision" + where;
        if (frame.action_revisions.size() != frame.input.sources.size() ||
            std::ranges::any_of(frame.action_revisions,
                                [epoch](auto r) { return !r || r > epoch; }))
            return false;
        error = "trace.view" + where;
        if (!ValidView(frame.view) || !frame.geometry)
            return false;
        error = "trace.input" + where;
        const auto bytes = EncodeBodyTick(frame.input);
        total += FrameBytes(bytes.size(), frame.action_revisions.size(), frame.edit.has_value());
        if (total > kMaxTraceBytes || bytes.empty() ||
            !frame.input.MatchesRoster(*trace.boot.bodies))
            return false;
    }
    error.clear();
    return true;
}

void Fold(std::uint64_t& hash, std::string_view bytes) {
    hash = Core::Fnv1a64(bytes.data(), bytes.size(), hash);
}
} // namespace

std::string EncodeBodyTrace(const BodyTrace& trace) {
    std::string error;
    Bytes boot;
    if (!Validate(trace, error) || !world::EncodeAuthorityBootDescriptor(trace.boot, boot, error))
        return {};
    Writer out;
    out.bytes = "BTRC";
    out.put(kBodyTraceVersion);
    out.blob(trace.build, kBuildBytes);
    out.blob(AsText(boot), world::AuthorityBootDescriptor::kMaxEncodedBytes);
    out.digest(trace.profiles);
    out.count(trace.frames.size(), kMaxTraceTicks);
    for (const auto& frame : trace.frames) {
        out.blob(AsText(EncodeBodyTick(frame.input)), kMaxBodyTickBytes);
        out.put(frame.view.terrain);
        out.put(frame.view.supports);
        out.put(frame.view.fields);
        out.put(frame.geometry);
        out.put(static_cast<std::uint8_t>(frame.edit.has_value()));
        if (frame.edit) {
            out.put(frame.edit->use_ticks);
            out.put(frame.edit->turn_mdeg);
            out.digest(frame.profiles);
        }
        for (auto revision : frame.action_revisions)
            out.put(revision);
    }
    out.digest(Sha256Hex(out.bytes));
    return out.bytes.size() <= kMaxTraceBytes ? std::move(out.bytes) : std::string{};
}

bool DecodeBodyTrace(std::string_view bytes, BodyTrace& out, std::string& error) {
    error = "trace.integrity";
    if (bytes.size() < 64 || bytes.size() > kMaxTraceBytes ||
        Sha256Hex(bytes.substr(0, bytes.size() - 64)) != bytes.substr(bytes.size() - 64))
        return false;
    try {
        Props::Codec::Reader in{bytes.substr(0, bytes.size() - 64)};
        error = "trace.version";
        Require(in.take(4) == "BTRC" && in.get<std::uint16_t>() == kBodyTraceVersion);
        BodyTrace trace;
        trace.build = in.blob(kBuildBytes);
        if (!world::DecodeAuthorityBootDescriptor(
                AsBytes(in.blob(world::AuthorityBootDescriptor::kMaxEncodedBytes)),
                trace.boot,
                error))
            return false;
        error = "trace.encoding";
        trace.profiles = in.digest();
        const auto count = in.count(kMaxTraceTicks);
        for (std::uint32_t i = 0; i < count; ++i) {
            auto& frame = trace.frames.emplace_back();
            Require(DecodeBodyTick(AsBytes(in.blob(kMaxBodyTickBytes)), frame.input));
            frame.view.terrain = in.get<std::uint64_t>();
            frame.view.supports = in.get<std::uint64_t>();
            frame.view.fields = in.get<std::uint64_t>();
            frame.geometry = in.get<std::uint64_t>();
            const auto edited = in.get<std::uint8_t>();
            Require(edited <= 1);
            if (edited) {
                frame.edit = BodyTraceEdit{in.get<std::uint16_t>(), in.get<std::uint16_t>()};
                frame.profiles = in.digest();
            }
            for (std::size_t j = 0; j < frame.input.sources.size(); ++j)
                frame.action_revisions.push_back(in.get<std::uint32_t>());
        }
        in.finish();
        if (!Validate(trace, error))
            return false;
        out = std::move(trace);
        return true;
    } catch (const Props::Codec::Invalid&) {
        return false;
    }
}

BodyTracePlayer::BodyTracePlayer(const world::AuthorityBootDescriptor& boot,
                                 body::BipedPreset preset,
                                 bool record,
                                 bool reverse_storage,
                                 std::span<const body::ProfilePeer> peers)
    : preset_(preset)
    , epochs_(Document(preset, 1, {}).inputs, Modules(), peers)
    , record_(record) {
    std::string error;
    Bytes bytes;
    if (!boot.bodies || !world::EncodeAuthorityBootDescriptor(boot, bytes, error) ||
        body::CompileStances(Rig(), stances_) != body::SweepFault::None)
        throw std::invalid_argument("trace.boot " + error);
    trace_.boot = boot;
    trace_.build = luminumbra::core::GetEngineVersionString();
    trace_.profiles = Pins(1, {});
    bytes_ = bytes.size() + trace_.build.size() + kHeaderBytes;
    inputs_ = body::HashBytes(bytes);
    digest_ = inputs_;
    for (const auto& member : boot.bodies->roster) {
        auto entry = detail::SpawnBody(*boot.bodies, member, {});
        entry.shapes = stances_.sets.front();
        registry_.Add(std::move(entry));
    }
    if (reverse_storage)
        std::ranges::reverse(registry_.entries());
}

body::ProfileError BodyTracePlayer::Stage(std::uint64_t tick, BodyTraceEdit edit) {
    if (!Valid(edit))
        return {"trace.range", "Use takes 1 to 120 ticks and turn takes 1 to 30000 millidegrees"};
    Document doc(preset_, epochs_.current().epoch + 1, edit);
    auto result = epochs_.Stage(tick, doc.inputs, Modules());
    if (result.rule.empty())
        pending_ = edit;
    return result;
}

body::ProfileError BodyTracePlayer::Admit(std::uint32_t peer,
                                          const body::ProfileOffer& offer,
                                          std::string_view refusal) {
    return epochs_.Admit(peer, offer, refusal);
}

namespace {
// The neutral input adapter owns exactly one slice. Keep the biped's memory
// on the last immutable publication until Decide, then compose both slices.
BodyState WithMotion(const BodyState& grant, const BodyRegistry& previous) {
    auto state = grant;
    const auto& slices = previous.Find(grant.key)->ledger.state().modules;
    if (slices.size() > 1)
        state.modules.push_back(slices.back());
    return state;
}

bool Use(const BodyEdge& edge) {
    return edge.verb_namespace == verbs::kHandling && edge.verb == verbs::kUse;
}

SweepFault Decide(const DecideInput& in,
                  BodyState& proposed,
                  Decision& decision,
                  const EpochBoundary& view,
                  const BipedStances& stances,
                  TraceOwner& sample) {
    const auto& active = *view.current.profile;
    const auto& pinned = *view.Action(in.key).profile;
    const auto motion = std::ranges::find_if(
        active.features, [](const auto& feature) { return feature.id.starts_with("motion."); });
    BipedModules modules{active, stances};
    modules.input.turn_cap =
        static_cast<std::int32_t>(RoundDiv(motion->params.front().value * 256, 1000));
    const auto fault = modules.Decide(in, proposed, decision);
    if (fault != SweepFault::None)
        return fault;
    // An isolated use window makes both the debit and the end boundary
    // observable without selecting an item, combat rule or live action.
    const auto* use = pinned.find("neutral");
    sample.action_revision = pinned.revision;
    sample.duration = static_cast<std::uint16_t>(use->params.front().value);
    for (const auto& started : in.resolved.started) {
        if (Use(started.edge)) {
            proposed.action_id = started.edge.sequence;
            proposed.action_start_tick = in.resolved.tick;
            decision.stamina_cost = static_cast<std::uint16_t>(decision.stamina_cost + use->cost);
        }
    }
    if (proposed.action_id) {
        const auto elapsed = in.resolved.tick - proposed.action_start_tick;
        if (elapsed + 1 >= sample.duration) {
            proposed.action_id = 0;
            proposed.action_start_tick = 0;
            proposed.action_phase = 0;
        } else {
            proposed.action_phase = static_cast<std::uint16_t>(elapsed + 1);
        }
    }
    return SweepFault::None;
}

std::string At(const std::string& field, std::uint64_t tick, BodyKey key) {
    return field + " at tick " + std::to_string(tick) + " owner " +
           std::to_string(static_cast<unsigned>(key.kind)) + "/" + std::to_string(key.id) + "/" +
           std::to_string(key.generation);
}
} // namespace

bool BodyTracePlayer::Advance(BodyTickRecord input,
                              const Net::BodyPredictionProxy& proxy,
                              std::string& error) {
    return Run(std::move(input), proxy, nullptr, error);
}

bool BodyTracePlayer::Run(BodyTickRecord input,
                          const Net::BodyPredictionProxy& proxy,
                          const BodyTraceFrame* expected,
                          std::string& error) {
    const auto tick = input.tick;
    if (!trace_.boot.bodies.has_value()) {
        error = "trace.boot";
        return false;
    }
    const auto& boot = *trace_.boot.bodies;
    const auto geometry = Geometry(proxy);
    if (!geometry ||
        (expected && (expected->view != proxy.revision || expected->geometry != geometry))) {
        error = "trace.view at tick " + std::to_string(tick);
        return false;
    }
    if (!work_.Begin(boot, tick, input.sources.size()) || !input.WithinLimits()) {
        error = "trace.input at tick " + std::to_string(tick);
        return false;
    }
    std::vector<TraceOwner> samples;
    auto sample = [&](body::BodyKey key) -> TraceOwner& {
        return *std::ranges::find(samples, key, &TraceOwner::key);
    };
    Bytes encoded;
    const auto prepare = [&](body::BodyRegistry& scratch,
                             const body::EpochBoundary& view,
                             body::StepHooks& hooks) {
        if (input.policy_epoch != view.current.epoch) {
            error = "trace.edit";
            return false;
        }
        for (auto index : scratch.SortedIndices()) {
            auto& entry = scratch.entries()[index];
            auto state = entry.ledger.state();
            auto& owner = samples.emplace_back();
            owner.key = state.key;
            if (expected && expected->action_revisions[samples.size() - 1] !=
                                view.Action(state.key).profile->revision) {
                error = "trace.action_revision";
                work_.owner = state.key;
                return false;
            }
            owner.from_mm = state.position_mm;
            state.modules.resize(1);
            entry.ledger = body::IntentLedger(std::move(state), view.current.profile->verbs);
        }
        if (!detail::StageBodyInputs(
                boot, trace_.boot.resolved_world_seed, scratch, input, work_, error))
            return false;
        for (auto& source : input.sources) {
            auto& entry = *scratch.Find(source.key);
            const auto& state = entry.ledger.state();
            entry.legality = [busy = state.action_id != 0](const body::LegalityQuery& query) {
                return busy && Use(query.queued.edge) ? body::LegalityVerdict::Wait()
                                                      : body::LegalityVerdict::Start();
            };
            // A7.3 previews all heads as legal. Recompute the terminal part
            // for the use window, retaining the original late admissions.
            const auto& history = entry.ledger.history();
            if (!history.empty()) {
                source.late_receipts = history;
                for (const auto& receipt : entry.ledger.Resolve(entry.legality).receipts) {
                    if (body::IsTerminal(receipt.status) &&
                        std::ranges::any_of(history, [&](const auto& pending) {
                            return pending.sequence == receipt.sequence &&
                                   pending.status == body::EdgeStatus::Pending;
                        }))
                        source.late_receipts.push_back(receipt);
                }
            }
        }
        if (expected && input != expected->input) {
            const auto mismatch = std::ranges::mismatch(input.sources, expected->input.sources);
            work_.owner = mismatch.in1->key;
            error =
                mismatch.in1->ai_digest != mismatch.in2->ai_digest ? "trace.ai" : "trace.receipt";
            return false;
        }
        encoded = EncodeBodyTick(input);
        if (encoded.empty()) {
            error = "trace.input";
            return false;
        }
        hooks.decide_modules =
            [&](const body::DecideInput& in, body::BodyState& proposed, body::Decision& out) {
                const auto prior = WithMotion(in.previous, registry_);
                return Decide(
                    {in.key, prior, in.resolved}, proposed, out, view, stances_, sample(in.key));
            };
        hooks.candidates = [&](const body::BodyKey& key,
                               const body::BodyState& state,
                               body::CandidateSet& set,
                               body::WorkBudget& budget) {
            auto& path = sample(key).proposed_mm;
            for (std::size_t axis = 0; axis < path.size(); ++axis)
                path[axis] = state.position_mm[axis] +
                             (static_cast<std::int64_t>(state.velocity_mm_s[axis]) +
                              state.position_residual[axis]) /
                                 body::kTickDivisor;
            return proxy.Gather(state, set, budget);
        };
        hooks.posture = [&](const body::DecideInput& in,
                            body::BodyState& proposed,
                            body::SweepShapeSet& shapes,
                            const body::CandidateSet& set,
                            body::WorkBudget& budget) {
            const body::BipedModules modules{*view.current.profile, stances_};
            const auto fault = modules.Posture(in, proposed, shapes, set, budget);
            sample(in.key).work = budget;
            return fault;
        };
        hooks.pose =
            [&](const body::BodyKey& key, const body::BodyState& state, body::PoseBoundary at) {
                if (at == body::PoseBoundary::Begin)
                    return body::DefaultPoseDigest(key, WithMotion(state, registry_), at);
                return body::DefaultPoseDigest(key, state, at);
            };
        return true;
    };
    error.clear();
    auto attempt = epochs_.Step(registry_, tick, prepare);
    if (attempt.step.status != body::StepStatus::Published) {
        if (error.empty())
            error = attempt.refusal.rule.empty()
                        ? std::string(body::SweepFaultName(attempt.step.fault))
                        : attempt.refusal.rule;
        error = At(error, tick, attempt.step.faulted.valid() ? attempt.step.faulted : work_.owner);
        return false;
    }
    work_.profile = epochs_.current().profile->authority_sha256;
    Writer proof;
    proof.digest(work_.profile);
    proof.put(geometry);
    proof.put(body::HashVisits(attempt.step.visits));
    proof.put(body::HashPublications(attempt.step.published));
    proof.put(body::HashRegistry(registry_));
    for (auto& owner : samples) {
        for (const auto& disposed : attempt.disposed)
            if (disposed.owner == owner.key)
                owner.receipts.push_back(disposed.receipt);
        const auto& history = registry_.Find(owner.key)->ledger.history();
        owner.receipts.insert(owner.receipts.end(), history.begin(), history.end());
        Bytes events;
        if (!body::EncodeReceipts(owner.receipts, events).ok())
            throw std::logic_error("Unencodable published receipts");
        proof.put(owner.action_revision);
        proof.put(owner.duration);
        proof.put(body::HashBytes(events));
    }
    Fold(inputs_, AsText(encoded));
    Fold(digest_, AsText(encoded));
    Fold(digest_, proof.bytes);
    if (record_) {
        const auto size = FrameBytes(encoded.size(), samples.size(), attempt.activated);
        if (trace_.frames.size() == kMaxTraceTicks || size > kMaxTraceBytes - bytes_) {
            // Recording pressure must never change an authority decision.
            record_ = false;
            trace_.frames.clear();
            error = "trace.capacity";
        } else {
            bytes_ += size;
            auto& frame = trace_.frames.emplace_back();
            frame.input = std::move(input);
            frame.view = proxy.revision;
            frame.geometry = geometry;
            for (const auto& owner : samples)
                frame.action_revisions.push_back(owner.action_revision);
            if (attempt.activated) {
                if (!pending_.has_value())
                    throw std::logic_error("Missing activated profile edit");
                frame.edit = pending_;
                frame.profiles = Pins(epochs_.current().epoch, pending_.value());
            }
        }
    }
    if (!epochs_.offer())
        pending_.reset();
    owners_ = std::move(samples);
    last_ = std::move(attempt);
    return true;
}

bool BodyTracePlayer::Play(const BodyTrace& trace,
                           const Net::BodyProxySource& source,
                           std::string& error,
                           const Observer& published) {
    if (epochs_.tick() || epochs_.offer() || trace_.boot != trace.boot || !source ||
        &trace == &trace_) {
        error = "trace.boot";
        return false;
    }
    if (!Validate(trace, error))
        return false;
    for (const auto& frame : trace.frames) {
        const auto tick = frame.input.tick;
        const auto proxy = source(tick);
        if (!proxy) {
            error = "trace.view at tick " + std::to_string(tick);
            return false;
        }
        if (frame.edit) {
            const auto refusal = Stage(tick, *frame.edit);
            if (!refusal.rule.empty()) {
                error = refusal.rule;
                return false;
            }
        }
        if (!Run(frame.input, *proxy, &frame, error))
            return false;
        if (published)
            published(*this);
    }
    return true;
}
} // namespace Luminumbra::Replay
