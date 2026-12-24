#include "WeatherSystem.h"

#include "../world/WorldClock.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <span>
#include <sstream>
#include <tuple>
#include <vector>

#include "../core/DeterministicMath.h"
#include "AmbientNoiseDispatch.h"
#include "WindFieldSystem.h"

// NOTE: call the wrappers via the fully-qualified DeterministicMath:: name (not
// a short alias) so the SimDeterminismLint trig allow-check (which looks for the
// literal "DeterministicMath::" on the line) recognises these as the sanctioned
// deterministic transcendentals rather than banned libm calls.
namespace DeterministicMath = Luminumbra::DeterministicMath;

namespace Luminumbra::Systems {

static_assert((kWeatherExtentCells * kWeatherExtentCells) % 16 == 0,
              "ambient position-array inputs must be whole 16-float vectors: FastNoise tail "
              "loads read a full SIMD vector");

namespace {

// --- Tunables (PINNED) -----------------------------------------------------
// The base weather pressure is a LOW-FREQUENCY function of tick-time, drifting
// over minutes (1800 ticks/in-game-minute at 30 Hz) so the sky state evolves
// slowly, not every second. Same crawl-through-noise scheme the wind base uses.
constexpr double kPressureDriftPerTick = 0.04;    // noise-space units per tick
constexpr float kPressureNoiseFrequency = 0.012f; // low-frequency large-scale swing
// The per-cell spatial weather sample (the category map) is sampled over the
// cell world coordinates, scrolled slowly by tick-time.
constexpr float kClimateNoiseFrequency = 0.0025f;
constexpr double kClimateScrollPerTick = 0.015; // world-units scroll per tick

// Storm-cell schedule. A new storm-cell SPAWN OPPORTUNITY occurs on a fixed
// tick epoch; whether it actually spawns is a deterministic seeded coin keyed on
// (seed+12, epoch). Lifetime + intensity envelope are bounded so the cell set is
// always <= kMaxStormCells and the precip field memory is flat.
constexpr std::uint64_t kStormSpawnEpochTicks = 45; // a spawn opportunity every 45 ticks
constexpr std::uint32_t kStormLifetimeTicks = 240;  // 8 s at 30 Hz
constexpr std::uint32_t kStormRampTicks = 45;       // ramp-in / decay-out window
constexpr float kStormRadiusM = 220.0f;             // influence radius (world metres)
constexpr double kStormBinSizeM = 512.0;
static_assert(2 * kStormRadiusM < kStormBinSizeM);
constexpr float kStormPeakIntensity = 1.0f;

// Lightning strike schedule. A storm cell whose envelope intensity is
// at/above kStrikeIntensityThreshold has a STRIKE OPPORTUNITY on a fixed tick epoch.
// Whether it actually strikes, and where/how strongly, is a deterministic seeded
// draw keyed on (seed+13, the cell's seed_salt, the strike-epoch index) -- NO
// wall-clock, NO std::random. The schedule is bounded (kMaxLiveStrikes) and folded
// into the `weather` world_hash sub-hash so strikes are replayable WORLD EVENTS.
constexpr std::uint64_t kStrikeEpochTicks = 18;   // a strike opportunity every 18 ticks (~0.6 s)
constexpr float kStrikeProbabilityAtPeak = 0.40f; // per-opportunity strike chance at full intensity
constexpr float kStrikeScatterM = 180.0f;         // strike scatter radius around the cell centre

// Category classification thresholds over the normalized pressure/climate. The
// weather pressure dominates (clear at high pressure, precip at low); the
// temperature decides rain-vs-snow; humidity nudges overcast/fog.
constexpr float kClearPressure = 0.18f;     // pressure above this => clear/overcast
constexpr float kOvercastPressure = -0.02f; // between this and kClear => overcast/fog
constexpr float kSnowTemperature = -0.30f;  // temperature below this => snow not rain

// fnv1a-64 over raw bytes (matches the wind/persistence Checksum machinery so the
// weather sub-hash uses the identical stable algorithm).
std::uint64_t Fnv1a64(const unsigned char* bytes, std::size_t count, std::uint64_t hash) {
    for (std::size_t i = 0; i < count; ++i) {
        hash ^= static_cast<std::uint64_t>(bytes[i]);
        hash *= 1099511628211ull;
    }
    return hash;
}

void MixFloat(std::uint64_t& hash, float value) {
    std::uint32_t bits = DeterministicMath::BitsOf(value);
    unsigned char b[4];
    b[0] = static_cast<unsigned char>(bits & 0xffu);
    b[1] = static_cast<unsigned char>((bits >> 8) & 0xffu);
    b[2] = static_cast<unsigned char>((bits >> 16) & 0xffu);
    b[3] = static_cast<unsigned char>((bits >> 24) & 0xffu);
    hash = Fnv1a64(b, 4, hash);
}

void MixU64(std::uint64_t& hash, std::uint64_t value) {
    unsigned char b[8];
    for (int i = 0; i < 8; ++i) {
        b[i] = static_cast<unsigned char>((value >> (i * 8)) & 0xffu);
    }
    hash = Fnv1a64(b, 8, hash);
}

void MixU8(std::uint64_t& hash, std::uint8_t value) {
    hash = Fnv1a64(&value, 1, hash);
}

// Deterministic integer hash (splitmix64-style finalizer) over a 64-bit key.
// Pure integer arithmetic (no FP, no libm, no RNG) -> a seeded "coin" / float in
// [0, 1) for the storm schedule that is bit-stable on every machine.
std::uint64_t Mix64(std::uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

// Deterministic float in [0, 1) from a 64-bit key (top 24 bits / 2^24).
float UnitFloat(std::uint64_t key) {
    const std::uint32_t mantissa = static_cast<std::uint32_t>(Mix64(key) >> 40); // 24 bits
    return static_cast<float>(mantissa) * (1.0f / 16777216.0f);
}

} // namespace

bool WeatherSchedule::valid() const {
    if (phases.empty() || phases.size() > kMaxPhases)
        return false;
    const auto first = phases.front().start_tick;
    std::uint64_t previous = first;
    for (std::size_t i = 0; i < phases.size(); ++i) {
        const auto& phase = phases[i];
        if (phase.start_tick >= (std::uint64_t{1} << 62) ||
            (i != 0 && phase.start_tick <= previous) || phase.start_tick - first > kMaxSpanTicks ||
            static_cast<unsigned>(phase.category) >= kWeatherCategoryCount)
            return false;
        previous = phase.start_tick;
    }
    return !strike_tick || (*strike_tick != 0 && *strike_tick >= first && *strike_tick <= previous);
}

std::string WeatherSchedule::canonical_bytes() const {
    if (!valid())
        return {};
    std::string bytes = "WSC1";
    bytes.reserve(kMaxEncodedBytes);
    const auto append = [&bytes](std::uint64_t value, unsigned digits) {
        constexpr std::string_view hex = "0123456789abcdef";
        for (unsigned i = digits; i != 0; --i)
            bytes.push_back(hex[(value >> ((i - 1) * 4)) & 15]);
    };
    append(phases.size(), 2);
    for (const auto& phase : phases) {
        append(phase.start_tick, 16);
        append(static_cast<std::uint8_t>(phase.category), 2);
        append(phase.precipitation, 4);
        append(phase.storm, 4);
    }
    append(strike_tick.has_value() ? 1 : 0, 2);
    if (strike_tick)
        append(*strike_tick, 16);
    return bytes;
}

bool WeatherSchedule::Decode(std::string_view bytes, WeatherSchedule& out) {
    if (bytes.size() < 8 || bytes.size() > kMaxEncodedBytes || !bytes.starts_with("WSC1"))
        return false;
    std::size_t cursor = 4;
    const auto read = [&bytes, &cursor](unsigned digits, std::uint64_t& value) {
        if (digits > bytes.size() - cursor)
            return false;
        value = 0;
        for (unsigned i = 0; i < digits; ++i) {
            const char c = bytes[cursor++];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
                return false;
            value = (value << 4) | static_cast<unsigned>(c <= '9' ? c - '0' : c - 'a' + 10);
        }
        return true;
    };
    std::uint64_t count = 0;
    if (!read(2, count) || count == 0 || count > kMaxPhases)
        return false;
    const auto minimum = 8 + static_cast<std::size_t>(count) * 26;
    if (bytes.size() != minimum && bytes.size() != minimum + 16)
        return false;
    WeatherSchedule decoded;
    decoded.phases.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        std::uint64_t tick = 0, category = 0, precipitation = 0, storm = 0;
        if (!read(16, tick) || !read(2, category) || !read(4, precipitation) || !read(4, storm) ||
            category >= kWeatherCategoryCount)
            return false;
        decoded.phases.push_back({tick,
                                  static_cast<WeatherCategory>(category),
                                  static_cast<std::uint16_t>(precipitation),
                                  static_cast<std::uint16_t>(storm)});
    }
    std::uint64_t present = 0;
    if (!read(2, present) || present > 1)
        return false;
    if (present != 0) {
        std::uint64_t tick = 0;
        if (!read(16, tick))
            return false;
        decoded.strike_tick = tick;
    }
    if (cursor != bytes.size() || !decoded.valid())
        return false;
    out = std::move(decoded);
    return true;
}

WeatherSample WeatherSchedule::Sample(std::uint64_t tick) const {
    if (!valid())
        return {};
    const auto upper = std::upper_bound(
        phases.begin(), phases.end(), tick, [](std::uint64_t time, const Phase& phase) {
            return time < phase.start_tick;
        });
    const auto& left = upper == phases.begin() ? phases.front() : *(upper - 1);
    const auto intensity = [&](std::uint16_t Phase::*member) {
        std::uint64_t value = left.*member;
        if (upper != phases.begin() && upper != phases.end()) {
            const auto span = upper->start_tick - left.start_tick;
            const auto elapsed = tick - left.start_tick;
            value = (value * (span - elapsed) + ((*upper).*member) * elapsed) / span;
        }
        return static_cast<float>(value) / 65535.0f;
    };
    return {.category = left.category,
            .precip_intensity = intensity(&Phase::precipitation),
            .storm_intensity = intensity(&Phase::storm),
            .wind = Vec2(0.0f)};
}

bool WeatherSystem::SetSchedule(const WeatherSchedule& schedule) {
    if (m_hasUpdatedOrRestored || !schedule.valid())
        return false;
    m_schedule = schedule;
    m_scheduleBytes = schedule.canonical_bytes();
    m_storm_cells.clear();
    m_strikes.clear();
    m_scheduledStrikes.reserve(1);
    m_scheduledPresentations.reserve(1);
    UpdateSchedule(0, Vec3(0.0f));
    return true;
}

void WeatherSystem::UpdateSchedule(std::uint64_t tick, const Vec3& anchor) {
    if (!m_schedule)
        return;
    m_last_tick = tick;
    m_scheduleAnchor = anchor;
    m_scheduledSample = m_schedule->Sample(tick);
    m_anchor_category = m_scheduledSample.category;
    m_scheduledStrikes.clear();
    if (!m_schedule->strike_tick || tick < *m_schedule->strike_tick ||
        tick - *m_schedule->strike_tick > kStrikePresentationGraceTicks) {
        m_scheduledPresentations.clear();
        return;
    }
    const auto strike_tick = *m_schedule->strike_tick;
    const auto seed = static_cast<std::uint64_t>(static_cast<std::uint32_t>(m_lightning_seed));
    const auto salt = Mix64(seed ^ strike_tick);
    const StrikeEvent strike{strike_tick,
                             anchor.x + (UnitFloat(salt) * 2.0f - 1.0f) * 32.0f,
                             anchor.z + (UnitFloat(salt ^ 1) * 2.0f - 1.0f) * 32.0f,
                             0.5f + UnitFloat(salt ^ 2) * 0.5f,
                             static_cast<std::uint32_t>(salt)};
    const bool undelivered =
        !m_scheduledDeliveredThrough || strike_tick > *m_scheduledDeliveredThrough;
    if (tick == strike_tick && undelivered)
        m_scheduledStrikes.push_back(strike);
    if (undelivered && m_scheduledPresentations.empty())
        m_scheduledPresentations.push_back(strike);
}

const char* WeatherCategoryName(WeatherCategory category) noexcept {
    switch (category) {
        case WeatherCategory::Clear:
            return "clear";
        case WeatherCategory::Overcast:
            return "overcast";
        case WeatherCategory::Rain:
            return "rain";
        case WeatherCategory::Snow:
            return "snow";
        case WeatherCategory::Fog:
            return "fog";
    }
    return "clear";
}

WeatherSystem::WeatherSystem(int world_seed)
    : m_weather_seed(world_seed + 12)
    , m_lightning_seed(world_seed + 13)
    , m_precip(kWeatherExtentCells, kWeatherCellSizeM)
    , m_category(kWeatherExtentCells, kWeatherCellSizeM)
    , m_grid_extent(kWeatherExtentCells)
    , m_grid_cell_size(kWeatherCellSizeM) {
    // Low-frequency FBm Simplex (same family the wind base + worldgen climate
    // noises use) so the FastNoise batch path matches the single-sample path.
    auto pressure = NewAmbientNoise<FastNoise::FractalFBm>();
    pressure->SetSource(NewAmbientNoise<FastNoise::Simplex>());
    pressure->SetOctaveCount(2);
    m_pressure_noise = pressure;

    auto temperature = NewAmbientNoise<FastNoise::FractalFBm>();
    temperature->SetSource(NewAmbientNoise<FastNoise::Simplex>());
    temperature->SetOctaveCount(2);
    m_temperature_noise = temperature;

    auto humidity = NewAmbientNoise<FastNoise::FractalFBm>();
    humidity->SetSource(NewAmbientNoise<FastNoise::Simplex>());
    humidity->SetOctaveCount(2);
    m_humidity_noise = humidity;

    const std::size_t count = m_precip.cell_count();
    m_scratch_px.assign(count, 0.0f);
    m_scratch_pz.assign(count, 0.0f);
    m_scratch_pressure.assign(count, 0.0f);
    m_scratch_temperature.assign(count, 0.0f);
    m_scratch_humidity.assign(count, 0.0f);

    // Seed the fields at tick 0 so a pre-Update sample is coherent.
    Update(0, Vec3(0.0f), nullptr);
    // Construction is setup; only a caller's tick or restore locks installation.
    m_hasUpdatedOrRestored = false;
    m_constructorState = true;
}

WeatherSystem::WeatherSystem(const WeatherSystem& other)
    : m_schedule(other.m_schedule)
    , m_scheduleBytes(other.m_scheduleBytes)
    , m_scheduledSample(other.m_scheduledSample)
    , m_scheduledStrikes(other.m_scheduledStrikes)
    , m_scheduledPresentations(other.m_scheduledPresentations)
    , m_scheduledDeliveredThrough(other.m_scheduledDeliveredThrough)
    , m_hasUpdatedOrRestored(other.m_hasUpdatedOrRestored)
    , m_scheduleAnchor(other.m_scheduleAnchor)
    , m_sessionBinding(other.m_sessionBinding)
    , m_regional_sample(other.m_regional_sample)
    , m_regional_hash(other.m_regional_hash)
    , m_regionalWeatherKeyed(other.m_regionalWeatherKeyed)
    , m_regionalProjectionWork(other.m_regionalProjectionWork)
    , m_regionalStormNodeChanges(other.m_regionalStormNodeChanges)
    , m_regionalStorms(other.m_regionalStorms)
    , m_regionalStrikes(other.m_regionalStrikes)
    , m_regionalStrikesDeliveredThrough(other.m_regionalStrikesDeliveredThrough)
    , m_hiddenRegionalStrikes(other.m_hiddenRegionalStrikes)
    , m_regionalStormIndex(other.m_regionalStormIndex)
    , m_regionalStormCache(other.m_regionalStormCache)
    , m_regionalStrikeCache(other.m_regionalStrikeCache)
    , m_regionalStormCacheValid(other.m_regionalStormCacheValid)
    , m_regionalStrikeCacheValid(other.m_regionalStrikeCacheValid)
    , m_weather_seed(other.m_weather_seed)
    , m_lightning_seed(other.m_lightning_seed)
    , m_precip(other.m_precip)
    , m_category(other.m_category)
    , m_grid_extent(other.m_grid_extent)
    , m_grid_cell_size(other.m_grid_cell_size)
    , m_anchor_wind(other.m_anchor_wind)
    , m_anchor_category(other.m_anchor_category)
    , m_last_tick(other.m_last_tick)
    , m_surface(other.m_surface)
    , m_fieldAnchor(other.m_fieldAnchor)
    , m_constructorState(other.m_constructorState)
    , m_storm_cells(other.m_storm_cells)
    , m_strikes(other.m_strikes)
    , m_pressure_noise(other.m_pressure_noise)
    , m_temperature_noise(other.m_temperature_noise)
    , m_humidity_noise(other.m_humidity_noise)
    , m_scratch_px(other.m_scratch_px)
    , m_scratch_pz(other.m_scratch_pz)
    , m_scratch_pressure(other.m_scratch_pressure)
    , m_scratch_temperature(other.m_scratch_temperature)
    , m_scratch_humidity(other.m_scratch_humidity) {
    if (m_schedule) {
        // Empty vector copies need the same one-event bound as initial installation.
        m_scheduledStrikes.reserve(1);
        m_scheduledPresentations.reserve(1);
    }
    if (other.m_sessionBinding.session) {
        SelectRegionalBackend(false);
    }
}

WeatherSystem::WeatherSystem(WeatherSystem&& other)
    : m_schedule(std::move(other.m_schedule))
    , m_scheduleBytes(std::move(other.m_scheduleBytes))
    , m_scheduledSample(other.m_scheduledSample)
    , m_scheduledStrikes(std::move(other.m_scheduledStrikes))
    , m_scheduledPresentations(std::move(other.m_scheduledPresentations))
    , m_scheduledDeliveredThrough(other.m_scheduledDeliveredThrough)
    , m_hasUpdatedOrRestored(other.m_hasUpdatedOrRestored)
    , m_scheduleAnchor(other.m_scheduleAnchor)
    , m_sessionBinding(other.m_sessionBinding)
    , m_regional_sample(std::move(other.m_regional_sample))
    , m_regional_hash(std::move(other.m_regional_hash))
    , m_regionalWeatherKeyed(other.m_regionalWeatherKeyed)
    , m_regionalProjectionWork(other.m_regionalProjectionWork)
    , m_regionalStormNodeChanges(other.m_regionalStormNodeChanges)
    , m_regionalStorms(std::move(other.m_regionalStorms))
    , m_regionalStrikes(std::move(other.m_regionalStrikes))
    , m_regionalStrikesDeliveredThrough(other.m_regionalStrikesDeliveredThrough)
    , m_hiddenRegionalStrikes(other.m_hiddenRegionalStrikes)
    , m_regionalStormIndex(std::move(other.m_regionalStormIndex))
    , m_regionalStormCache(std::move(other.m_regionalStormCache))
    , m_regionalStrikeCache(std::move(other.m_regionalStrikeCache))
    , m_regionalStormCacheValid(other.m_regionalStormCacheValid)
    , m_regionalStrikeCacheValid(other.m_regionalStrikeCacheValid)
    , m_weather_seed(other.m_weather_seed)
    , m_lightning_seed(other.m_lightning_seed)
    , m_precip(std::move(other.m_precip))
    , m_category(std::move(other.m_category))
    , m_grid_extent(other.m_grid_extent)
    , m_grid_cell_size(other.m_grid_cell_size)
    , m_anchor_wind(other.m_anchor_wind)
    , m_anchor_category(other.m_anchor_category)
    , m_last_tick(other.m_last_tick)
    , m_surface(other.m_surface)
    , m_fieldAnchor(other.m_fieldAnchor)
    , m_constructorState(other.m_constructorState)
    , m_storm_cells(std::move(other.m_storm_cells))
    , m_strikes(std::move(other.m_strikes))
    , m_pressure_noise(std::move(other.m_pressure_noise))
    , m_temperature_noise(std::move(other.m_temperature_noise))
    , m_humidity_noise(std::move(other.m_humidity_noise))
    , m_scratch_px(std::move(other.m_scratch_px))
    , m_scratch_pz(std::move(other.m_scratch_pz))
    , m_scratch_pressure(std::move(other.m_scratch_pressure))
    , m_scratch_temperature(std::move(other.m_scratch_temperature))
    , m_scratch_humidity(std::move(other.m_scratch_humidity)) {
    if (other.m_sessionBinding.session) {
        SelectRegionalBackend(false);
    }
}

void WeatherSystem::LocalCell(const Vec3& world_pos,
                              int& out_lx,
                              int& out_lz,
                              bool& in_region) const {
    const float cell = m_precip.cell_size_m();
    const std::int64_t gx = static_cast<std::int64_t>(std::floor(world_pos.x / cell));
    const std::int64_t gz = static_cast<std::int64_t>(std::floor(world_pos.z / cell));
    const std::int64_t lx = gx - m_precip.origin_cell_x();
    const std::int64_t lz = gz - m_precip.origin_cell_z();
    in_region = lx >= 0 && lz >= 0 && lx < static_cast<std::int64_t>(m_precip.extent_cells()) &&
                lz < static_cast<std::int64_t>(m_precip.extent_cells());
    out_lx = static_cast<int>(lx);
    out_lz = static_cast<int>(lz);
}

WeatherCategory
WeatherSystem::Classify(float pressure, float temperature, float humidity) noexcept {
    // High pressure: clear, unless very humid (-> overcast haze).
    if (pressure >= kClearPressure) {
        return humidity > 0.55f ? WeatherCategory::Overcast : WeatherCategory::Clear;
    }
    // Mid pressure: overcast, or fog when cold+humid+calm.
    if (pressure >= kOvercastPressure) {
        if (humidity > 0.35f && temperature < -0.10f) {
            return WeatherCategory::Fog;
        }
        return WeatherCategory::Overcast;
    }
    // Low pressure: precipitation. Cold -> snow, else rain.
    return temperature < kSnowTemperature ? WeatherCategory::Snow : WeatherCategory::Rain;
}

void WeatherSystem::RebuildFields(std::uint64_t tick, const Vec3& region_anchor) {
    // Anchor the grids on the streamed region (pure integer; same as wind).
    const float cell = m_precip.cell_size_m();
    const std::int64_t anchor_cx = static_cast<std::int64_t>(std::floor(region_anchor.x / cell));
    const std::int64_t anchor_cz = static_cast<std::int64_t>(std::floor(region_anchor.z / cell));
    const std::int64_t half = static_cast<std::int64_t>(m_precip.extent_cells()) / 2;
    m_precip.set_origin_cells(anchor_cx - half, anchor_cz - half);
    m_category.set_origin_cells(anchor_cx - half, anchor_cz - half);

    const int extent = m_precip.extent_cells();
    const std::size_t count = m_precip.cell_count();
    if (count == 0) {
        return;
    }

    // Sample coordinates: a slow tick-time scroll plus the cell world position,
    // through the FastNoise BATCH path (parity with GenSingle2D). Pressure uses
    // its own tick-drift coordinate so the whole region breathes together; the
    // climate channels add per-cell spatial structure.
    const double drift = static_cast<double>(tick) * kPressureDriftPerTick;
    const double scroll = static_cast<double>(tick) * kClimateScrollPerTick;
    const float base_world_x =
        (static_cast<float>(m_precip.origin_cell_x()) + 0.5f) * cell + static_cast<float>(scroll);
    const float base_world_z =
        (static_cast<float>(m_precip.origin_cell_z()) + 0.5f) * cell + static_cast<float>(scroll);

    float* px = m_scratch_px.data();
    float* pz = m_scratch_pz.data();
    for (int lz = 0; lz < extent; ++lz) {
        for (int lx = 0; lx < extent; ++lx) {
            const std::size_t i = m_precip.index(lx, lz);
            // Fold the slow pressure drift into the X coordinate so the whole
            // region's pressure evolves over time while keeping spatial variety.
            px[i] = (base_world_x + static_cast<float>(lx) * cell) * kClimateNoiseFrequency +
                    static_cast<float>(drift) * kPressureNoiseFrequency;
            pz[i] = (base_world_z + static_cast<float>(lz) * cell) * kClimateNoiseFrequency;
        }
    }

    m_pressure_noise->GenPositionArray2D(
        m_scratch_pressure.data(), static_cast<int>(count), px, pz, 0.0f, 0.0f, m_weather_seed);
    // Distinct seed salts for the climate channels so temperature/humidity are
    // decorrelated from pressure but still come from the +12 stream.
    m_temperature_noise->GenPositionArray2D(m_scratch_temperature.data(),
                                            static_cast<int>(count),
                                            px,
                                            pz,
                                            0.0f,
                                            0.0f,
                                            m_weather_seed + 101);
    m_humidity_noise->GenPositionArray2D(m_scratch_humidity.data(),
                                         static_cast<int>(count),
                                         px,
                                         pz,
                                         0.0f,
                                         0.0f,
                                         m_weather_seed + 211);

    for (int lz = 0; lz < extent; ++lz) {
        for (int lx = 0; lx < extent; ++lx) {
            const std::size_t i = m_precip.index(lx, lz);
            const float pressure = m_scratch_pressure[i];
            const float temperature = m_scratch_temperature[i];
            // humidity noise is in ~[-1, 1]; remap to [0, 1] for the thresholds.
            const float humidity = 0.5f * (m_scratch_humidity[i] + 1.0f);
            const WeatherCategory cat = Classify(pressure, temperature, humidity);
            m_category.cells()[i] = static_cast<std::uint8_t>(cat);

            // Category base precipitation: only rain/snow precipitate; overcast/
            // fog are dry-but-grey. Scaled by how far below the precip threshold
            // the pressure sits (deeper low => heavier base precip).
            float base_precip = 0.0f;
            if (cat == WeatherCategory::Rain || cat == WeatherCategory::Snow) {
                const float depth = kOvercastPressure - pressure; // > 0 in this branch
                base_precip = depth > 0.0f ? (depth > 0.6f ? 0.6f : depth) : 0.0f;
            }
            m_precip.cells()[i] = base_precip;
        }
    }

    // Anchor diagnostics: the category + wind under the stream anchor.
    int alx = 0;
    int alz = 0;
    bool in_region = false;
    LocalCell(region_anchor, alx, alz, in_region);
    if (in_region) {
        m_anchor_category = static_cast<WeatherCategory>(m_category.at(alx, alz));
    } else {
        m_anchor_category = WeatherCategory::Clear;
    }
}

void WeatherSystem::StepStormCells(std::uint64_t tick,
                                   const Vec3& region_anchor,
                                   const WindFieldSystem* wind) {
    // 1) Age + advect existing cells; drop expired ones. Canonical spawn order is
    // preserved (erase-by-index keeps relative order).
    std::vector<StormCell> survivors;
    survivors.reserve(m_storm_cells.size());
    for (StormCell cell : m_storm_cells) {
        const std::uint64_t age = tick - cell.spawn_tick;
        if (age >= cell.lifetime_ticks) {
            continue; // expired
        }
        // Advect by the local wind (ground layer) if available; else drift on the
        // stored velocity. fixed_dt at 30 Hz; we advance one tick.
        if (wind) {
            const Vec2 w = wind->SampleWind(Vec3(cell.center_world.x, 5.0f, cell.center_world.y),
                                            WindLayer::Ground);
            cell.velocity = w;
        }
        // One tick of advection (1/30 s). Position is world XZ stored in Vec2.
        const float dt = 1.0f / 30.0f;
        cell.center_world.x += cell.velocity.x * dt;
        cell.center_world.y += cell.velocity.y * dt;

        // Intensity envelope: ramp in over kStormRampTicks, hold, decay out.
        const std::uint32_t a = static_cast<std::uint32_t>(age);
        float env;
        if (a < kStormRampTicks) {
            env = static_cast<float>(a) / static_cast<float>(kStormRampTicks);
        } else if (a > cell.lifetime_ticks - kStormRampTicks) {
            const std::uint32_t remain = cell.lifetime_ticks - a;
            env = static_cast<float>(remain) / static_cast<float>(kStormRampTicks);
        } else {
            env = 1.0f;
        }
        cell.intensity = kStormPeakIntensity * env;
        survivors.push_back(cell);
    }
    m_storm_cells.swap(survivors);

    // 2) Spawn opportunity on the fixed epoch. Deterministic coin keyed on the
    // epoch index + the seed + the anchored region cell (so distinct regions get
    // distinct schedules). NO wall-clock, NO std::random.
    if (tick > 0 && (tick % kStormSpawnEpochTicks) == 0) {
        const std::uint64_t epoch = tick / kStormSpawnEpochTicks;
        const std::int64_t region_cx =
            static_cast<std::int64_t>(std::floor(region_anchor.x / m_precip.cell_size_m()));
        const std::int64_t region_cz =
            static_cast<std::int64_t>(std::floor(region_anchor.z / m_precip.cell_size_m()));
        std::uint64_t key = static_cast<std::uint64_t>(static_cast<std::uint32_t>(m_weather_seed));
        key = Mix64(key ^ (epoch * 0x100000001b3ull));
        key ^= static_cast<std::uint64_t>(region_cx) * 0x9e3779b1u;
        key ^= static_cast<std::uint64_t>(region_cz) * 0x85ebca77u;

        const float coin = UnitFloat(key);
        // ~55% of epochs spawn a cell (until the cap), giving a steady but bounded
        // population the Endurance300Storm gate can exercise.
        if (coin < 0.55f && static_cast<int>(m_storm_cells.size()) < kMaxStormCells) {
            StormCell cell;
            // Spawn position: offset from the anchor by a seeded vector within the
            // streamed extent so cells sweep across the region.
            const float half_extent_m =
                0.5f * static_cast<float>(m_precip.extent_cells()) * m_precip.cell_size_m();
            const float ox = (UnitFloat(key ^ 0xAAAA5555ull) * 2.0f - 1.0f) * half_extent_m * 0.8f;
            const float oz = (UnitFloat(key ^ 0x5555AAAAull) * 2.0f - 1.0f) * half_extent_m * 0.8f;
            cell.center_world = Vec2(region_anchor.x + ox, region_anchor.z + oz);
            // Initial velocity from the wind at the spawn point (ground layer).
            if (wind) {
                cell.velocity = wind->SampleWind(
                    Vec3(cell.center_world.x, 5.0f, cell.center_world.y), WindLayer::Ground);
            }
            cell.intensity = 0.0f;
            cell.spawn_tick = tick;
            cell.lifetime_ticks = kStormLifetimeTicks;
            // Per-cell salt derived from the schedule key (deterministic, unique
            // per epoch).  seeds its strike stream from this.
            cell.seed_salt = static_cast<std::uint32_t>(Mix64(key ^ 0xC0FFEEull) & 0xffffffffull);
            m_storm_cells.push_back(cell);
        }
    }
}

void WeatherSystem::StepStrikes(std::uint64_t tick) {
    // 1) Evict strikes that have already landed (strike_tick < current tick). The
    // schedule keeps only the current + near-future window so memory stays flat.
    // Canonical spawn order is preserved; expired entries are removed in place.
    if (!m_strikes.empty()) {
        std::vector<StrikeEvent> live;
        live.reserve(m_strikes.size());
        for (const StrikeEvent& s : m_strikes) {
            if (s.strike_tick >= tick) {
                live.push_back(s);
            }
        }
        m_strikes.swap(live);
    }

    // 2) Strike opportunity on the fixed epoch. Each qualifying storm cell draws
    // from its OWN seeded stream: splitmix64 seeded from (seed+13, cell seed_salt,
    // strike-epoch index). NO wall-clock, NO std::random. A cell strikes when its
    // draw clears a probability that scales with its current intensity envelope, so
    // only storms at/above the threshold strike and the strongest strike most.
    if (tick == 0 || (tick % kStrikeEpochTicks) != 0) {
        return;
    }
    const std::uint64_t epoch = tick / kStrikeEpochTicks;
    for (const StormCell& cell : m_storm_cells) {
        if (cell.intensity < kStrikeIntensityThreshold) {
            continue;
        }
        // splitmix64 stream seed: fold the +13 lightning seed, the cell salt, and
        // the strike-epoch into one key, then advance the splitmix state. Pure
        // integer arithmetic -> bit-stable on every machine, identical across runs.
        std::uint64_t state =
            static_cast<std::uint64_t>(static_cast<std::uint32_t>(m_lightning_seed));
        state = Mix64(state ^ (static_cast<std::uint64_t>(cell.seed_salt) * 0x9e3779b97f4a7c15ull));
        state = Mix64(state ^ (epoch * 0xff51afd7ed558ccdull));

        // Draw 1: strike coin. Probability scales with intensity over the
        // threshold-to-peak range (kStrikeProbabilityAtPeak at full intensity).
        const std::uint64_t k_coin = Mix64(state);
        const float coin = UnitFloat(k_coin);
        const float prob = kStrikeProbabilityAtPeak * cell.intensity;
        if (coin >= prob) {
            continue;
        }
        if (static_cast<int>(m_strikes.size()) >= kMaxLiveStrikes) {
            break; // bounded : drop further strikes this epoch
        }

        // Draws 2-4: scatter offset + magnitude (independent splitmix outputs).
        const float ox =
            (UnitFloat(Mix64(state ^ 0x1111222233334444ull)) * 2.0f - 1.0f) * kStrikeScatterM;
        const float oz =
            (UnitFloat(Mix64(state ^ 0x5555666677778888ull)) * 2.0f - 1.0f) * kStrikeScatterM;
        const float mag_draw = UnitFloat(Mix64(state ^ 0x99990000AAAABBBBull));

        StrikeEvent s;
        s.strike_tick = tick; // lands on this opportunity tick (replayable)
        s.world_x = cell.center_world.x + ox;
        s.world_z = cell.center_world.y + oz;
        // Magnitude: storm intensity blended with the per-strike draw so strong
        // storms strike harder but every strike has some variety. Clamped [0, 1].
        s.magnitude = std::min(1.0f, 0.55f * cell.intensity + 0.45f * mag_draw);
        s.storm_salt = cell.seed_salt;
        m_strikes.push_back(s);
    }

    // 3) Canonical order: strike_tick asc, then storm_salt, then x, then z. Sorting
    // is over a bounded set; keeps the sub-hash byte layout independent of storm-
    // cell iteration order (defensive determinism). Bit-exact float compares.
    std::sort(m_strikes.begin(), m_strikes.end(), [](const StrikeEvent& a, const StrikeEvent& b) {
        if (a.strike_tick != b.strike_tick)
            return a.strike_tick < b.strike_tick;
        if (a.storm_salt != b.storm_salt)
            return a.storm_salt < b.storm_salt;
        if (DeterministicMath::BitsOf(a.world_x) != DeterministicMath::BitsOf(b.world_x)) {
            return DeterministicMath::BitsOf(a.world_x) < DeterministicMath::BitsOf(b.world_x);
        }
        return DeterministicMath::BitsOf(a.world_z) < DeterministicMath::BitsOf(b.world_z);
    });
}

std::vector<StrikeEvent> WeatherSystem::StrikesThisTick() const {
    if (m_schedule)
        return m_scheduledStrikes;
    std::vector<StrikeEvent> out;
    if (m_regionalWeatherKeyed) {
        if (m_regionalStrikesDeliveredThrough &&
            m_last_tick <= *m_regionalStrikesDeliveredThrough) {
            return out;
        }
        auto event = m_regionalStrikes.lower_bound({m_last_tick, 0, 0, 0});
        while (event != m_regionalStrikes.end() && std::get<0>(event->first) == m_last_tick) {
            out.push_back(event->second);
            ++event;
        }
    } else {
        for (const auto& strike : m_strikes) {
            if (strike.strike_tick == m_last_tick) {
                out.push_back(strike);
            }
        }
    }
    return out;
}

namespace {

bool SameStormProjection(const StormCell& a, const StormCell& b) {
    return DeterministicMath::BitsOf(a.center_world.x) ==
               DeterministicMath::BitsOf(b.center_world.x) &&
           DeterministicMath::BitsOf(a.center_world.y) ==
               DeterministicMath::BitsOf(b.center_world.y) &&
           DeterministicMath::BitsOf(a.velocity.x) == DeterministicMath::BitsOf(b.velocity.x) &&
           DeterministicMath::BitsOf(a.velocity.y) == DeterministicMath::BitsOf(b.velocity.y) &&
           DeterministicMath::BitsOf(a.intensity) == DeterministicMath::BitsOf(b.intensity) &&
           a.spawn_tick == b.spawn_tick && a.lifetime_ticks == b.lifetime_ticks &&
           a.seed_salt == b.seed_salt;
}

template<typename Visitor>
void VisitStormBins(const StormCell& storm, const Visitor& visit) {
    const auto& center = storm.center_world;
    if (!std::isfinite(center.x) || !std::isfinite(center.y))
        return;
    // Double bin coordinates avoid integer conversion overflow even for extreme queries.
    const std::array xs{
        std::floor((static_cast<double>(center.x) - kStormRadiusM) / kStormBinSizeM),
        std::floor((static_cast<double>(center.x) + kStormRadiusM) / kStormBinSizeM)};
    const std::array zs{
        std::floor((static_cast<double>(center.y) - kStormRadiusM) / kStormBinSizeM),
        std::floor((static_cast<double>(center.y) + kStormRadiusM) / kStormBinSizeM)};
    // Two endpoints per axis, at most four references per storm.
    for (std::size_t x = 0; x < xs.size(); ++x) {
        if (x == 1 && xs[0] == xs[1])
            continue;
        for (std::size_t z = 0; z < zs.size(); ++z) {
            if (z == 1 && zs[0] == zs[1])
                continue;
            visit(std::array{xs[x], zs[z]});
        }
    }
}

} // namespace

void WeatherSystem::PutRegionalStorm(const StormCell& storm) {
    PutRegionalStormAt({storm.spawn_tick, storm.seed_salt}, storm);
}

void WeatherSystem::PutRegionalStormAt(StormIdentity identity, const StormCell& storm) {
    ++m_regionalProjectionWork;
    const auto found = m_regionalStorms.find(identity);
    if (found != m_regionalStorms.end() && SameStormProjection(found->second, storm)) {
        return;
    }
    std::array<StormBin, 4> bins{};
    std::size_t bin_count = 0;
    VisitStormBins(storm, [&](const StormBin& bin) { bins[bin_count++] = bin; });
    const std::span<const StormBin> next_bins(bins.data(), bin_count);
    if (found != m_regionalStorms.end()) {
        VisitStormBins(found->second, [&](const StormBin& bin) {
            ++m_regionalProjectionWork;
            if (std::find(next_bins.begin(), next_bins.end(), bin) != next_bins.end()) {
                return;
            }
            const auto entry = m_regionalStormIndex.find(bin);
            if (entry != m_regionalStormIndex.end()) {
                m_regionalStormNodeChanges += entry->second.erase(identity);
                if (entry->second.empty()) {
                    m_regionalStormIndex.erase(entry);
                    ++m_regionalStormNodeChanges;
                }
            }
        });
        found->second = storm;
    } else {
        m_regionalStorms.emplace(identity, storm);
        ++m_regionalStormNodeChanges;
    }
    for (const auto& bin : next_bins) {
        ++m_regionalProjectionWork;
        const auto [entry, bin_inserted] = m_regionalStormIndex.try_emplace(bin);
        const auto [member, inserted] = entry->second.insert_or_assign(identity, storm);
        (void)member;
        m_regionalStormNodeChanges +=
            static_cast<std::size_t>(bin_inserted) + static_cast<std::size_t>(inserted);
    }
    m_regionalStormCacheValid = false;
}

void WeatherSystem::EraseRegionalStorm(StormIdentity identity) {
    ++m_regionalProjectionWork;
    const auto found = m_regionalStorms.find(identity);
    if (found == m_regionalStorms.end()) {
        return;
    }
    VisitStormBins(found->second, [&](const StormBin& bin) {
        ++m_regionalProjectionWork;
        const auto entry = m_regionalStormIndex.find(bin);
        if (entry != m_regionalStormIndex.end()) {
            m_regionalStormNodeChanges += entry->second.erase(identity);
            if (entry->second.empty()) {
                m_regionalStormIndex.erase(entry);
                ++m_regionalStormNodeChanges;
            }
        }
    });
    m_regionalStorms.erase(found);
    ++m_regionalStormNodeChanges;
    m_regionalStormCacheValid = false;
}

void WeatherSystem::PutRegionalStrike(const StrikeEvent& strike) {
    ++m_regionalProjectionWork;
    const auto [entry, inserted] =
        m_regionalStrikes.insert_or_assign({strike.strike_tick,
                                            strike.storm_salt,
                                            DeterministicMath::BitsOf(strike.world_x),
                                            DeterministicMath::BitsOf(strike.world_z)},
                                           strike);
    (void)entry;
    if (inserted && m_regionalStrikesDeliveredThrough &&
        strike.strike_tick <= *m_regionalStrikesDeliveredThrough) {
        ++m_hiddenRegionalStrikes;
    }
    m_regionalStrikeCacheValid = false;
}
void WeatherSystem::EraseRegionalStrike(const StrikeEvent& strike) {
    ++m_regionalProjectionWork;
    const auto removed = m_regionalStrikes.erase({strike.strike_tick,
                                                  strike.storm_salt,
                                                  DeterministicMath::BitsOf(strike.world_x),
                                                  DeterministicMath::BitsOf(strike.world_z)});
    if (removed != 0 && m_regionalStrikesDeliveredThrough &&
        strike.strike_tick <= *m_regionalStrikesDeliveredThrough) {
        --m_hiddenRegionalStrikes;
    }
    m_regionalStrikeCacheValid = false;
}

void WeatherSystem::RevealRegionalStrikeSchedule() {
    m_regionalStrikesDeliveredThrough.reset();
    m_hiddenRegionalStrikes = 0;
    m_regionalStrikeCacheValid = false;
}

void WeatherSystem::RebuildRegionalStormIndex() {
    m_regionalStormIndex.clear();
    m_regionalStorms.clear();
    for (std::size_t index = 0; index < m_storm_cells.size(); ++index) {
        PutRegionalStormAt({index, 0}, m_storm_cells[index]);
    }
}

void WeatherSystem::BindRegionalBackend(std::function<WeatherSample(const Vec3&)> sample,
                                        std::function<std::string()> hash) {
    if (static_cast<bool>(sample) != static_cast<bool>(hash)) {
        throw std::invalid_argument("regional backend needs both a sampler and a hash");
    }
    SelectRegionalBackend(static_cast<bool>(sample));
    m_sessionBinding.session = nullptr;
    m_regional_sample = std::move(sample);
    m_regional_hash = std::move(hash);
}

void WeatherSystem::SelectRegionalBackend(bool enabled) {
    if (!enabled && m_regionalWeatherKeyed) {
        m_storm_cells = StormCells();
        m_strikes = StrikeSchedule();
        m_regionalWeatherKeyed = false;
    }
    if (!enabled) {
        m_regionalStorms.clear();
        m_regionalStrikes.clear();
        m_regionalStormIndex.clear();
        m_regionalStrikesDeliveredThrough.reset();
        m_hiddenRegionalStrikes = 0;
        m_regionalStormCache.clear();
        m_regionalStrikeCache.clear();
        m_regionalStormCacheValid = m_regionalStrikeCacheValid = false;
    }
    if (enabled && !m_regionalWeatherKeyed) {
        RebuildRegionalStormIndex();
    }
}

void WeatherSystem::AdoptRegionalWeather(std::uint64_t tick,
                                         const Vec3& anchor,
                                         std::vector<StormCell> storms,
                                         std::vector<StrikeEvent> strikes,
                                         bool identity_ordered,
                                         bool restoring) {
    if (restoring)
        m_surface = {};
    m_regionalWeatherKeyed = identity_ordered;
    m_regionalStormIndex.clear();
    m_regionalStorms.clear();
    m_regionalStrikes.clear();
    m_regionalStrikesDeliveredThrough = restoring ? std::optional(tick) : std::nullopt;
    m_hiddenRegionalStrikes = 0;
    m_regionalStormCacheValid = m_regionalStrikeCacheValid = false;
    if (m_schedule && restoring) {
        m_scheduledDeliveredThrough = tick;
        m_scheduledPresentations.clear();
    }
    if (identity_ordered) {
        for (const auto& storm : storms) {
            PutRegionalStorm(storm);
        }
        for (const auto& strike : strikes) {
            PutRegionalStrike(strike);
        }
    } else {
        m_storm_cells = std::move(storms);
        m_strikes = std::move(strikes);
        RebuildRegionalStormIndex();
    }
    RefreshRegionalWeather(tick, anchor);
}

const std::vector<StormCell>& WeatherSystem::StormCells() const {
    if (m_schedule) {
        // A schedule declares weather directly, without procedural storm cells.
        static const std::vector<StormCell> empty;
        return empty;
    }
    if (!m_regionalWeatherKeyed) {
        return m_storm_cells;
    }
    if (!m_regionalStormCacheValid) {
        m_regionalStormCache.clear();
        for (const auto& [identity, storm] : m_regionalStorms) {
            (void)identity;
            m_regionalStormCache.push_back(storm);
        }
        m_regionalStormCacheValid = true;
    }
    return m_regionalStormCache;
}
const std::vector<StrikeEvent>& WeatherSystem::StrikeSchedule() const {
    if (m_schedule)
        return m_scheduledPresentations;
    if (!m_regionalWeatherKeyed) {
        return m_strikes;
    }
    if (!m_regionalStrikeCacheValid) {
        m_regionalStrikeCache.clear();
        for (const auto& [identity, strike] : m_regionalStrikes) {
            (void)identity;
            if (!m_regionalStrikesDeliveredThrough ||
                strike.strike_tick > *m_regionalStrikesDeliveredThrough) {
                m_regionalStrikeCache.push_back(strike);
            }
        }
        m_regionalStrikeCacheValid = true;
    }
    return m_regionalStrikeCache;
}

void WeatherSystem::RefreshRegionalWeather(std::uint64_t tick, const Vec3& anchor) {
    m_hasUpdatedOrRestored = true;
    m_constructorState = false;
    m_last_tick = tick;
    if (HasRegionalBackend()) {
        const auto sample = SampleRegional(anchor);
        m_anchor_category = sample.category;
        m_anchor_wind = sample.wind;
    }
    UpdateSchedule(tick, anchor);
}

void WeatherSystem::RefreshRegionalWeather(std::uint64_t tick,
                                           const Vec3& anchor,
                                           std::vector<StrikeEvent> strikes) {
    RefreshRegionalWeather(tick, anchor);
    if (!m_regionalWeatherKeyed) {
        m_strikes = std::move(strikes);
        return;
    }
    m_regionalStrikes.clear();
    RevealRegionalStrikeSchedule();
    for (const auto& strike : strikes) {
        PutRegionalStrike(strike);
    }
}

void WeatherSystem::UpdateRegionalStorm(std::size_t index, const StormCell& storm) {
    if (!m_regionalWeatherKeyed) {
        m_storm_cells.at(index) = storm;
        PutRegionalStormAt({index, 0}, storm);
        return;
    }
    const auto previous = StormCells().at(index);
    if (previous.spawn_tick != storm.spawn_tick || previous.seed_salt != storm.seed_salt) {
        EraseRegionalStorm({previous.spawn_tick, previous.seed_salt});
    }
    PutRegionalStorm(storm);
}

const WeatherSystem::StormEntries* WeatherSystem::RegionalStormEntries(const Vec3& position) const {
    if (!std::isfinite(position.x) || !std::isfinite(position.z)) {
        return nullptr;
    }
    const auto found =
        m_regionalStormIndex.find({std::floor(static_cast<double>(position.x) / kStormBinSizeM),
                                   std::floor(static_cast<double>(position.z) / kStormBinSizeM)});
    return found == m_regionalStormIndex.end() ? nullptr : &found->second;
}

std::size_t WeatherSystem::storm_candidates_at(const Vec3& world_pos) const {
    if (m_schedule) {
        return 0;
    }
    if (!HasRegionalBackend()) {
        return m_storm_cells.size();
    }
    const auto* entries = RegionalStormEntries(world_pos);
    return entries ? entries->size() : 0;
}

float WeatherSystem::StormPrecipAt(const Vec3& world_pos) const {
    float precip = 0.0f;
    const auto add = [&world_pos, &precip](const StormCell& cell) {
        const float dx = world_pos.x - cell.center_world.x;
        const float dz = world_pos.z - cell.center_world.y;
        const float dist = DeterministicMath::Sqrt(dx * dx + dz * dz);
        if (dist >= kStormRadiusM) {
            return;
        }
        const float t = 1.0f - (dist / kStormRadiusM);
        const float falloff = t * t;
        precip += cell.intensity * falloff;
    };
    if (HasRegionalBackend()) {
        if (const auto* entries = RegionalStormEntries(world_pos)) {
            for (const auto& [identity, cell] : *entries) {
                (void)identity;
                add(cell);
            }
        }
    } else {
        for (const auto& cell : m_storm_cells) {
            add(cell);
        }
    }
    return precip > 1.0f ? 1.0f : precip;
}

float WeatherSystem::StormIntensityAt(const Vec3& world_pos) const {
    float best = 0.0f;
    const auto add = [&world_pos, &best](const StormCell& cell) {
        const float dx = world_pos.x - cell.center_world.x;
        const float dz = world_pos.z - cell.center_world.y;
        const float dist = DeterministicMath::Sqrt(dx * dx + dz * dz);
        if (dist < kStormRadiusM) {
            const float t = 1.0f - (dist / kStormRadiusM);
            const float value = cell.intensity * t;
            if (value > best) {
                best = value;
            }
        }
    };
    if (HasRegionalBackend()) {
        if (const auto* entries = RegionalStormEntries(world_pos)) {
            for (const auto& [identity, cell] : *entries) {
                (void)identity;
                add(cell);
            }
        }
    } else {
        for (const auto& cell : m_storm_cells) {
            add(cell);
        }
    }
    return best;
}

void WeatherSystem::UpdateFromClock(std::uint64_t tick,
                                    const Vec3& region_anchor,
                                    WindFieldSystem& wind) {
    m_hasUpdatedOrRestored = true;
    m_constructorState = false;
    if (m_schedule) {
        wind.ClearStormPerturbations();
        wind.Update(tick, region_anchor);
        Update(tick, region_anchor, &wind);
        return;
    }
    if (HasRegionalBackend()) {
        m_last_tick = tick;
        wind.Update(tick, region_anchor);
        UpdateSchedule(tick, region_anchor);
        StepSurfaces(region_anchor);
        return;
    }
    wind.ClearStormPerturbations();
    wind.Update(tick, region_anchor);
    Update(tick, region_anchor, &wind);
    for (const auto& storm : m_storm_cells)
        wind.InjectStormPerturbation({storm.center_world, 96.0f, storm.velocity, storm.intensity});
    wind.Update(tick, region_anchor);
    m_anchor_wind =
        wind.SampleWind(Vec3(region_anchor.x, 5.0f, region_anchor.z), WindLayer::Ground);
}

bool ValidAmbientContinuation(const AmbientContinuation& state) {
    for (int axis = 0; axis < 3; ++axis) {
        if (!std::isfinite(state.anchor[axis]) || state.anchor[axis] < -16777216.0f ||
            state.anchor[axis] >= 16777216.0f) {
            return false;
        }
    }
    if (state.tick > world::WorldClock::kTickLimit || state.storms.size() > kMaxStormCells ||
        state.strikes.size() > kMaxLiveStrikes || state.wind.size() > kMaxStormCells ||
        (state.constructor_state &&
         (state.tick != 0 || state.anchor != Vec3(0) || !state.storms.empty() ||
          !state.strikes.empty() || !state.wind.empty()))) {
        return false;
    }
    const auto finite = [](float value) {
        return std::isfinite(value);
    };
    const auto position = [&finite](const Vec2& value) {
        return finite(value.x) && finite(value.y) && std::abs(value.x) < 33554432.0f &&
               std::abs(value.y) < 33554432.0f;
    };
    const auto unit = [&finite](float value) {
        return finite(value) && value >= 0 && value <= 1;
    };
    for (std::size_t i = 0; i < state.storms.size(); ++i) {
        const auto& storm = state.storms[i];
        if (!position(storm.center_world) || !position(storm.velocity) || !unit(storm.intensity) ||
            storm.lifetime_ticks != kStormLifetimeTicks || storm.spawn_tick > state.tick ||
            state.tick - storm.spawn_tick >= storm.lifetime_ticks ||
            (i != 0 && state.storms[i - 1].spawn_tick >= storm.spawn_tick)) {
            return false;
        }
    }
    const auto strike_key = [](const StrikeEvent& strike) {
        return std::tuple(strike.strike_tick,
                          strike.storm_salt,
                          DeterministicMath::BitsOf(strike.world_x),
                          DeterministicMath::BitsOf(strike.world_z));
    };
    for (std::size_t i = 0; i < state.strikes.size(); ++i) {
        const auto& strike = state.strikes[i];
        if (strike.strike_tick < state.tick || strike.strike_tick > world::WorldClock::kTickLimit ||
            !position({strike.world_x, strike.world_z}) || !unit(strike.magnitude) ||
            (i != 0 && strike_key(state.strikes[i - 1]) > strike_key(strike))) {
            return false;
        }
    }
    for (const auto& perturbation : state.wind) {
        if (!position(perturbation.center_world) || !position(perturbation.velocity) ||
            perturbation.radius_m != 96.0f || !unit(perturbation.intensity) ||
            perturbation.intensity == 0) {
            return false;
        }
    }
    return std::is_sorted(state.wind.begin(), state.wind.end(), AmbientWindPerturbationLess);
}

bool WeatherSystem::CaptureContinuation(const WindFieldSystem& wind,
                                        AmbientContinuation& state) const {
    const auto inputs = wind.continuation_perturbations();
    if (m_schedule || HasRegionalBackend() || !inputs || wind.last_tick() != m_last_tick ||
        wind.field_anchor() != m_fieldAnchor || m_storm_cells.size() > kMaxStormCells ||
        m_strikes.size() > kMaxLiveStrikes) {
        return false;
    }
    AmbientContinuation candidate{.tick = m_last_tick,
                                  .anchor = m_fieldAnchor,
                                  .constructor_state = m_constructorState,
                                  .storms = m_storm_cells,
                                  .strikes = m_strikes,
                                  .wind = {inputs->begin(), inputs->end()}};
    if (!ValidAmbientContinuation(candidate)) {
        return false;
    }
    state = std::move(candidate);
    return true;
}

void WeatherSystem::RestoreContinuation(const AmbientContinuation& state, WindFieldSystem& wind) {
    if (m_schedule || HasRegionalBackend() || !ValidAmbientContinuation(state)) {
        throw std::invalid_argument("invalid ambient continuation");
    }
    wind.RestoreContinuation(state);
    m_surface = {};
    RebuildFields(state.tick, state.anchor);
    m_storm_cells = state.storms;
    m_strikes = state.strikes;
    m_last_tick = state.tick;
    m_fieldAnchor = state.anchor;
    m_hasUpdatedOrRestored = true;
    m_constructorState = state.constructor_state;
    m_anchor_wind =
        state.constructor_state
            ? Vec2(0)
            : wind.SampleWind(Vec3(state.anchor.x, 5.0f, state.anchor.z), WindLayer::Ground);
}

void WeatherSystem::RestoreAtTick(std::uint64_t tick,
                                  const Vec3& region_anchor,
                                  WindFieldSystem& wind) {
    m_surface = {};
    m_hasUpdatedOrRestored = true;
    m_constructorState = false;
    if (m_schedule) {
        m_scheduledDeliveredThrough = tick;
        m_scheduledPresentations.clear();
        UpdateFromClock(tick, region_anchor, wind);
        return;
    }
    if (HasRegionalBackend()) {
        // Storms are adopted projections; wind still has to reach the restored tick.
        UpdateFromClock(tick, region_anchor, wind);
        return;
    }
    // At most ceil(240/45) storms can coexist, below the cap. Motion samples
    // base wind, so earlier storms cannot affect the survivors of this window.
    static_assert(kMaxStormCells >
                  (kStormLifetimeTicks + kStormSpawnEpochTicks - 1) / kStormSpawnEpochTicks);
    m_storm_cells.clear();
    m_strikes.clear();
    const std::uint64_t first = tick >= kStormLifetimeTicks ? tick - kStormLifetimeTicks + 1 : 1;
    for (std::uint64_t t = first; t < tick; ++t) {
        wind.ClearStormPerturbations();
        wind.Update(t, region_anchor);
        StepStormCells(t, region_anchor, &wind);
    }
    UpdateFromClock(tick, region_anchor, wind);
}

void WeatherSystem::Update(std::uint64_t tick,
                           const Vec3& region_anchor,
                           const WindFieldSystem* wind) {
    m_hasUpdatedOrRestored = true;
    m_constructorState = false;
    m_last_tick = tick;
    if (m_schedule) {
        UpdateSchedule(tick, region_anchor);
        m_anchor_wind =
            wind ? wind->SampleWind(Vec3(region_anchor.x, 5.0f, region_anchor.z), WindLayer::Ground)
                 : Vec2(0.0f);
        StepSurfaces(region_anchor);
        return;
    }
    if (HasRegionalBackend())
        return;
    // 1) Category map + base precipitation field for this tick.
    m_fieldAnchor = region_anchor;
    RebuildFields(tick, region_anchor);
    // 2) Storm cells: age/advect existing, spawn on the deterministic schedule.
    StepStormCells(tick, region_anchor, wind);
    // 3) Lightning strikes: storm cells at/above the intensity threshold schedule
    // strike events from the seed+13 stream. MUST run after the storm
    // step so cell intensities + salts are current; folded into the weather sub-hash.
    StepStrikes(tick);
    // 4) Anchor wind diagnostic (for the overlay's wind-direction uniform).
    if (wind) {
        m_anchor_wind =
            wind->SampleWind(Vec3(region_anchor.x, 5.0f, region_anchor.z), WindLayer::Ground);
    } else {
        m_anchor_wind = Vec2(0.0f);
    }
    StepSurfaces(region_anchor);
}

void WeatherSystem::StepSurfaces(const Vec3& anchor) {
    const world::WorldClock fallback;
    const auto& clock =
        m_sessionBinding.session ? m_sessionBinding.session->GetWorldClock() : fallback;
    const float phase = static_cast<float>(clock.solar_phase(m_last_tick));
    const float daylight = std::max(0.0f, 1 - 4 * std::abs(phase - .5f));
    // Regional weather exposes seasons rather than the legacy temperature grid.
    const float warmth = 1 - 2 * std::abs(static_cast<float>(clock.year_phase(m_last_tick)) - .5f);
    m_surface.Advance(m_last_tick, anchor.x, anchor.z, [&](float x, float z) {
        const Vec3 position(x, anchor.y, z);
        const auto sample = SampleAt(position);
        float temperature = warmth;
        if (!m_schedule && !HasRegionalBackend()) {
            int lx = 0, lz = 0;
            bool inside = false;
            LocalCell(position, lx, lz, inside);
            if (inside)
                temperature = .5f + .5f * m_scratch_temperature[m_precip.index(lx, lz)];
        }
        const float speed =
            DeterministicMath::Sqrt(sample.wind.x * sample.wind.x + sample.wind.y * sample.wind.y);
        return SurfaceClimate{
            .rain = sample.category == WeatherCategory::Snow ? 0.0f : sample.precip_intensity,
            .temperature = temperature,
            .wind = speed / 13.0f,
            .sun = daylight * (sample.category == WeatherCategory::Clear ? 1.0f : .25f)};
    });
}

WeatherCategory WeatherSystem::CategoryAt(const Vec3& world_pos) const {
    if (m_schedule)
        return m_scheduledSample.category;
    if (HasRegionalBackend())
        return SampleRegional(world_pos).category;
    int lx = 0;
    int lz = 0;
    bool in_region = false;
    LocalCell(world_pos, lx, lz, in_region);
    if (!in_region) {
        return WeatherCategory::Clear; // out-of-region clamps to the control-phase default
    }
    return static_cast<WeatherCategory>(m_category.at(lx, lz));
}

float WeatherSystem::PrecipitationAt(const Vec3& world_pos) const {
    if (m_schedule)
        return m_scheduledSample.precip_intensity;
    if (HasRegionalBackend())
        return (std::min)(1.0f,
                          SampleRegional(world_pos).precip_intensity + StormPrecipAt(world_pos));
    int lx = 0;
    int lz = 0;
    bool in_region = false;
    LocalCell(world_pos, lx, lz, in_region);
    float base = 0.0f;
    if (in_region) {
        base = m_precip.at(lx, lz);
    }
    const float total = base + StormPrecipAt(world_pos);
    return total > 1.0f ? 1.0f : total;
}

WeatherSystem::Rain WeatherSystem::RainAt(const Vec3& world_pos) const {
    WeatherSample base = m_scheduledSample;
    if (!m_schedule && HasRegionalBackend()) {
        base = SampleRegional(world_pos);
    } else if (!m_schedule) {
        base = {};
        int lx = 0;
        int lz = 0;
        bool in_region = false;
        LocalCell(world_pos, lx, lz, in_region);
        if (in_region) {
            base.category = static_cast<WeatherCategory>(m_category.at(lx, lz));
            base.precip_intensity = m_precip.at(lx, lz);
        }
    }
    if (base.category == WeatherCategory::Snow)
        return {};
    const float sustained = (std::min)(1.0f, base.precip_intensity);
    const float storms = m_schedule ? 0.0f : StormPrecipAt(world_pos);
    return {sustained, (std::min)(1.0f, sustained + storms)};
}

WeatherSample WeatherSystem::SampleAt(const Vec3& world_pos) const {
    if (m_schedule) {
        auto sample = m_scheduledSample;
        sample.wind = HasRegionalBackend() ? SampleRegional(world_pos).wind : m_anchor_wind;
        return sample;
    }
    if (HasRegionalBackend()) {
        auto sample = SampleRegional(world_pos);
        sample.precip_intensity =
            (std::min)(1.0f, sample.precip_intensity + StormPrecipAt(world_pos));
        sample.storm_intensity = StormIntensityAt(world_pos);
        return sample;
    }
    WeatherSample sample;
    sample.category = CategoryAt(world_pos);
    sample.precip_intensity = PrecipitationAt(world_pos);
    sample.storm_intensity = StormIntensityAt(world_pos);
    sample.wind = m_anchor_wind;
    return sample;
}

std::string WeatherSystem::ComputeWeatherSubHash() const {
    if (m_schedule) {
        std::uint64_t hash = 14695981039346656037ull;
        for (const auto c : m_scheduleBytes)
            MixU8(hash, static_cast<std::uint8_t>(c));
        MixU64(hash, m_last_tick);
        MixU64(hash, static_cast<std::uint32_t>(m_weather_seed));
        MixU64(hash, static_cast<std::uint32_t>(m_lightning_seed));
        MixFloat(hash, m_scheduleAnchor.x);
        MixFloat(hash, m_scheduleAnchor.z);
        const std::string regional = m_sessionBinding.session
                                         ? m_sessionBinding.session->ComputeRegionalWeatherSubHash()
                                     : m_regional_hash ? m_regional_hash()
                                                       : std::string();
        for (const auto c : regional)
            MixU8(hash, static_cast<std::uint8_t>(c));
        constexpr std::string_view hex = "0123456789abcdef";
        std::string result(16, '0');
        for (unsigned i = 0; i < 16; ++i)
            result[i] = hex[(hash >> ((15 - i) * 4)) & 15];
        return result;
    }
    if (m_sessionBinding.session) {
        return m_sessionBinding.session->ComputeRegionalWeatherSubHash();
    }
    if (m_regional_hash)
        return m_regional_hash();
    // fnv1a-64 over: seed, tick, grid geometry, origin, the per-cell category +
    // precip in the FieldGrid canonical order, then the bounded storm-cell set
    // (count + each cell's pos/velocity/intensity/spawn/lifetime/salt), then the
    // lightning STRIKE schedule ( : lightning seed + count + each strike's
    // tick/x/z/magnitude/salt). The strike block REPLACES the reserved single-0
    // slot  left -- this is world_hash hash revision. Bit-exact float hashing so a
    // one-ULP drift fails the gate loudly.
    std::uint64_t hash = 14695981039346656037ull; // fnv offset basis
    MixU64(hash, static_cast<std::uint64_t>(static_cast<std::uint32_t>(m_weather_seed)));
    MixU64(hash, m_last_tick);
    MixU64(hash, static_cast<std::uint64_t>(static_cast<std::uint32_t>(m_precip.extent_cells())));
    MixFloat(hash, m_precip.cell_size_m());
    MixU64(hash, static_cast<std::uint64_t>(m_precip.origin_cell_x()));
    MixU64(hash, static_cast<std::uint64_t>(m_precip.origin_cell_z()));

    const int extent = m_precip.extent_cells();
    for (int lz = 0; lz < extent; ++lz) {
        for (int lx = 0; lx < extent; ++lx) {
            MixU8(hash, m_category.at(lx, lz));
            MixFloat(hash, m_precip.at(lx, lz));
        }
    }

    // Storm-cell set (bounded; canonical spawn order).
    MixU64(hash, static_cast<std::uint64_t>(m_storm_cells.size()));
    for (const StormCell& cell : m_storm_cells) {
        MixFloat(hash, cell.center_world.x);
        MixFloat(hash, cell.center_world.y);
        MixFloat(hash, cell.velocity.x);
        MixFloat(hash, cell.velocity.y);
        MixFloat(hash, cell.intensity);
        MixU64(hash, cell.spawn_tick);
        MixU64(hash, static_cast<std::uint64_t>(cell.lifetime_ticks));
        MixU64(hash, static_cast<std::uint64_t>(cell.seed_salt));
    }

    // Lightning strike schedule ( , world_hash hash revision). This REPLACES
    // the reserved single-0 slot  left here. The strikes are sim-authoritative
    // WORLD EVENTS scheduled from the seed+13 stream; folding them in deliberately
    // changes the `weather` sub-hash (and thus the composite world_hash). Canonical
    // order (strike_tick asc, storm_salt, x, z) is enforced in StepStrikes. Bit-exact
    // float hashing so a one-ULP drift fails the gate loudly.
    MixU64(hash, static_cast<std::uint64_t>(static_cast<std::uint32_t>(m_lightning_seed)));
    MixU64(hash, static_cast<std::uint64_t>(m_strikes.size()));
    for (const StrikeEvent& s : m_strikes) {
        MixU64(hash, s.strike_tick);
        MixFloat(hash, s.world_x);
        MixFloat(hash, s.world_z);
        MixFloat(hash, s.magnitude);
        MixU64(hash, static_cast<std::uint64_t>(s.storm_salt));
    }

    std::ostringstream stream;
    stream << std::hex << std::setw(16) << std::setfill('0') << hash;
    return stream.str();
}

WeatherSystem& WeatherSystem::operator=(WeatherSystem&& other) {
    if (this == &other) {
        return *this;
    }
    if (other.m_sessionBinding.session) {
        // Materialize before replacing the destination: allocation failure leaves it intact.
        WeatherSystem detached(std::move(other));
        return *this = std::move(detached);
    }
    m_schedule = std::move(other.m_schedule);
    m_scheduleBytes = std::move(other.m_scheduleBytes);
    m_scheduledSample = other.m_scheduledSample;
    m_scheduledStrikes = std::move(other.m_scheduledStrikes);
    m_scheduledPresentations = std::move(other.m_scheduledPresentations);
    m_scheduledDeliveredThrough = other.m_scheduledDeliveredThrough;
    m_hasUpdatedOrRestored = other.m_hasUpdatedOrRestored;
    m_scheduleAnchor = other.m_scheduleAnchor;
    m_sessionBinding = other.m_sessionBinding;
    m_regional_sample = std::move(other.m_regional_sample);
    m_regional_hash = std::move(other.m_regional_hash);
    m_regionalStorms = std::move(other.m_regionalStorms);
    m_regionalStrikes = std::move(other.m_regionalStrikes);
    m_regionalStormIndex = std::move(other.m_regionalStormIndex);
    m_regionalStormCache = std::move(other.m_regionalStormCache);
    m_regionalStrikeCache = std::move(other.m_regionalStrikeCache);
    m_precip = std::move(other.m_precip);
    m_category = std::move(other.m_category);
    m_storm_cells = std::move(other.m_storm_cells);
    m_strikes = std::move(other.m_strikes);
    m_pressure_noise = std::move(other.m_pressure_noise);
    m_temperature_noise = std::move(other.m_temperature_noise);
    m_humidity_noise = std::move(other.m_humidity_noise);
    m_scratch_px = std::move(other.m_scratch_px);
    m_scratch_pz = std::move(other.m_scratch_pz);
    m_scratch_pressure = std::move(other.m_scratch_pressure);
    m_scratch_temperature = std::move(other.m_scratch_temperature);
    m_scratch_humidity = std::move(other.m_scratch_humidity);
    m_regionalWeatherKeyed = other.m_regionalWeatherKeyed;
    m_regionalProjectionWork = other.m_regionalProjectionWork;
    m_regionalStormNodeChanges = other.m_regionalStormNodeChanges;
    m_regionalStrikesDeliveredThrough = other.m_regionalStrikesDeliveredThrough;
    m_hiddenRegionalStrikes = other.m_hiddenRegionalStrikes;
    m_regionalStormCacheValid = other.m_regionalStormCacheValid;
    m_regionalStrikeCacheValid = other.m_regionalStrikeCacheValid;
    m_weather_seed = other.m_weather_seed;
    m_lightning_seed = other.m_lightning_seed;
    m_grid_extent = other.m_grid_extent;
    m_grid_cell_size = other.m_grid_cell_size;
    m_anchor_wind = other.m_anchor_wind;
    m_anchor_category = other.m_anchor_category;
    m_last_tick = other.m_last_tick;
    m_surface = other.m_surface;
    m_fieldAnchor = other.m_fieldAnchor;
    m_constructorState = other.m_constructorState;
    return *this;
}

WeatherSystem& WeatherSystem::operator=(const WeatherSystem& other) {
    if (this == &other) {
        return *this;
    }
    return *this = WeatherSystem(other);
}

void WeatherSystem::BindRegionalSession(const RegionalFieldSource& session) {
    SelectRegionalBackend(true);
    m_regional_sample = {};
    m_regional_hash = {};
    m_sessionBinding.session = &session;
}

WeatherSample WeatherSystem::SampleRegional(const Vec3& position) const {
    if (m_sessionBinding.session) {
        return m_sessionBinding.session->SampleRegionalWeather(position);
    }
    return m_regional_sample(position);
}

} // namespace Luminumbra::Systems
