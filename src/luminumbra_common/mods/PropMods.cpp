#include "PropMods.h"
#include "../props/PropCodec.h"
#include "../scripting/SimScriptHost.h"

#include <charconv>
#include <set>

namespace luminumbra::mods {
namespace {
using namespace Luminumbra::Props;
using namespace Luminumbra::Props::Codec;
constexpr std::size_t source_bytes = 65536, code_limit = 16384;
constexpr std::uint32_t call_fuel = 4096, call_queries = 16, call_draws = 8, call_commands = 8,
                        tick_calls = 32;
constexpr std::uint32_t tick_fuel = 131072, tick_queries = 512, tick_commands = 256;
constexpr auto names = std::to_array<std::string_view>({"state.get",
                                                        "rng.next",
                                                        "state.set",
                                                        "drive.request",
                                                        "verb.request",
                                                        "port.emit",
                                                        "timer.schedule",
                                                        "feedback.request"});
void Binding(Writer& w, const PropBinding& b) {
    Require(!b.owner.empty() && b.hook <= PropHook::Remove);
    w.blob(b.owner, 128);
    w.id(b.kit);
    w.id(b.part);
    w.id(b.slot);
    w.put(static_cast<std::uint8_t>(b.hook));
}
void Metadata(Writer& w, const ModManifest& m) {
    w.blob(m.id, 128);
    w.blob(m.version, 128);
    w.put(static_cast<std::uint8_t>(m.tier));
    for (auto relations : {m.dependencies, m.incompatible_with}) {
        std::ranges::sort(relations, {}, &ModDependency::id);
        w.count(relations.size(), kMaxModRelations);
        for (const auto& dep : relations) {
            w.blob(dep.id, 128);
            w.blob(dep.version, kMaxManifestBytes);
            w.put<std::uint8_t>(dep.optional);
        }
    }
    for (auto hints : {m.load_after, m.load_before}) {
        std::ranges::sort(hints);
        w.count(hints.size(), kMaxModRelations);
        for (const auto& id : hints)
            w.blob(id, 128);
    }
}
std::string Gameplay(const PropPackage& p) {
    Writer w{"luminumbra.prop_mod.authority.v1"};
    Metadata(w, p.manifest);
    w.blob(p.gameplay, 64);
    Require(p.gameplay.empty() || IsDigest(p.gameplay));
    w.count(p.slots.size(), 4096);
    for (const auto& [key, slot] : p.slots) {
        Binding(w, key);
        Require(key.owner == p.manifest.id);
        for (auto mask : slot.ids)
            w.put(mask);
        w.put<std::uint8_t>(slot.required);
    }
    w.count(p.scripts.size(), 4096);
    std::map<PropBinding, const PropSource*> sorted;
    std::size_t total = 0;
    for (const auto& script : p.scripts) {
        Require(script.source.size() <= source_bytes && !script.source.empty() &&
                script.version == 1 && script.digest == Digest(script.source) &&
                sorted.emplace(script.binding, &script).second);
        total += script.source.size();
        Require(total <= 4096 * source_bytes);
    }
    for (const auto& [b, script] : sorted) {
        Binding(w, b);
        w.put(script->version);
        w.put(script->capabilities);
        w.digest(script->digest);
    }
    return Digest(w.bytes);
}

// Closed, straight-line Luau call statements. Only a single query is allowed
// as a value. The parser has no recursive production or evaluator fallback.
struct Parser {
    std::string_view text;
    void space() {
        while (!text.empty() &&
               std::string_view(" \t\n\r").find(text.front()) != std::string_view::npos)
            text.remove_prefix(1);
    }
    bool eat(std::string_view token) {
        space();
        if (!text.starts_with(token))
            return false;
        text.remove_prefix(token.size());
        return true;
    }
    std::int32_t number() {
        space();
        std::int32_t value{};
        const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
        Require(result.ec == std::errc{});
        text.remove_prefix(static_cast<std::size_t>(result.ptr - text.data()));
        return value;
    }
    PropOp operation() {
        for (std::size_t i = 0; i < names.size(); ++i)
            if (eat(names[i]))
                return static_cast<PropOp>(i);
        throw Invalid{};
    }
};
} // namespace

std::string PropMods::Fingerprint(const PropPackage& p) {
    try {
        std::string error;
        Require(p.manifest.Validate(error));
        Writer w{"luminumbra.prop_mod.delivery.v1"};
        w.digest(Gameplay(p));
        w.count(p.assets.size(), 4096);
        for (const auto& [name, asset] : p.assets) {
            Require(asset.kind <= PropPayload::Kind::Texture && asset.bytes > 0 &&
                    asset.bytes <= 256u * 1024 * 1024);
            if (asset.kind == PropPayload::Kind::Json)
                Require(asset.bytes <= 1024 * 1024);
            w.id(name);
            w.put(static_cast<std::uint8_t>(asset.kind));
            w.put(asset.bytes);
            w.digest(asset.digest);
        }
        return Digest(w.bytes);
    } catch (const Invalid&) {
        return {};
    }
}

PropMods::Program PropMods::Compile(const PropSource& script, const PropSlot& slot) {
    Parser p{script.source};
    std::uint32_t used = 0;
    Program code;
    const auto operand = [&](PropOp op) {
        Require(p.eat("("));
        const auto n = p.number();
        Require(n >= 0 && n < 32);
        const auto id = static_cast<std::uint32_t>(n);
        Require((slot.ids[static_cast<unsigned>(op)] & (1u << id)) != 0);
        if (op == PropOp::Timer)
            Require(id < 8);
        used |= Grant(op);
        return id;
    };
    p.space();
    while (!p.text.empty()) {
        const auto op = p.operation();
        const auto id = operand(op);
        std::int32_t value = 0;
        bool query = false;
        if (op >= PropOp::Set) {
            Require(p.eat(","));
            p.space();
            if (p.text.starts_with("state.get") || p.text.starts_with("rng.next")) {
                const auto read = p.operation();
                code.push_back({read, operand(read), 0, false});
                Require(p.eat(")"));
                query = true;
            } else
                value = p.number();
        }
        Require(p.eat(")"));
        code.push_back({op, id, value, query});
        Require(code.size() <= code_limit);
        p.space();
    }
    Require(used && used == script.capabilities);
    return code;
}

bool PropMods::Resolve(std::span<const PropPackage> packages,
                       const PropPolicy& policy,
                       std::string& error) {
    try {
        error = "prop.package.limit";
        Require(packages.size() <= 32 && packages.size() == policy.size());
        std::vector<ModPackage> verified;
        std::size_t members = 0;
        std::uint64_t bytes = 0;
        std::map<PropBinding, PropSlot> slots;
        for (const auto& p : packages) {
            error = "prop.package.tier";
            const auto tier = p.manifest.tier;
            Require(tier == ModTier::SimData || tier == ModTier::SimScript ||
                    tier == ModTier::ClientCosmetic);
            if (tier == ModTier::SimScript)
                Require(p.assets.empty() && p.gameplay.empty() && p.slots.empty() &&
                        !p.scripts.empty());
            else
                Require(p.scripts.empty() && !p.assets.empty());
            if (tier == ModTier::ClientCosmetic)
                Require(p.gameplay.empty() && p.slots.empty());
            if (tier == ModTier::SimData)
                Require(IsDigest(p.gameplay));
            error = "prop.package.pin";
            const auto delivery = Fingerprint(p);
            Require(!delivery.empty() && policy.contains(p.manifest.id) &&
                    delivery == policy.at(p.manifest.id).delivery);
            const auto& approval = policy.at(p.manifest.id);
            Require(approval.grants.size() == p.scripts.size());
            members += p.assets.size() + p.scripts.size();
            for (const auto& entry : p.assets)
                bytes += entry.second.bytes;
            for (const auto& script : p.scripts)
                bytes += script.source.size();
            Require(members <= 4096 && bytes <= (std::uint64_t{16} << 30));
            for (const auto& entry : p.slots)
                Require(slots.insert(entry).second);
            ModPackage package;
            package.manifest = p.manifest;
            for (std::size_t i = 0; i < 32; ++i) {
                const auto* begin = delivery.data() + 2 * i;
                Require(std::from_chars(begin, begin + 2, package.content_hash[i], 16).ec ==
                        std::errc{});
            }
            verified.push_back(std::move(package));
        }
        ModSolution solution;
        if (!ModDependencySolver::Solve(verified, solution, error))
            return false;
        // No incoming ordering edge from a cosmetic package can delay a
        // gameplay package, even if the edge is only a load-order hint.
        error = "prop.package.dependency";
        std::set<std::string> cosmetics;
        for (const auto& p : packages)
            if (p.manifest.tier == ModTier::ClientCosmetic)
                cosmetics.insert(p.manifest.id);
        for (const auto& p : packages) {
            const auto& m = p.manifest;
            if (m.tier == ModTier::ClientCosmetic) {
                for (const auto& id : m.load_before)
                    Require(!policy.contains(id) || cosmetics.contains(id));
            } else {
                for (const auto& id : m.load_after)
                    Require(!cosmetics.contains(id));
                for (const auto& dep : m.dependencies)
                    Require(!cosmetics.contains(dep.id));
            }
        }
        PropMods next;
        Writer delivery{"prop.delivery.v1"}, authority{"prop.authority.v1"},
            scripts{"prop.script.v1"};
        for (auto i : solution.order) {
            const auto& p = packages[i];
            const auto& manifest = p.manifest;
            const auto& approval = policy.at(manifest.id);
            next.m_order.push_back(manifest.id);
            delivery.digest(approval.delivery);
            if (manifest.tier == ModTier::ClientCosmetic)
                continue;
            const auto projection = Gameplay(p);
            authority.digest(projection);
            if (manifest.tier == ModTier::SimScript)
                scripts.digest(projection);
            for (const auto& script : p.scripts) {
                error = "prop.script.grant";
                const auto& b = script.binding;
                Require(slots.contains(b) && approval.grants.contains(b) &&
                        (approval.grants.at(b) & script.capabilities) == script.capabilities &&
                        std::ranges::any_of(manifest.dependencies, [&](const ModDependency& d) {
                            return d.id == b.owner && !d.optional;
                        }));
                error = "prop.script.program";
                Require(next.m_programs.emplace(b, Compile(script, slots.at(b))).second);
                next.m_capabilities |= script.capabilities;
            }
        }
        error = "prop.script.required";
        for (const auto& [binding, slot] : slots)
            Require(!slot.required || next.m_programs.contains(binding));
        next.m_delivery = Digest(delivery.bytes);
        next.m_authority = Digest(authority.bytes);
        next.m_scripts = Digest(scripts.bytes);
        *this = std::move(next);
        error.clear();
        return true;
    } catch (const Invalid&) {
        return false;
    }
}

PropResult PropMods::Dispatch(const PropBinding& binding,
                              const PropCall& view,
                              PropMeter& meter,
                              Luminumbra::scripting::SimCommandBuffer& journal) const noexcept {
    using namespace Luminumbra::scripting;
    static_assert(sizeof(SimScriptCall) + sizeof(PropCall) <= 65536);
    static_assert(SimCommandBuffer::kMaxCommands == tick_commands);
    const auto found = m_programs.find(binding);
    if (!view.self || found == m_programs.end())
        return {PropDispatch::Denied, 0};
    if (meter.calls >= tick_calls || meter.instructions > tick_fuel - call_fuel ||
        meter.queries > tick_queries - call_queries ||
        meter.commands > tick_commands - call_commands ||
        journal.commands().size() > tick_commands - call_commands)
        return {PropDispatch::Deferred, 0};
    ++meter.calls;
    std::uint32_t draws = 0, queries = 0, commands = 0;
    const auto result = SimScriptHost::Run(
        [&](SimScriptCall& call) {
            std::int32_t value = 0;
            for (const auto& instruction : found->second) {
                if (meter.instructions >= tick_fuel)
                    return SimScriptStatus::BudgetExceeded;
                if (instruction.op == PropOp::Read || instruction.op == PropOp::Random) {
                    if (!call.consume(1))
                        return SimScriptStatus::BudgetExceeded;
                    ++meter.instructions;
                    if (queries == call_queries)
                        return SimScriptStatus::BudgetExceeded;
                    ++queries;
                    ++meter.queries;
                    if (instruction.op == PropOp::Random) {
                        if (draws == call_draws)
                            return SimScriptStatus::BudgetExceeded;
                        value = view.random[instruction.id][draws++];
                        ++meter.draws;
                    } else
                        value = view.state[instruction.id];
                    continue;
                }
                if (commands == call_commands || !call.remaining_fuel())
                    return SimScriptStatus::BudgetExceeded;
                // Private proposal events only. The receiver rechecks ordinary verb,
                // ownership, range and capacity rules before next-tick application.
                SimCommand proposal;
                proposal.kind = SimCommandKind::EmitEvent;
                proposal.target = view.self;
                proposal.key = (static_cast<std::uint64_t>(instruction.op) << 32) | instruction.id;
                const auto word =
                    std::bit_cast<std::uint32_t>(instruction.use_query ? value : instruction.value);
                proposal.payload_size = 4;
                for (unsigned i = 0; i < 4; ++i)
                    proposal.payload[i] = static_cast<std::byte>((word >> (8 * i)) & 255u);
                if (!call.stage(proposal))
                    return SimScriptStatus::BudgetExceeded;
                ++meter.instructions;
                ++commands;
                ++meter.commands;
            }
            return SimScriptStatus::Succeeded;
        },
        call_fuel,
        journal);
    if (result != SimScriptStatus::Succeeded)
        return {PropDispatch::Limit, 0};
    return {PropDispatch::Proposed, draws};
}
} // namespace luminumbra::mods
