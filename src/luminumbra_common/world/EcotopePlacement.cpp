#include "EcotopeInternal.h"

#include "../core/IntegerPrimitives.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace Luminumbra::World {
namespace {
using luminumbra::core::DeterministicRng;
using luminumbra::mods::ModTier;
constexpr int cell = EcotopePlacement::cellMetres;
constexpr std::uint8_t absent = 255;

EcotopeWindow Expand(EcotopeWindow bounds, int halo) {
    // Bound products before doing signed coordinate arithmetic, including halo stamps.
    if (bounds.cellX < -1000000 || bounds.cellX > 1000000 || bounds.cellZ < -1000000 ||
        bounds.cellZ > 1000000 || bounds.width < 1 || bounds.height < 1 ||
        bounds.width > 64 - 2 * halo || bounds.height > 64 - 2 * halo) {
        throw std::invalid_argument("ecotope window including halo must fit 64 x 64 cells");
    }
    return {bounds.cellX - halo,
            bounds.cellZ - halo,
            bounds.width + 2 * halo,
            bounds.height + 2 * halo};
}

bool Contains(EcotopeWindow bounds, int x, int z) {
    return x >= bounds.cellX && z >= bounds.cellZ && x < bounds.cellX + bounds.width &&
           z < bounds.cellZ + bounds.height;
}

// Quantize outward without libm. The largest stamp radius is 123 m.
constexpr int HalfMetres(int squared) {
    int low = 0;
    int high = 246;
    while (low < high) {
        const int mid = (low + high) / 2;
        if (mid * mid < 4 * squared) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return low;
}

// R8 codes 0..15 retain an exact nearby source at odd offsets (+/-1 or +/-3)
// from the 4 m texel centre. Order by distance, then orientation, so min is
// commutative. More distant centres start at sqrt(26) m, or 11 half metres.
std::uint8_t Encode(int dx, int dz, int squared) {
    if (squared <= 18) {
        return static_cast<std::uint8_t>((dx < 0 ? 1 : 0) + (dz < 0 ? 2 : 0) +
                                         (dx * dx == 9 ? 4 : 0) + (dz * dz == 9 ? 8 : 0));
    }
    return static_cast<std::uint8_t>(5 + HalfMetres(squared));
}

int UpperDistance(int code, int x, int z) {
    if (code >= 16) {
        // Every 2 m sample is sqrt(2) m from the 4 m centre.
        return code - 5 + 3;
    }
    const int dx = ((code & 4) ? 3 : 1) * ((code & 1) ? -1 : 1) - (x % 4 - 2);
    const int dz = ((code & 8) ? 3 : 1) * ((code & 2) ? -1 : 1) - (z % 4 - 2);
    return HalfMetres(dx * dx + dz * dz);
}

int LowerDistance(int code) {
    // Another source may be equally close to the centre on the opposite side.
    // Subtract both the sample offset and the outward rounding error.
    const int centre =
        code >= 16 ? code - 5 : HalfMetres(2 + 8 * ((code >> 2) & 1) + 8 * ((code >> 3) & 1));
    return centre - 4;
}

double DistanceSquaredToSpline(const std::vector<std::array<double, 2>>& points,
                               double px,
                               double pz) {
    double best = std::numeric_limits<double>::infinity();
    for (std::size_t i = 1; i < points.size(); ++i) {
        const double ax = points[i - 1][0];
        const double az = points[i - 1][1];
        const double dx = points[i][0] - ax;
        const double dz = points[i][1] - az;
        const double lenSq = dx * dx + dz * dz;
        double t = ((px - ax) * dx + (pz - az) * dz) / lenSq;
        if (t < 0.0) {
            t = 0.0;
        } else if (t > 1.0) {
            t = 1.0;
        }
        const double cx = ax + t * dx - px;
        const double cz = az + t * dz - pz;
        const double distSq = cx * cx + cz * cz;
        if (distSq < best) {
            best = distSq;
        }
    }
    return best;
}
} // namespace

bool EcotopeAuthoritySite::stage(Props::Delta& delta,
                                 const Props::Defaults& defaults,
                                 std::int64_t heightMm,
                                 std::uint32_t feedback) const {
    const auto part = defaults.parts.find({creation.kit, creation.part});
    if (part == defaults.parts.end() || defaults.baseline != delta.identity.baseline ||
        delta.changes.size() >= 64 || !feedback || !delta.allocator ||
        delta.allocator >= (Props::Id{1} << 63)) {
        return false;
    }
    Props::Record record;
    record.id = record.group = delta.allocator;
    record.generation = record.revision = 1;
    record.owner = {Core::FloorDiv(placement.x, 512), Core::FloorDiv(placement.z, 512)};
    record.creation = creation;
    record.creation.birth_tick = delta.tick;
    record.components = part->second;
    auto& motion = record.components[Props::Tag::Motion][0];
    if (motion.empty()) {
        motion.resize(16);
        motion[9] = std::bit_cast<std::uint32_t>(1.0f);
    }
    if (motion.size() != 16) {
        return false;
    }
    motion[0] = static_cast<Props::Id>(static_cast<std::int64_t>(placement.x) * 1000);
    motion[1] = static_cast<Props::Id>(heightMm);
    motion[2] = static_cast<Props::Id>(static_cast<std::int64_t>(placement.z) * 1000);
    Props::Change change;
    change.operation = Props::Operation::Create;
    change.id = record.id;
    change.generation = record.generation;
    change.revision = record.revision;
    change.feedback = feedback;
    change.creation = std::move(record);
    delta.changes.push_back(std::move(change));
    ++delta.allocator;
    return true;
}

struct EcotopePlacement::State {
    using Program = EcotopeRules::Program;
    using Rule = Program::Rule;
    using Texel = std::array<std::uint8_t, Program::fields>;
    std::shared_ptr<const Program> program;
    std::uint64_t seed{};
    EcotopeWindow output, bounds;
    EcotopeSampler sample;
    ModTier tier{};
    std::vector<Texel> grid;
    std::vector<std::uint8_t> haloMasks;
    std::array<std::vector<const Rule*>, Program::passes> rules;
    std::size_t pass{};
    int cursor{};
    EcotopeResult placements;
    Observer observer;

    State(std::shared_ptr<const Program> compiled,
          std::uint64_t worldSeed,
          EcotopeWindow window,
          EcotopeSampler sampler,
          ModTier target)
        : program(std::move(compiled))
        , seed(worldSeed)
        , output(window)
        , sample(std::move(sampler))
        , tier(target) {
        if (program) {
            for (const auto& rule : program->rules) {
                if (rule.tier == tier) {
                    rules[static_cast<std::size_t>(rule.pass)].push_back(&rule);
                }
            }
        }
        skipEmpty();
        if (pass == rules.size()) {
            return;
        }
        if (!sample) {
            throw std::invalid_argument("missing ecotope sampler");
        }
        placements.replacesCover = !rules.back().empty();
        bounds =
            Expand(output, tier == ModTier::SimData ? program->serverHalo : program->clientHalo);
        const auto area = static_cast<std::size_t>(bounds.width * bounds.height * cell * cell);
        Texel empty{};
        empty.fill(absent);
        grid.assign(area / 16, empty);
        if (!program->masks.empty()) {
            haloMasks.resize(area / 4);
        }
    }

    void skipEmpty() {
        while (pass < rules.size() && rules[pass].empty()) {
            ++pass;
        }
    }

    std::size_t index(int x, int z, int pitch) const {
        return static_cast<std::size_t>((z / pitch) * (bounds.width * cell / pitch) + x / pitch);
    }

    // Stamp a bounded disk on acceptance. All readers do one indexed load per
    // predicate, including direct, exact exclusions across a cell edge.
    template<int pitch, class Write>
    void disk(int x, int z, int radius, Write write) {
        const int left = std::max(0, x - radius) / pitch * pitch + pitch / 2;
        const int top = std::max(0, z - radius) / pitch * pitch + pitch / 2;
        for (int j = top; j <= z + radius && j < bounds.height * cell; j += pitch) {
            for (int i = left; i <= x + radius && i < bounds.width * cell; i += pitch) {
                const int squared = (i - x) * (i - x) + (j - z) * (j - z);
                if (squared <= radius * radius) {
                    write(index(i, j, pitch), x - i, z - j, squared);
                }
            }
        }
    }

    void stamp(const Rule& rule, int x, int z) {
        for (const auto field : rule.writes) {
            const int radius = program->reach[field];
            if (radius > 0) {
                disk<4>(x, z, radius, [&](std::size_t offset, int dx, int dz, int squared) {
                    auto& value = grid[offset][field];
                    value = std::min(value, Encode(dx, dz, squared));
                });
            }
        }
        for (std::size_t i = 0; i < program->masks.size(); ++i) {
            const auto& mask = program->masks[i];
            if (rule.pool == mask.pool) {
                disk<2>(x, z, mask.radius, [&](std::size_t offset, int, int, int) {
                    haloMasks[offset] |= static_cast<std::uint8_t>(1u << i);
                });
            }
        }
    }

    void importSources(std::span<const EcotopeAuthoritySite> sources) {
        if (pass == rules.size()) {
            return;
        }
        for (const auto& source : sources) {
            const auto& site = source.placement;
            const auto& creation = source.creation;
            if (!Contains(bounds, Core::FloorDiv(site.x, cell), Core::FloorDiv(site.z, cell))) {
                continue;
            }
            const auto found =
                std::find_if(program->rules.begin(), program->rules.end(), [&](const Rule& rule) {
                    return rule.tier == ModTier::SimData && rule.pass == site.pass &&
                           rule.revision == creation.authority_revision &&
                           creation.site > static_cast<Props::Id>(rule.ordinal) &&
                           creation.site <= static_cast<Props::Id>(rule.ordinal + rule.attempts);
                });
            if (found == program->rules.end() || creation.kit != program->kit || site.x % 2 == 0 ||
                site.z % 2 == 0) {
                throw std::invalid_argument("unknown ecotope authority source");
            }
            stamp(*found, site.x - bounds.cellX * cell, site.z - bounds.cellZ * cell);
        }
    }

    bool volumeActive(ModTier volumeTier) const {
        return tier == ModTier::ClientCosmetic || volumeTier == ModTier::SimData;
    }

    double frameFactor(double wx, double wz) const {
        double factor = 1.0;
        for (const auto& entry : program->frameCones) {
            if (!volumeActive(entry.tier)) {
                continue;
            }
            const auto& cone = entry.cone;
            const double ox = wx - cone.eye[0];
            const double oz = wz - cone.eye[1];
            const double along = ox * cone.axis[0] + oz * cone.axis[1];
            if (along < 0.0 || along > cone.lengthSq) {
                continue;
            }
            const double halfWidth = along * cone.slope;
            const double side = std::abs(ox * cone.normal[0] + oz * cone.normal[1]);
            if (side <= halfWidth) {
                const double local =
                    halfWidth > 0.0 ? std::clamp(side / halfWidth, 0.0, 1.0) : 0.0;
                factor = std::min(factor, local);
            }
        }
        return factor;
    }

    bool isProtected(double wx, double wz, const EcotopePartBounds& part) const {
        const double margin = part.footprintRadiusM;
        for (const auto& disc : program->protectDiscs) {
            if (!volumeActive(disc.tier) || part.heightM <= disc.maxHeight) {
                continue;
            }
            const double dx = wx - disc.center[0];
            const double dz = wz - disc.center[1];
            const double radius = disc.radius + margin;
            if (dx * dx + dz * dz <= radius * radius) {
                return true;
            }
        }
        for (const auto& entry : program->protectCones) {
            if (!volumeActive(entry.tier) || part.heightM <= entry.maxHeight) {
                continue;
            }
            const auto& cone = entry.cone;
            const double ox = wx - cone.eye[0];
            const double oz = wz - cone.eye[1];
            const double along = ox * cone.axis[0] + oz * cone.axis[1];
            const double pad = margin == 0.0 ? 0.0 : margin * cone.length;
            if (along < -pad || along > cone.lengthSq + pad) {
                continue;
            }
            const double sidePad = pad == 0.0 ? 0.0 : pad * cone.sideScale;
            const double side = std::abs(ox * cone.normal[0] + oz * cone.normal[1]);
            if (side <= along * cone.slope + sidePad) {
                return true;
            }
        }
        return false;
    }

    bool evaluateAttractCondition(const Program::Condition& test,
                                  double wx,
                                  double wz,
                                  std::uint64_t& threshold) const {
        bool matched = false;
        double bestWeight = 0.0;
        for (const auto& spline : program->attractSplines) {
            if (!volumeActive(spline.tier)) {
                continue;
            }
            if (test.landmarkIndex.has_value()) {
                if (spline.landmarkIndex != *test.landmarkIndex) {
                    continue;
                }
            }
            const double effective = std::min(static_cast<double>(test.radius), spline.distance);
            const double distSq = DistanceSquaredToSpline(spline.points, wx, wz);
            if (distSq <= effective * effective) {
                matched = true;
                if (test.mode == Program::Mode::Falloff) {
                    const double weight =
                        std::clamp(1.0 - std::sqrt(distSq) / effective, 0.0, 1.0);
                    if (weight > bestWeight) {
                        bestWeight = weight;
                    }
                }
            }
        }
        if (test.mode == Program::Mode::Falloff) {
            const auto scale = static_cast<std::uint64_t>(bestWeight * 16777216.0);
            threshold = (threshold * scale) >> 24;
            return true;
        }
        return matched == (test.mode == Program::Mode::Require);
    }

    bool accepts(const Rule& rule, int x, int z, std::uint64_t draw) const {
        if (rule.variations->pool.empty()) {
            return false;
        }
        const int wx = x + bounds.cellX * cell;
        const int wz = z + bounds.cellZ * cell;
        const auto local = sample(wx, wz);
        if (local.biome != rule.biome ||
            (!rule.cultures.empty() &&
             std::find(rule.cultures.begin(), rule.cultures.end(), local.culture) ==
                 rule.cultures.end())) {
            return false;
        }
        std::uint64_t threshold =
            static_cast<std::uint64_t>(rule.density) * local.weights[rule.channel] / 255;
        if (rule.pass != EcotopePass::Authored && !rule.attracted && !program->frameCones.empty()) {
            const double factor = frameFactor(static_cast<double>(wx), static_cast<double>(wz));
            if (factor < 1.0) {
                const auto scale = static_cast<std::uint64_t>(factor * 16777216.0);
                threshold = (threshold * scale) >> 24;
            }
        }
        for (const auto& test : rule.conditions) {
            if (test.pool.empty() && test.field == Program::attractField) {
                if (!evaluateAttractCondition(
                        test, static_cast<double>(wx), static_cast<double>(wz), threshold)) {
                    return false;
                }
                continue;
            }
            bool nearSource = false;
            if (!test.pool.empty()) {
                nearSource = (haloMasks[index(x, z, 2)] & (1u << test.mask)) != 0;
            } else {
                const int code = grid[index(x, z, 4)][test.field];
                const int distance = test.mode == Program::Mode::Exclude
                                         ? LowerDistance(code)
                                         : UpperDistance(code, x, z);
                const int limit = 2 * test.radius;
                if (test.mode == Program::Mode::Falloff) {
                    threshold = threshold * static_cast<unsigned>(std::max(0, limit - distance)) /
                                static_cast<unsigned>(limit);
                    continue;
                }
                nearSource = distance <= limit;
            }
            if (nearSource != (test.mode == Program::Mode::Require)) {
                return false;
            }
        }
        return (draw >> 40) < threshold;
    }

    void evaluate(const Rule& rule, int cx, int cz, int ordinal) {
        const auto packed = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cx)) << 32) |
                            static_cast<std::uint32_t>(cz);
        const auto basis = DeterministicRng::mix(seed) ^ rule.revision;
        auto rng = DeterministicRng::seeded(basis, packed, static_cast<std::uint64_t>(ordinal));
        // Permute the 16 x 16 lattice without replacement within a rule. Each
        // round is reversible, so two ordinals cannot generate coincident props.
        const auto key = DeterministicRng::mix(
            basis ^ packed ^ DeterministicRng::mix(static_cast<std::uint64_t>(rule.ordinal)));
        auto u = static_cast<std::uint64_t>(ordinal) & 15u;
        auto v = static_cast<std::uint64_t>(ordinal) >> 4;
        for (unsigned iteration = 0; iteration < 4; ++iteration) {
            const auto next = u ^ (DeterministicRng::mix(key ^ (iteration * 16u + v)) & 15u);
            u = v;
            v = next;
        }
        int wx = cx * cell + 2 * static_cast<int>(u) + 1;
        int wz = cz * cell + 2 * static_cast<int>(v) + 1;
        if (rule.anchor.has_value()) {
            wx = rule.anchor->front();
            wz = rule.anchor->back();
            if (Core::FloorDiv(wx, cell) != cx || Core::FloorDiv(wz, cell) != cz) {
                return;
            }
        }
        const int x = wx - bounds.cellX * cell;
        const int z = wz - bounds.cellZ * cell;
        if (!accepts(rule, x, z, rng.next_u64())) {
            return;
        }
        const auto variant = rng.next_u64();
        const auto selectedIndex = rule.variations->selectIndex(variant);
        if (rule.pass != EcotopePass::Authored &&
            isProtected(static_cast<double>(wx),
                        static_cast<double>(wz),
                        rule.partBounds[selectedIndex])) {
            return;
        }
        stamp(rule, x, z);
        if (!Contains(output, cx, cz)) {
            return;
        }
        EcotopeSite site{wx, wz, rule.pass, rule.variations->pool[selectedIndex].part, variant};
        if (observer)
            observer(site, rule.description);
        if (tier == ModTier::SimData) {
            Props::Creation creation;
            creation.kit = program->kit;
            creation.part = site.part;
            creation.source =
                rule.anchor.has_value() ? Props::Source::Authored : Props::Source::Generated;
            creation.origin_cell = {cx, cz};
            creation.site = static_cast<Props::Id>(ordinal + 1);
            creation.baseline_id = rule.revision;
            creation.authority_revision = rule.revision;
            placements.authority.push_back({std::move(site), std::move(creation)});
        } else {
            placements.cosmetic.push_back(std::move(site));
        }
    }

    int advance() {
        int attempted = 0;
        for (int n = 0; n < cellsPerStep && pass < rules.size(); ++n) {
            const int cx = bounds.cellX + cursor % bounds.width;
            const int cz = bounds.cellZ + cursor / bounds.width;
            for (const auto* rule : rules[pass]) {
                for (int i = 0; i < rule->attempts; ++i) {
                    evaluate(*rule, cx, cz, rule->ordinal + i);
                    ++attempted;
                }
            }
            if (++cursor == bounds.width * bounds.height) {
                cursor = 0;
                ++pass;
                skipEmpty();
            }
        }
        return attempted;
    }
};

EcotopePlacement::EcotopePlacement(std::unique_ptr<State> initial)
    : state(std::move(initial)) {}
EcotopePlacement::EcotopePlacement(EcotopePlacement&&) noexcept = default;
EcotopePlacement::~EcotopePlacement() = default;

bool EcotopePlacement::done() const {
    return state->pass == state->rules.size();
}

void EcotopePlacement::observe(Observer observer) {
    state->observer = std::move(observer);
}

int EcotopePlacement::step() {
    return state->advance();
}

const EcotopeResult& EcotopePlacement::result() const {
    return state->placements;
}

EcotopePlacement
EcotopeRules::server(std::uint64_t seed, EcotopeWindow window, EcotopeSampler sample) const {
    return EcotopePlacement(std::make_unique<EcotopePlacement::State>(
        program, seed, window, std::move(sample), ModTier::SimData));
}

EcotopeWindow EcotopeRules::clientSourceWindow(EcotopeWindow window) const {
    return Expand(window, program ? program->clientHalo : 0);
}

EcotopePlacement EcotopeRules::client(std::uint64_t seed,
                                      EcotopeWindow window,
                                      EcotopeSampler sample,
                                      std::span<const EcotopeAuthoritySite> sources) const {
    auto state = std::make_unique<EcotopePlacement::State>(
        program, seed, window, std::move(sample), ModTier::ClientCosmetic);
    state->importSources(sources);
    return EcotopePlacement(std::move(state));
}

} // namespace Luminumbra::World
