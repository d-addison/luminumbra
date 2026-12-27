#include "body/MeleeClock.h"

#include "animation/ActionPose.h"
#include "body/HeldMotion.h"
#include "body/TraversalAdmission.h"

#include <algorithm>
#include <utility>

namespace luminumbra::body {
namespace {
constexpr auto kGuardIndex = VerbIndex(verbs::kHandling, verbs::kGuard);
static_assert(kGuardIndex >= 0 && kGuardIndex < 64);
constexpr auto kGuardHold = 1ULL << kGuardIndex;

struct Timing {
    std::uint8_t windup, release, recovery, buffer;
};
constexpr std::array<Timing, 3> kDirectional{{{9, 6, 10, 5}, {7, 5, 8, 4}, {11, 7, 12, 6}}};

Timing Windows(BipedPreset preset, MeleeScheme scheme, Strike variant) {
    const auto base = kDirectional[static_cast<std::size_t>(preset)];
    if (scheme == MeleeScheme::FiveWay)
        return {10, 6, 9, 6};
    if (scheme == MeleeScheme::Simple)
        return variant == Strike::Heavy ? Timing{12, 7, 12, base.buffer}
                                        : Timing{6, 4, 7, base.buffer};
    return base;
}

const ResolvedFeature* Select(const BodyProfile& profile, MeleeScheme& scheme) {
    const auto* f = profile.find("melee");
    if (!f || !f->module || f->api_major != kFeatureApiMajor || f->api_minor > kFeatureApiMinor ||
        f->state_schema != kMeleeSchema || f->state_bytes != kMeleeBytes ||
        f->residency != FeatureResidency::Authority || f->phase != 2 ||
        f->writes != (kWriteConstraint | kWriteCost) || f->events < kMeleeHitLimit ||
        f->queries < kHeldCastBudget || !f->module_verbs)
        return nullptr;
    scheme = MeleeScheme::Directional;
    for (const auto& p : f->params) {
        if ((p.name != "five_way_flag" && p.name != "simple_flag") ||
            (p.value != 0 && p.value != 1))
            return nullptr;
        if (!p.value)
            continue;
        if (scheme != MeleeScheme::Directional)
            return nullptr;
        scheme = p.name == "five_way_flag" ? MeleeScheme::FiveWay : MeleeScheme::Simple;
    }
    return f;
}

template<class State, class Visit>
void Fields(State& s, Visit field) {
    field(s.scheme);
    field(s.phase);
    field(s.variant);
    field(s.action);
    field(s.start);
    field(s.elapsed);
    field(s.sector);
    field(s.stance);
    field(s.windup);
    field(s.release);
    field(s.recovery);
    field(s.progress);
    field(s.spent);
    field(s.morph);
    field(s.cancel);
    field(s.link);
    field(s.follow);
    field(s.next_sector);
    field(s.guard);
    field(s.guard_age);
    field(s.reply);
    field(s.counter);
    field(s.reaction);
    field(s.remaining);
    field(s.injured);
    field(s.broken);
    field(s.hit_count);
    for (auto& hit : s.hits) {
        field(hit.target.kind);
        field(hit.target.id);
        field(hit.target.generation);
        field(hit.ordinal);
    }
}

bool Valid(const MeleeState& s, std::uint64_t tick, BipedPreset preset) {
    const auto max = s.scheme == MeleeScheme::FiveWay ? 5 : kSectorMax;
    if (s.phase > MeleePhase::Reset || s.variant > Strike::Master ||
        s.reaction > Reaction::Knockdown || s.sector == 0 || s.sector > max || !s.stance ||
        s.stance > max || s.hit_count > s.hits.size() || s.link > 3 || s.reply > 4 ||
        s.counter > 5 || s.guard_age > 3 || (!s.guard && s.guard_age) || s.injured > 1 ||
        s.broken > 1 || (s.reaction == Reaction::None) != (s.remaining == 0) ||
        (s.follow == 0) != (s.next_sector == 0) || s.next_sector > max ||
        (s.follow && (s.phase != MeleePhase::Recovery || !s.link || s.link >= 3)) ||
        s.start > tick || s.progress > s.release)
        return false;
    for (std::size_t i = 0; i < s.hits.size(); ++i) {
        if (i >= s.hit_count) {
            if (s.hits[i] != MeleeHit{})
                return false;
        } else if (!s.hits[i].target.valid() ||
                   std::count(s.hits.begin(), s.hits.end(), s.hits[i]) != 1)
            return false;
    }
    if (s.phase == MeleePhase::Ready)
        return !s.action && !s.start && !s.elapsed && !s.hit_count;
    if (!s.action || !s.start)
        return false;
    if (s.phase == MeleePhase::Reset)
        return s.cancel && s.elapsed < 3;
    const auto times = Windows(preset, s.scheme, s.variant);
    const bool reply = s.variant == Strike::Riposte || s.variant == Strike::Master;
    if (s.windup != (reply ? std::max(3, times.windup - 2) : times.windup) ||
        s.release != times.release ||
        (s.recovery != times.recovery && s.recovery != times.recovery + 2))
        return false;
    return s.elapsed < (s.phase == MeleePhase::Windup    ? s.windup
                        : s.phase == MeleePhase::Release ? s.release
                                                         : s.recovery);
}

LegalityVerdict Refuse(MeleeRefusal reason) {
    return LegalityVerdict::Refuse(static_cast<std::uint8_t>(reason));
}

void Ready(MeleeState& s) {
    s.phase = MeleePhase::Ready;
    s.action = s.elapsed = s.link = s.next_sector = s.hit_count = s.progress = 0;
    s.start = s.follow = 0;
    s.hits = {};
}

bool Busy(const BodyProfile& profile, const BodyState& previous) {
    if (!previous.action_id)
        return false;
    if (profile.find("traversal"))
        return true;
    return !profile.find("ground.actions") ||
           !SampleActionPose(ActiveGroundAction(previous), previous.action_phase).hands_free;
}
} // namespace

bool ReadMelee(const BodyProfile& profile, const BodyState& state, MeleeState& out) {
    MeleeState s;
    const auto* f = Select(profile, s.scheme);
    const auto preset = MotionPreset(profile);
    if (!f || !preset)
        return false;
    const auto scheme = s.scheme;
    const auto it = std::find_if(state.modules.begin(),
                                 state.modules.end(),
                                 [&](const auto& slice) { return slice.module_id == f->module; });
    if (it == state.modules.end()) {
        if (state.tick)
            return false;
    } else {
        if (it->version != kMeleeSchema || it->bytes.size() != kMeleeBytes)
            return false;
        std::size_t offset = 0;
        Fields(s, [&]<class T>(T& field) {
            std::uint64_t value = 0;
            for (std::size_t i = 0; i < sizeof(T); ++i)
                value |= static_cast<std::uint64_t>(it->bytes.at(offset++)) << (8 * i);
            field = static_cast<T>(value);
        });
        if (offset != kMeleeBytes || s.scheme != scheme || !Valid(s, state.tick, *preset))
            return false;
    }
    out = s;
    return true;
}

bool WriteMelee(const BodyProfile& profile, const MeleeState& memory, BodyState& state) {
    MeleeScheme scheme{};
    const auto* f = Select(profile, scheme);
    const auto preset = MotionPreset(profile);
    if (!f || !preset || memory.scheme != scheme || !Valid(memory, state.tick, *preset))
        return false;
    ModuleSlice slice{f->module, kMeleeSchema, {}};
    slice.bytes.reserve(kMeleeBytes);
    Fields(memory, [&](auto field) {
        for (std::size_t i = 0; i < sizeof(field); ++i)
            slice.bytes.push_back(
                static_cast<std::uint8_t>(static_cast<std::uint64_t>(field) >> (8 * i)));
    });
    if (slice.bytes.size() != kMeleeBytes)
        return false;
    auto& modules = state.modules;
    const auto it =
        std::lower_bound(modules.begin(), modules.end(), f->module, [](const auto& m, auto id) {
            return m.module_id < id;
        });
    if (it != modules.end() && it->module_id == f->module)
        *it = std::move(slice);
    else if (modules.size() < profile.limits.modules)
        modules.insert(it, std::move(slice));
    else
        return false;
    return true;
}

Defense MeleeState::Defend(std::uint8_t incoming) const {
    if (broken)
        return Defense::Broken;
    if (!guard)
        return Defense::Open;
    if (guard_age >= 3)
        return Defense::Block;
    if (scheme == MeleeScheme::FiveWay && stance == incoming && guard_age < 2)
        return Defense::Perfect;
    return Defense::Parry;
}

bool MeleeState::Contains(MeleeHit hit) const {
    return std::find(hits.begin(), hits.end(), hit) != hits.end();
}

bool MeleeState::Record(MeleeHit hit) {
    if (!hit.target.valid() || hit_count >= hits.size() || Contains(hit))
        return false;
    hits[hit_count++] = hit;
    return true;
}

void MeleeState::Parried(std::uint8_t incoming) {
    const auto defense = Defend(incoming);
    if (defense == Defense::Parry || defense == Defense::Perfect) {
        reply = 4;
        counter = defense == Defense::Perfect ? incoming : 0;
    }
}

void MeleeState::Stop() {
    if (phase == MeleePhase::Release || phase == MeleePhase::Windup) {
        phase = MeleePhase::Recovery;
        elapsed = 0;
    }
    link = next_sector = 0;
    follow = 0;
}

void MeleeState::GoDown() {
    Ready(*this);
    React(Reaction::Knockdown, 2, false, false);
}

void MeleeState::React(Reaction kind, std::uint8_t duration, bool leg, bool guard_break) {
    if (leg)
        injured = 1;
    if (guard_break)
        broken = 1;
    if (kind > reaction || (kind == reaction && duration > remaining)) {
        reaction = kind;
        remaining = duration;
    }
    if (kind >= Reaction::Stagger) {
        Stop();
        guard = guard_age = reply = counter = 0;
    }
}

bool MeleeClock::Begin(const BodyProfile& profile,
                       const BodyState& previous,
                       const MeleeRules& rules,
                       BodyLoad load,
                       MeleeState* initial) {
    *this = {};
    BodyModifiers modifiers;
    const auto preset = MotionPreset(profile);
    if (!preset || previous.tick == UINT64_MAX || rules.heavy_cost < rules.light_cost ||
        !ReadMelee(profile, previous, state) || state.spent > rules.heavy_cost ||
        std::any_of(
            rules.combo.begin(), rules.combo.end(), [](auto v) { return v < 1 || v > 5; }) ||
        std::any_of(
            rules.opposing.begin(), rules.opposing.end(), [](auto v) { return v < 1 || v > 5; }) ||
        !ResolveResources(profile, load, previous, modifiers))
        return false;
    if (initial)
        *initial = state;
    module_ = profile.find("melee")->module;
    rules_ = rules;
    tick_ = previous.tick + 1;
    preset_ = *preset;
    buffer_ = Windows(preset_, state.scheme, Strike::Light).buffer;
    stamina_ = previous.stamina;
    resources_ = modifiers.stamina_enabled;
    extra_ = static_cast<std::uint8_t>(modifiers.recovery_ticks);
    // Clear any saved follow-up before advancing recovery can start and charge it.
    if (load.condition.down)
        state.GoDown();
    busy_ = Busy(profile, previous) || state.remaining;
    if (state.guard && state.guard_age < 3)
        ++state.guard_age;

    auto& s = state;
    if (s.phase != MeleePhase::Ready)
        ++s.elapsed;
    if (s.phase == MeleePhase::Windup && s.elapsed == s.windup) {
        s.phase = MeleePhase::Release;
        s.elapsed = 0;
    } else if (s.phase == MeleePhase::Release && s.elapsed == s.release) {
        s.phase = MeleePhase::Recovery;
        s.elapsed = 0;
    } else if (s.phase == MeleePhase::Reset && s.elapsed == 3) {
        Ready(s);
    } else if (s.phase == MeleePhase::Recovery && s.elapsed == s.recovery) {
        const auto follow = s.follow;
        const auto sector = s.next_sector;
        const auto link = static_cast<std::uint8_t>(s.link + 1);
        Ready(s);
        if (follow && !busy_)
            (void)Start(follow, sector, Strike::Light, link);
    }
    from_ = s.progress;
    return true;
}

bool MeleeClock::Owns(const BodyEdge& edge) const {
    return (edge.verb_namespace == verbs::kHandling &&
            (edge.verb == verbs::kMelee || edge.verb == verbs::kGuard)) ||
           (edge.verb_namespace == verbs::kModule && edge.module == module_);
}

bool MeleeClock::Charge(std::uint16_t amount) {
    if (resources_ && amount > stamina_ - debit_)
        return false;
    if (resources_)
        debit_ = static_cast<std::uint16_t>(debit_ + amount);
    return true;
}

LegalityVerdict
MeleeClock::Start(std::uint32_t sequence, std::uint8_t sector, Strike variant, std::uint8_t link) {
    const auto cost = variant == Strike::Heavy ? rules_.heavy_cost : rules_.light_cost;
    if (!Charge(cost))
        return Refuse(MeleeRefusal::Stamina);
    auto& s = state;
    Ready(s);
    s.phase = MeleePhase::Windup;
    s.action = sequence;
    s.start = tick_;
    s.sector = sector;
    s.variant = variant;
    s.link = link;
    s.spent = cost;
    s.morph = s.cancel = s.guard = s.guard_age = s.counter = s.reply = 0;
    const auto times = Windows(preset_, s.scheme, variant);
    const auto cut = variant == Strike::Riposte || variant == Strike::Master ? 2 : 0;
    s.windup = static_cast<std::uint8_t>(std::max(3, times.windup - cut));
    s.release = times.release;
    s.recovery = static_cast<std::uint8_t>(times.recovery + extra_);
    return LegalityVerdict::Start();
}

LegalityVerdict MeleeClock::Apply(const QueuedEdge& queued) {
    const auto& e = queued.edge;
    auto& s = state;
    const bool handling = e.verb_namespace == verbs::kHandling;
    const bool guard = handling && e.verb == verbs::kGuard;
    const auto verb = static_cast<MeleeVerb>(e.verb);
    const bool heavy = !handling && verb == MeleeVerb::Heavy;
    const bool attack = (handling && !guard) || heavy;
    const bool five = s.scheme == MeleeScheme::FiveWay;
    const bool simple = s.scheme == MeleeScheme::Simple;
    if (e.target || e.seat || e.sector > (five ? 5 : kSectorMax) ||
        (attack && !simple && !e.sector) || ((handling || heavy) && e.addressed))
        return Refuse(MeleeRefusal::Payload);
    if (queued.receipt_tick > tick_ || tick_ - queued.receipt_tick >= buffer_)
        return Refuse(MeleeRefusal::Window);
    if (busy_)
        return LegalityVerdict::Wait();
    const auto left = s.recovery - s.elapsed;
    if (guard) {
        if (s.guard)
            return Refuse(MeleeRefusal::Committed);
        if (s.phase != MeleePhase::Ready && !(s.phase == MeleePhase::Recovery && left <= 3))
            return LegalityVerdict::Wait();
        Ready(s);
        s.guard = e.sequence;
        s.guard_age = 0;
        return LegalityVerdict::Start();
    }
    if (attack) {
        if (s.phase != MeleePhase::Ready)
            return LegalityVerdict::Wait();
        const auto sector = simple ? std::uint8_t{1} : e.sector;
        const auto link = five && sector == rules_.combo[0] ? 1 : 0;
        return Start(e.sequence,
                     sector,
                     heavy     ? Strike::Heavy
                     : s.reply ? Strike::Riposte
                               : Strike::Light,
                     static_cast<std::uint8_t>(link));
    }
    if (verb == MeleeVerb::Select && five && e.sector && !e.addressed) {
        if (s.phase != MeleePhase::Ready)
            return Refuse(MeleeRefusal::Committed);
        s.stance = e.sector;
        return LegalityVerdict::Start();
    }
    if (verb == MeleeVerb::Counter && five && e.sector && !e.addressed) {
        if (s.phase != MeleePhase::Ready || !s.counter || s.reply < 3 ||
            e.sector != rules_.opposing[s.counter - 1u])
            return Refuse(MeleeRefusal::Window);
        return Start(e.sequence, e.sector, Strike::Master, 0);
    }
    if (!s.action || e.addressed != s.action)
        return Refuse(MeleeRefusal::Payload);
    if (verb == MeleeVerb::Chain && five && e.sector) {
        if (s.phase != MeleePhase::Recovery || left > 4 || s.follow)
            return Refuse(MeleeRefusal::Window);
        if (!s.hit_count || !s.link || s.link >= rules_.combo.size() ||
            e.sector != rules_.combo[s.link]) {
            s.link = 0;
            return Refuse(MeleeRefusal::Chain);
        }
        s.follow = e.sequence;
        s.next_sector = e.sector;
        return LegalityVerdict::Start();
    }
    if (s.phase != MeleePhase::Windup)
        return Refuse(MeleeRefusal::Committed);
    if (verb == MeleeVerb::Correct && five && e.sector && s.elapsed < 4) {
        s.sector = e.sector;
        s.link = e.sector == rules_.combo[0] ? 1 : 0;
        return LegalityVerdict::Start();
    }
    if (verb == MeleeVerb::Morph && !five && !simple && e.sector && !s.morph &&
        s.variant == Strike::Light && s.elapsed >= 1 && s.elapsed < s.windup - 2) {
        if (!Charge(static_cast<std::uint16_t>(rules_.heavy_cost - s.spent)))
            return Refuse(MeleeRefusal::Stamina);
        s.morph = e.sequence;
        s.sector = e.sector;
        s.spent = rules_.heavy_cost;
        s.variant = Strike::Heavy;
        return LegalityVerdict::Start();
    }
    const int limit = five ? 6 : simple ? s.windup / 2 : s.windup - 2;
    if (verb != (five ? MeleeVerb::Cancel : MeleeVerb::Feint) || e.sector || s.elapsed >= limit)
        return Refuse(MeleeRefusal::Window);
    s.phase = MeleePhase::Reset;
    s.cancel = e.sequence;
    s.elapsed = s.link = 0;
    return LegalityVerdict::Start();
}

LegalityVerdict MeleeClock::Legal(const LegalityQuery& query) const {
    if (!Owns(query.queued.edge) || query.tick != tick_)
        return Refuse(MeleeRefusal::Payload);
    auto trial = *this;
    for (const auto& started : query.started_this_tick) {
        if (!Owns(started.edge))
            return LegalityVerdict::Wait();
        if (trial.Apply(started).decision != EdgeDecision::Start)
            return Refuse(MeleeRefusal::Committed);
    }
    return trial.Apply(query.queued);
}

bool MeleeClock::Decide(const ResolvedTick& input) {
    if (input.tick != tick_)
        return false;
    bool tap = false;
    for (const auto& started : input.started) {
        if (!Owns(started.edge))
            continue;
        if (Apply(started).decision != EdgeDecision::Start)
            return false;
        if (started.edge.verb_namespace == verbs::kHandling && started.edge.verb == verbs::kGuard)
            tap = started.tap;
    }
    for (const auto& r : input.receipts)
        if (r.reason == EdgeReason::HostRefused &&
            r.host_code == static_cast<std::uint8_t>(MeleeRefusal::Chain))
            state.link = 0;
    if (!tap && !(input.next.ledger.carry.active_holds & kGuardHold))
        state.guard = state.guard_age = 0;
    if (state.reply && --state.reply < 3)
        state.counter = 0;
    if (state.remaining && !--state.remaining) {
        state.reaction = Reaction::None;
        state.broken = 0;
    }
    if (state.phase == MeleePhase::Release) {
        const int end = state.elapsed + 1;
        const int yaw = (input.input.held & kHeldFreeLook) ? 0 : input.input.look_yaw;
        const int steering =
            state.scheme == MeleeScheme::Directional ? (state.sector % 2 ? yaw : -yaw) : 0;
        const int shift = (steering > 0) - (steering < 0);
        state.progress = static_cast<std::uint8_t>(
            end == state.release ? end
                                 : std::clamp(end + shift,
                                              static_cast<int>(from_),
                                              static_cast<int>(state.release)));
    }
    return true;
}
} // namespace luminumbra::body
