#include "PropState.h"
#include "../props/PropCodec.h"
#include "../systems/PropIsland.h"
#include <set>
#include <tuple>

namespace Luminumbra::Props {
namespace {
using namespace Codec;
constexpr std::uint32_t tags = static_cast<std::uint32_t>(Tag::Story);
constexpr std::uint32_t all = (1u << tags) - 1;
constexpr std::size_t max_roots = 128 * kPageCount;
constexpr std::size_t max_solver = Systems::PropIsland::kMaxBytes;
constexpr Id limit = Id{1} << 63;
constexpr std::size_t max_pending = 4096, window = 256;
constexpr std::uint16_t section_version = 1;
constexpr std::array<unsigned, tags> widths{
    16, 5, 4, 11, 5, 5, 5, 4, 6, 10, 6, 6, 7, 2, 4, 2, 5, 3, 1};
constexpr std::array<unsigned, tags> rows{
    8, 8, 128, 7, 8, 128, 64, 1, 8, 8, 1, 1, 8, 32, 1, 8, 16, 1, 1};
std::uint32_t Bit(Tag tag) {
    const auto i = static_cast<unsigned>(tag);
    // A direct throw keeps the bound visible to the static analyzer at any call depth.
    if (i < 1 || i > tags)
        throw Invalid{};
    return 1u << (i - 1);
}
std::uint32_t Mask(const Components& c) {
    std::uint32_t mask = 0;
    for (const auto& entry : c)
        mask |= Bit(entry.first);
    return mask;
}
void Pair(Writer& w, Region value) {
    w.put(value[0]);
    w.put(value[1]);
}
Region Pair(Reader& r) {
    return {r.get<std::int64_t>(), r.get<std::int64_t>()};
}
void Versions(Writer& w, const Identity& identity) {
    const auto last = (identity.capabilities & kStoryCapability) ? Tag::Story : Tag::Cursor;
    const auto count = static_cast<std::uint16_t>(last);
    w.put(count);
    for (unsigned i = 1; i <= count; ++i) {
        w.put(static_cast<std::uint16_t>(i));
        w.put(section_version);
    }
}
std::string Header(const Identity& identity) {
    Require(identity.codec == kStateVersion && identity.delta == kDeltaVersion &&
            identity.projection == kProjectionVersion && identity.pages == kPageCount &&
            identity.page_bytes == kPageBytes && identity.policy.cut <= Policy::Cut::Destroyer &&
            identity.policy.salvage <= Policy::Salvage::Depot &&
            identity.policy.adoption <= Policy::Adoption::Unexplored);
    Writer w{"luminumbra.prop_state.v1"};
    w.put(identity.codec);
    w.put(identity.delta);
    w.put(identity.projection);
    w.digest(identity.authority);
    w.digest(identity.baseline);
    w.digest(identity.simulation);
    w.digest(identity.scripts);
    w.put(identity.capabilities);
    w.put(identity.pages);
    w.put(identity.page_bytes);
    w.put(static_cast<std::uint8_t>(identity.policy.cut));
    w.put(static_cast<std::uint8_t>(identity.policy.salvage));
    w.put(static_cast<std::uint8_t>(identity.policy.adoption));
    Versions(w, identity);
    return std::move(w.bytes);
}

void CheckRow(Tag tag, const Row& row) {
    if (tag == Tag::Story) {
        Require(row.front() < (Id{1} << 40));
    }
    if (tag == Tag::Motion) {
        float q = 0;
        for (std::size_t i = 3; i < row.size(); ++i) {
            Require(row[i] <= UINT32_MAX);
            const auto v = std::bit_cast<float>(static_cast<std::uint32_t>(row[i]));
            Require(std::isfinite(v));
            if (i < 6)
                Require(std::abs(v) <= 0.0005f);
            else if (i < 10)
                q += v * v;
        }
        Require(std::abs(q - 1.0f) < 0.00001f);
    }
    if (tag == Tag::Body)
        Require(row[0] > 0 && row[0] <= 1000000000 && row[1] <= 30 && row[2] <= 1 && row[3] <= 5);
    if (tag == Tag::Custody)
        Require(row[0] > 0 && row[1] < 32 && row[2] < 64 && row[3] <= 1000 && row[4] > 0);
    if (tag == Tag::Exposure)
        for (unsigned i = 0; i < 8; ++i)
            Require(row[i] <= 1000);
    if (tag == Tag::Light)
        Require(row[0] <= 1000 && row[1] <= 2);
    if (tag == Tag::Script)
        Require(row[0] <= 2 && (row[0] != 0 || row[1] <= 1) &&
                (row[0] != 1 || row[1] <= UINT32_MAX));
}
void Sections(Writer& out, const Components& components) {
    out.put(Mask(components));
    for (const auto& [tag, section] : components) {
        const auto index = static_cast<unsigned>(tag) - 1;
        Writer payload;
        Require(!section.empty());
        if (tag == Tag::Story) {
            Require(section.begin()->first == 0);
        }
        payload.count(section.size(), rows[index]);
        for (const auto& [key, row] : section) {
            Require(row.size() == widths[index]);
            CheckRow(tag, row);
            payload.put(key);
            for (std::size_t i = 0; i < row.size(); ++i) {
                if (tag == Tag::Motion && i >= 3)
                    payload.put(static_cast<std::uint32_t>(row[i]));
                else
                    payload.put(row[i]);
            }
        }
        out.put(static_cast<std::uint16_t>(tag));
        out.put(section_version);
        out.blob(payload.bytes, kRootBytes);
        Require(out.bytes.size() <= kRootBytes);
    }
}
Components Sections(Reader& r) {
    Components result;
    const auto mask = r.get<std::uint32_t>();
    Require(!(mask & ~all));
    for (unsigned i = 0; i < tags; ++i)
        if (mask & (1u << i)) {
            Require(r.get<std::uint16_t>() == i + 1 && r.get<std::uint16_t>() == section_version);
            Reader payload{r.blob(kRootBytes)};
            const auto count = payload.count(rows[i]);
            Require(count > 0);
            const auto tag = static_cast<Tag>(i + 1);
            auto& section = result[tag];
            for (std::uint32_t j = 0; j < count; ++j) {
                const auto key = payload.get<std::uint32_t>();
                Require(section.empty() || key > section.rbegin()->first);
                Row row;
                for (unsigned k = 0; k < widths[i]; ++k)
                    row.push_back(tag == Tag::Motion && k >= 3 ? payload.get<std::uint32_t>()
                                                               : payload.get<Id>());
                CheckRow(tag, row);
                section.emplace(key, std::move(row));
            }
            payload.finish();
        }
    return result;
}
const Components& Base(const Defaults& defaults, const Record& record) {
    const auto it = defaults.parts.find({record.creation.kit, record.creation.part});
    Require(it != defaults.parts.end());
    return it->second;
}
void WriteStory(Writer& w, StoryState state) {
    Require(state.Valid());
    w.put(state.age);
    w.put(state.neglect);
    w.put(state.burn);
    w.put(state.flood_line);
    w.put(state.damage);
    w.put(state.flags);
    w.put(state.reserved);
}
StoryState ReadStory(Reader& r) {
    StoryState state{r.get<std::uint8_t>(),
                     r.get<std::uint8_t>(),
                     r.get<std::uint8_t>(),
                     r.get<std::uint8_t>(),
                     r.get<std::uint8_t>(),
                     r.get<std::uint8_t>(),
                     r.get<std::uint16_t>()};
    Require(state.Valid());
    return state;
}

std::string Root(const Record& record, const Defaults* defaults = nullptr) {
    Writer w;
    const auto& c = record.creation;
    Require(record.id && record.id < limit && record.generation && record.revision &&
            record.group && record.group <= record.id && c.source <= Source::Mod && c.site &&
            c.baseline_id && c.authority_revision && record.decision <= Decision::Removed &&
            (record.decision == Decision::Accepted
                 ? record.reason == 0
                 : (record.reason != 0 && record.components.empty())));
    w.put(record.id);
    w.put(record.generation);
    w.put(record.revision);
    w.put(record.group);
    Pair(w, record.owner);
    w.id(c.kit);
    w.id(c.part);
    w.put(static_cast<std::uint8_t>(c.source));
    Pair(w, c.origin_cell);
    w.put(c.site);
    w.put(c.baseline_id);
    w.put(c.authority_revision);
    w.put(c.birth_tick);
    w.put(c.cost);
    w.put(static_cast<std::uint8_t>(record.decision));
    w.put(record.reason);
    auto changed = record.components;
    if (defaults) {
        const auto& base = Base(*defaults, record);
        for (const auto& [tag, section] : base) {
            const auto it = changed.find(tag);
            if (it != changed.end() && it->second == section)
                changed.erase(it);
        }
    }
    // Full presence survives compaction, including deletion of a default section.
    w.put(Mask(record.components));
    Sections(w, changed);
    // Length-delimited extension. Keep every legacy root and projection byte intact.
    if (record.story != StoryState{}) {
        Require(record.decision == Decision::Accepted);
        WriteStory(w, record.story);
    }
    Require(w.bytes.size() <= kRootBytes);
    return std::move(w.bytes);
}
Record Root(Reader r, const Defaults* defaults = nullptr) {
    Record rec;
    rec.id = r.get<Id>();
    rec.generation = r.get<Id>();
    rec.revision = r.get<Id>();
    rec.group = r.get<Id>();
    rec.owner = Pair(r);
    auto& c = rec.creation;
    c.kit = r.id();
    c.part = r.id();
    c.source = static_cast<Source>(r.get<std::uint8_t>());
    c.origin_cell = Pair(r);
    c.site = r.get<Id>();
    c.baseline_id = r.get<Id>();
    c.authority_revision = r.get<Id>();
    c.birth_tick = r.get<Id>();
    c.cost = r.get<Id>();
    rec.decision = static_cast<Decision>(r.get<std::uint8_t>());
    rec.reason = r.get<std::uint32_t>();
    const auto mask = r.get<std::uint32_t>();
    rec.components = Sections(r);
    if (!r.bytes.empty()) {
        rec.story = ReadStory(r);
        Require(rec.story != StoryState{} && rec.decision == Decision::Accepted);
    }
    r.finish();
    if (defaults)
        for (const auto& [tag, section] : Base(*defaults, rec))
            if (mask & Bit(tag))
                rec.components.try_emplace(tag, section);
    Require(mask == Mask(rec.components));
    return rec;
}

void Command(Writer& w, const Receipt& c) {
    Require(c.actor && c.request && c.sequence && c.target && c.generation);
    w.put(c.actor);
    w.put(c.request);
    w.put(c.sequence);
    w.put(c.tick);
    w.put(c.target);
    w.put(c.generation);
    w.put(c.outcome);
}
Receipt Command(Reader& r) {
    return {r.get<Id>(),
            r.get<Id>(),
            r.get<Id>(),
            r.get<Id>(),
            r.get<Id>(),
            r.get<Id>(),
            r.get<std::uint32_t>()};
}
void EventBytes(Writer& w, const Event& e) {
    Require(e.sequence && e.ordinal && e.target && e.generation && e.revision && e.feedback);
    w.put(e.sequence);
    w.put(e.ordinal);
    w.put(e.tick);
    w.put(e.target);
    w.put(e.generation);
    w.put(e.revision);
    w.put(e.feedback);
}
Event EventBytes(Reader& r) {
    return {r.get<Id>(),
            r.get<Id>(),
            r.get<Id>(),
            r.get<Id>(),
            r.get<Id>(),
            r.get<Id>(),
            r.get<std::uint32_t>()};
}
void Solver(Writer& w, const std::map<Id, std::string>& islands) {
    w.count(islands.size(), Systems::PropIsland::kBodies);
    std::size_t used = 0;
    for (const auto& [id, bytes] : islands) {
        Require(id && bytes.size() <= max_solver - used && bytes.size() > 64);
        used += bytes.size();
        w.put(id);
        w.blob(bytes, max_solver);
    }
}
void Solver(Reader& r, std::map<Id, std::string>& islands) {
    const auto n = r.count(Systems::PropIsland::kBodies);
    std::size_t used = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const auto id = r.get<Id>();
        const auto bytes = r.blob(max_solver - used);
        used += bytes.size();
        Require(islands.emplace(id, bytes).second);
    }
}
using Order = std::map<std::tuple<Region, Id, Id>, const Record*>;
Order Validate(const State& s) {
    Require(s.allocator > 0 && s.allocator <= limit && s.roots.size() <= max_roots &&
            s.pending.size() <= max_pending && s.commands.size() <= window);
    Order ordered;
    std::map<Id, const Record*> ids;
    std::map<Id, Id> parents;
    std::map<Id, unsigned> counts;
    std::set<std::tuple<Source, Region, Id>> origins;
    std::set<Id> occupants;
    for (const auto& rec : s.roots) {
        Require(!rec.components.contains(Tag::Story) ||
                (s.identity.capabilities & kStoryCapability));
        Require(rec.creation.birth_tick <= s.tick && rec.id < s.allocator &&
                ids.emplace(rec.id, &rec).second);
        Require(origins.emplace(rec.creation.source, rec.creation.origin_cell, rec.creation.site)
                    .second);
        ordered.emplace(std::tuple{rec.owner, rec.group, rec.id}, &rec);
        if (rec.decision == Decision::Accepted)
            Require(++counts[rec.group] <= 64);
    }
    for (const auto& rec : s.roots) {
        if (rec.decision != Decision::Accepted)
            continue;
        Require(ids.contains(rec.group) && ids.at(rec.group)->group == rec.group &&
                ids.at(rec.group)->decision == Decision::Accepted &&
                ids.at(rec.group)->owner == rec.owner);
        if (rec.components.contains(Tag::Custody)) {
            std::set<std::pair<Id, Id>> slots;
            for (const auto& [key, row] : rec.components.at(Tag::Custody)) {
                Require(row.size() == 5 && slots.emplace(row[1], row[2]).second &&
                        ids.contains(row[0]) && ids.at(row[0])->decision == Decision::Accepted &&
                        parents.emplace(row[0], rec.id).second);
            }
        }
        if (rec.components.contains(Tag::Seat))
            for (const auto& entry : rec.components.at(Tag::Seat)) {
                const auto& row = entry.second;
                Require(row.size() == 6 && (!row[0] || occupants.insert(row[0]).second));
            }
        if (rec.components.contains(Tag::Support))
            for (const auto& entry : rec.components.at(Tag::Support)) {
                const auto& row = entry.second;
                Require(row.size() == 4 &&
                        (!row[0] || (ids.contains(row[0]) && row[0] != rec.id &&
                                     ids.at(row[0])->decision == Decision::Accepted)));
            }
    }
    for (const auto& [id, parent] : parents) {
        auto next = parent;
        for (unsigned depth = 1; parents.contains(next); ++depth) {
            Require(depth < 4);
            next = parents.at(next);
        }
    }
    std::size_t solver_size = 0, body_count = 0, link_count = 0;
    for (const auto& [group, bytes] : s.islands) {
        Require(counts.contains(group) && bytes.size() <= max_solver - solver_size &&
                s.identity.simulation == Systems::PropIsland::Profile());
        solver_size += bytes.size();
        const auto attachment = Systems::PropIsland::Inspect(bytes);
        Require(attachment && attachment->tick <= s.tick && !attachment->bodies.empty());
        body_count += attachment->bodies.size();
        link_count += attachment->links;
        Require(body_count <= Systems::PropIsland::kBodies &&
                link_count <= Systems::PropIsland::kLinks);
        std::map<Id, std::vector<std::uint32_t>> masses;
        for (const auto& body : attachment->bodies) {
            Require(body.group == group && ids.contains(body.part));
            masses[body.part].push_back(body.mass_g);
        }
        for (const auto& [part, shares] : masses) {
            const auto& record = *ids.at(part);
            Require(record.group == group && record.decision == Decision::Accepted &&
                    record.components.contains(Tag::Body));
            const auto& bodies = record.components.at(Tag::Body);
            Require(bodies.size() == shares.size());
            std::size_t i = 0;
            for (const auto& [role, row] : bodies)
                Require(row.size() == 5 && row.front() == shares[i++]);
        }
    }
    Id prior = 0;
    std::map<Id, Id> requests;
    for (const auto& c : s.commands) {
        Require(c.sequence > prior && c.sequence <= s.sequence && c.tick <= s.tick &&
                c.request > requests[c.actor]);
        Require(s.consumed.contains(c.actor) && s.consumed.at(c.actor) >= c.request);
        prior = c.sequence;
        requests[c.actor] = c.request;
    }
    prior = 0;
    for (const auto& e : s.pending) {
        Require(e.ordinal > prior && e.ordinal <= s.event_cursor && e.sequence <= s.sequence &&
                e.tick <= s.tick && ids.contains(e.target) &&
                ids.at(e.target)->generation == e.generation &&
                ids.at(e.target)->revision >= e.revision);
        prior = e.ordinal;
    }
    return ordered;
}
} // namespace

bool Compatible(const std::optional<Identity>& required, const std::optional<Identity>& offered) {
    if (!required || !offered)
        return !required && !offered;
    try {
        return Header(*required) == Header(*offered);
    } catch (const Invalid&) {
        return false;
    }
}
Request Lookup(const State& s, Id actor, Id request, Receipt& prior) {
    for (const auto& c : s.commands)
        if (c.actor == actor && c.request == request) {
            prior = c;
            return Request::Duplicate;
        }
    if (!actor || !request || (s.consumed.contains(actor) && request <= s.consumed.at(actor)))
        return Request::Stale;
    for (const auto& c : s.commands)
        if (c.actor == actor && request < c.request)
            return Request::Stale;
    return Request::New;
}

namespace {
void Ledger(Writer& w, const State& state, const std::optional<Region>& region) {
    w.put(state.tick);
    w.put(state.allocator);
    w.put(state.sequence);
    w.put(state.event_cursor);
    std::set<Id> local;
    if (region)
        for (const auto& r : state.roots)
            if (r.owner == *region)
                local.insert(r.id);
    Writer commands, events;
    std::size_t cn = 0, en = 0;
    for (const auto& c : state.commands)
        if (!region || local.contains(c.target)) {
            Command(commands, c);
            ++cn;
        }
    for (const auto& e : state.pending)
        if (!region || local.contains(e.target)) {
            EventBytes(events, e);
            ++en;
        }
    w.count(cn, window);
    w.bytes += commands.bytes;
    w.count(en, max_pending);
    w.bytes += events.bytes;
    w.count(state.consumed.size(), 4096);
    for (const auto& [actor, request] : state.consumed) {
        Require(actor && request);
        w.put(actor);
        w.put(request);
    }
}
void Ledger(Reader& r, State& s) {
    s.tick = r.get<Id>();
    s.allocator = r.get<Id>();
    s.sequence = r.get<Id>();
    s.event_cursor = r.get<Id>();
    const auto commands = r.count(window);
    for (std::uint32_t i = 0; i < commands; ++i)
        s.commands.push_back(Command(r));
    const auto events = r.count(max_pending);
    for (std::uint32_t i = 0; i < events; ++i)
        s.pending.push_back(EventBytes(r));
    const auto actors = r.count(4096);
    for (std::uint32_t i = 0; i < actors; ++i) {
        const auto actor = r.get<Id>();
        Require(s.consumed.emplace(actor, r.get<Id>()).second);
    }
}

void WriteChange(Writer& w, const Change& c) {
    Require(c.id && c.generation && c.revision && c.previous == c.revision - 1 && c.feedback &&
            c.operation <= Operation::Remove && !(c.reset & (~all | Mask(c.values))));
    Require((c.operation == Operation::Create) == c.creation.has_value() &&
            (c.operation == Operation::Transfer) == c.destination.has_value() &&
            (c.operation == Operation::Remove) == (c.reason != 0));
    if (c.operation != Operation::Update) {
        Require(c.values.empty() && !c.reset && !c.story.has_value());
    } else {
        Require(!c.values.empty() || c.reset || c.story.has_value());
    }
    w.put(static_cast<std::uint8_t>(c.operation));
    w.put(c.id);
    w.put(c.generation);
    w.put(c.previous);
    w.put(c.revision);
    w.put(c.reason);
    w.put(c.feedback);
    w.put(c.reset);
    if (c.creation.has_value()) {
        w.blob(Root(*c.creation), kRootBytes);
    }
    if (c.destination.has_value()) {
        Pair(w, *c.destination);
    }
    Writer values;
    Sections(values, c.values);
    if (c.story.has_value()) {
        WriteStory(values, *c.story);
    }
    w.blob(values.bytes, kRootBytes);
}
Change ReadChange(Reader& r) {
    Change c;
    c.operation = static_cast<Operation>(r.get<std::uint8_t>());
    c.id = r.get<Id>();
    c.generation = r.get<Id>();
    c.previous = r.get<Id>();
    c.revision = r.get<Id>();
    c.reason = r.get<std::uint32_t>();
    c.feedback = r.get<std::uint32_t>();
    c.reset = r.get<std::uint32_t>();
    if (c.operation == Operation::Create)
        c.creation = Root(Reader{r.blob(kRootBytes)});
    if (c.operation == Operation::Transfer)
        c.destination = Pair(r);
    Reader values{r.blob(kRootBytes)};
    c.values = Sections(values);
    if (!values.bytes.empty()) {
        c.story = ReadStory(values);
    }
    values.finish();
    return c;
}
} // namespace

std::string EncodeDelta(const Delta& d) {
    try {
        Require(d.sequence && d.base == d.sequence - 1 && d.changes.size() <= 64 &&
                (!d.changes.empty() || d.command || !d.islands.empty()));
        Writer w{"LPD1"};
        w.put(kDeltaVersion);
        w.digest(Digest(Header(d.identity)));
        w.put(d.base);
        w.put(d.sequence);
        w.put(d.tick);
        w.put(d.allocator);
        std::map<Id, const Change*> sorted;
        for (const auto& c : d.changes) {
            if (!(d.identity.capabilities & kStoryCapability)) {
                Require(!(c.reset & Bit(Tag::Story)) && !c.values.contains(Tag::Story));
                if (c.creation.has_value()) {
                    Require(!c.creation->components.contains(Tag::Story));
                }
            }
            Require(sorted.emplace(c.id, &c).second);
        }
        w.count(sorted.size(), 64);
        for (const auto& entry : sorted)
            WriteChange(w, *entry.second);
        w.put<std::uint8_t>(d.command.has_value());
        if (d.command)
            Command(w, *d.command);
        Solver(w, d.islands);
        w.digest(Digest(w.bytes));
        return std::move(w.bytes);
    } catch (const Invalid&) {
        return {};
    }
}

bool Apply(State& state, std::string_view bytes, const Defaults& defaults) {
    try {
        Require(bytes.size() > 64 && bytes.size() <= max_solver + 2 * 1024 * 1024 &&
                state.identity.baseline == defaults.baseline);
        Reader r{bytes.substr(0, bytes.size() - 64)};
        Require(r.take(4) == "LPD1" && r.get<std::uint32_t>() == kDeltaVersion);
        Delta d;
        d.identity = state.identity;
        Require(r.digest() == Digest(Header(d.identity)));
        d.base = r.get<Id>();
        d.sequence = r.get<Id>();
        d.tick = r.get<Id>();
        d.allocator = r.get<Id>();
        Require(d.base == state.sequence && state.tick <= d.tick &&
                d.allocator >= state.allocator && d.allocator <= limit);
        const auto n = r.count(64);
        for (std::uint32_t i = 0; i < n; ++i)
            d.changes.push_back(ReadChange(r));
        if (r.get<std::uint8_t>())
            d.command = Command(r);
        Solver(r, d.islands);
        r.finish();
        Require(EncodeDelta(d) == bytes);
        auto next = state;
        next.allocator = d.allocator;
        next.sequence = d.sequence;
        next.tick = d.tick;
        if (d.command) {
            const auto& c = *d.command;
            Receipt prior;
            Require(c.sequence == d.sequence && c.tick == d.tick &&
                    Lookup(state, c.actor, c.request, prior) == Request::New);
            next.commands.push_back(c);
            next.consumed[c.actor] = c.request;
            if (next.commands.size() > window)
                next.commands.erase(next.commands.begin());
        }
        for (const auto& c : d.changes) {
            const auto it = std::ranges::find(next.roots, c.id, &Record::id);
            if (c.creation.has_value()) {
                const auto& rec = *c.creation;
                Require(it == next.roots.end() && c.id >= state.allocator && c.previous == 0 &&
                        c.id == rec.id && c.generation == rec.generation &&
                        rec.revision == c.revision && rec.creation.birth_tick == d.tick);
                static_cast<void>(Base(defaults, rec));
                next.roots.push_back(rec);
            } else {
                Require(it != next.roots.end() && it->decision == Decision::Accepted &&
                        it->generation == c.generation && it->revision == c.previous);
                auto& rec = *it;
                rec.revision = c.revision;
                if (c.story.has_value()) {
                    rec.story = *c.story;
                }
                if (c.destination.has_value()) {
                    rec.owner = *c.destination;
                }
                if (c.operation == Operation::Remove) {
                    rec.decision = Decision::Removed;
                    rec.reason = c.reason;
                    rec.components.clear();
                    rec.story = {};
                    if (rec.group == rec.id)
                        next.islands.erase(rec.id);
                }
                const auto& base = Base(defaults, rec);
                for (unsigned i = 0; i < tags; ++i)
                    if (c.reset & (1u << i)) {
                        const auto tag = static_cast<Tag>(i + 1);
                        if (base.contains(tag))
                            rec.components[tag] = base.at(tag);
                        else
                            rec.components.erase(tag);
                    }
                for (const auto& [tag, section] : c.values)
                    rec.components[tag] = section;
            }
            Require(next.event_cursor < UINT64_MAX);
            next.pending.push_back({d.sequence,
                                    ++next.event_cursor,
                                    d.tick,
                                    c.id,
                                    c.generation,
                                    c.revision,
                                    c.feedback});
        }
        for (auto& [id, island] : d.islands)
            next.islands[id] = std::move(island);
        Require(!Canonical(next).empty());
        state = std::move(next);
        return true;
    } catch (const Invalid&) {
        return false;
    }
}

std::string Canonical(const State& s, std::optional<Region> region) {
    try {
        const auto ordered = Validate(s);
        Writer w{Header(s.identity)};
        w.put<std::uint8_t>(region.has_value());
        if (region)
            Pair(w, *region);
        Ledger(w, s, region);
        std::size_t count = 0;
        for (const auto& entry : ordered)
            if (!region || entry.second->owner == *region)
                ++count;
        w.count(count, max_roots);
        std::map<Id, std::string> islands;
        for (const auto& [key, rec] : ordered) {
            if (!region || rec->owner == *region) {
                w.blob(Root(*rec), kRootBytes);
                if (rec->group == rec->id && s.islands.contains(rec->id))
                    islands.emplace(rec->id, s.islands.at(rec->id));
            }
        }
        Solver(w, islands);
        return std::move(w.bytes);
    } catch (const Invalid&) {
        return {};
    }
}

bool PropContribution::Stage(const State& state) {
    auto bytes = Canonical(state);
    if (bytes.empty())
        return false;
    m_bytes = Digest(bytes);
    return true;
}

namespace {
using Key = std::pair<Region, Id>;
constexpr Id solver_bit = Id{1} << 63;
std::string Path(const Key& key) {
    return "chunks/region/props/" + std::to_string(key.first[0]) + "_" +
           std::to_string(key.first[1]) + "_" + std::to_string(key.second) + ".bin";
}
Writer Page(const Key& key) {
    Writer w{"LPP1"};
    w.put(kStateVersion);
    Pair(w, key.first);
    w.put(key.second);
    return w;
}
std::string DefaultPin(const Defaults& defaults) {
    Writer w{"luminumbra.prop_defaults.v1"};
    w.digest(defaults.baseline);
    w.count(defaults.parts.size(), 4096);
    for (const auto& [part, components] : defaults.parts) {
        w.id(part.first);
        w.id(part.second);
        Writer values;
        Sections(values, components);
        w.blob(values.bytes, kRootBytes);
    }
    return Digest(w.bytes);
}
} // namespace

bool Compact(const State& s, const Defaults& defaults, Checkpoint& out) {
    try {
        Require(defaults.baseline == s.identity.baseline);
        const auto ordered = Validate(s);
        Writer index{Header(s.identity)};
        index.digest(DefaultPin(defaults));
        Ledger(index, s, {});
        std::map<Key, Writer> pages;
        std::map<Region, std::map<Id, std::string>> solver;
        std::size_t solver_bytes = 0;
        // Use a stable 128-ID range with up to 128 subpages. Inserts cannot
        // renumber a later range, even when a large root spills the current page.
        std::map<Key, Id> spill;
        for (const auto& [order, rec] : ordered) {
            static_cast<void>(Root(*rec));
            const auto root = Root(*rec, &defaults);
            const auto range = rec->id & ~Id{127};
            auto& offset = spill[{rec->owner, range}];
            Key key{rec->owner, range + offset};
            if (pages.contains(key) && pages.at(key).bytes.size() + 4 + root.size() > kPageBytes)
                key.second = range + (++offset);
            if (!pages.contains(key))
                pages.emplace(key, Page(key));
            Require(pages.size() <= kPageCount);
            pages.at(key).blob(root, kRootBytes);
            if (s.islands.contains(rec->id)) {
                const auto& bytes = s.islands.at(rec->id);
                Require(bytes.size() <= max_solver - solver_bytes);
                solver_bytes += bytes.size();
                solver[rec->owner].emplace(rec->id, bytes);
            }
        }
        for (const auto& [region, entries] : solver) {
            Writer stream;
            Solver(stream, entries);
            std::string_view rest = stream.bytes;
            for (Id page = solver_bit; !rest.empty(); ++page) {
                const Key key{region, page};
                auto w = Page(key);
                const auto part = rest.substr(0, kPageBytes - w.bytes.size());
                w.bytes += part;
                rest.remove_prefix(part.size());
                pages.emplace(key, std::move(w));
                Require(pages.size() <= kPageCount);
            }
        }
        Checkpoint staged;
        index.count(pages.size(), kPageCount);
        for (auto& [key, w] : pages) {
            Pair(index, key.first);
            index.put(key.second);
            index.count(w.bytes.size(), kPageBytes);
            index.digest(Digest(w.bytes));
            staged.pages.emplace(Path(key), std::move(w.bytes));
        }
        index.digest(Digest(index.bytes));
        Require(index.bytes.size() <= kIndexBytes);
        staged.index = std::move(index.bytes);
        out = std::move(staged);
        return true;
    } catch (const Invalid&) {
        return false;
    }
}

bool Resolve(const Checkpoint& checkpoint,
             const Defaults& defaults,
             const Identity& expected,
             State& out) {
    try {
        Require(checkpoint.index.size() <= kIndexBytes && checkpoint.index.size() > 64 &&
                defaults.baseline == expected.baseline);
        Reader r{checkpoint.index};
        const auto header = Header(expected);
        Require(r.take(header.size()) == header && r.digest() == DefaultPin(defaults));
        State s;
        s.identity = expected;
        Ledger(r, s);
        const auto n = r.count(kPageCount);
        Require(n == checkpoint.pages.size());
        std::map<Region, std::string> solver;
        std::size_t aggregate = 0;
        std::optional<Key> previous;
        for (std::uint32_t i = 0; i < n; ++i) {
            Key key{Pair(r), r.get<Id>()};
            Require(!previous || *previous < key);
            previous = key;
            const auto it = checkpoint.pages.find(Path(key));
            Require(it != checkpoint.pages.end() && r.count(kPageBytes) == it->second.size() &&
                    r.digest() == Digest(it->second));
            Reader page{it->second};
            const auto prefix = Page(key);
            Require(page.take(prefix.bytes.size()) == prefix.bytes && !page.bytes.empty());
            if (key.second & solver_bit) {
                aggregate += page.bytes.size();
                Require(aggregate <= max_solver + 16384);
                solver[key.first] += page.bytes;
            } else {
                unsigned roots = 0;
                while (!page.bytes.empty()) {
                    Require(++roots <= 128);
                    auto rec = Root(Reader{page.blob(kRootBytes)}, &defaults);
                    Require(rec.owner == key.first && rec.id / 128 == key.second / 128);
                    s.roots.push_back(std::move(rec));
                }
            }
        }
        Require(r.digest() ==
                Digest(std::string_view(checkpoint.index).substr(0, checkpoint.index.size() - 64)));
        r.finish();
        for (const auto& entry : solver) {
            Reader stream{entry.second};
            Solver(stream, s.islands);
            stream.finish();
        }
        Checkpoint check;
        Require(Compact(s, defaults, check) && check.index == checkpoint.index &&
                check.pages == checkpoint.pages);
        out = std::move(s);
        return true;
    } catch (const Invalid&) {
        return false;
    }
}
} // namespace Luminumbra::Props
