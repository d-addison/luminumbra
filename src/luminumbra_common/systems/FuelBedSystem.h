#pragma once

// sim.fire: rules for a tended fuel bed, the companion of FireSpreadSystem.h.
//
// RunFireSpreadOnTick answers "does fire reach this thing". Each thing there burns
// once, ends inert and heats its neighbours. A hearth is the opposite: several logs
// come and go, embers light new wood, and nothing around it may catch. It therefore
// has its own component and never enters the spread pass.
//
// DETERMINISM: integer arithmetic only, no RNG and no clock. Between two events
// (a log burns up, dries, soaks through, or the embers die) every quantity changes
// at a constant rate, so Advance jumps from event to event. Advancing N ticks at
// once is bit-identical to N single ticks under the same environment, and its cost
// depends on the number of events, not on N.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

#include <glm/glm.hpp>

#include "../components/FuelBedComponent.h"
#include "../core/DeterministicMath.h"

namespace luminumbra::sim {

// Every tuning number of the fuel bed. Times assume the 30 Hz tick.
struct FuelBedTuning {
    // --- fuel ---
    std::uint32_t log_fuel = 10'800'000;    // a full log: 6 min at the calm rate
    std::uint32_t burn_per_tick = 1'000;    // for the whole bed, whatever the log count
    std::uint32_t wind_burn_per_tick = 500; // added at wind_full_cm_s and above
    std::uint32_t wind_full_cm_s = 1'500;   // 15 m/s
    std::uint32_t rain_burn_per_tick = 200; // added at full rain, in proportion below
    // --- moisture (millionths) ---
    std::uint32_t wet_moisture = 200'000;  // above this a log does not light
    std::uint32_t soak_per_tick = 392;     // dry to soaked in 85 s
    std::uint32_t fire_dry_per_tick = 139; // soaked to dry in 4 min in a burning bed
    std::uint32_t air_dry_per_tick = 14;   // soaked to dry in 40 min of dry weather
    std::uint32_t heavy_rain_milli = 500;  // rain on the bed that puts a fire out
    // --- embers ---
    std::uint32_t ember_ticks = 9'000;           // 5 min after burning down
    std::uint32_t smothered_ember_ticks = 1'800; // 1 min after being put out by hand
    std::uint32_t rain_ember_cooling = 6;        // extra cooling at full rain, times dry cooling
    std::uint32_t ember_heat_milli = 300;        // heat of fresh embers
    // --- heat by number of burning logs, when dry ---
    std::array<std::uint32_t, ::Luminumbra::Components::kFuelBedSlots> flame_heat_milli{
        400, 700, 900, 1'000};
};

// Weather at the bed, sampled by the host and held for the whole Advance call.
struct FuelBedEnvironment {
    std::uint32_t rain_milli = 0;     // 0..1000 rain intensity
    std::uint32_t sky_open_milli = 0; // 0..1000 share of the sky open above the bed
    std::uint32_t wind_cm_s = 0;      // speed only; direction is presentation
};

// Fixed-point weather from the simulation's float samples. NaN counts as none.
inline FuelBedEnvironment
QuantizeFuelBedEnvironment(float rain, float sky_open, const glm::vec2& wind_xz) {
    const auto quantize = [](float value, float scale, float limit) {
        if (!(value > 0.0f))
            return std::uint32_t{0};
        return static_cast<std::uint32_t>((std::min)(limit, value) * scale + 0.5f);
    };
    const float speed =
        ::Luminumbra::DeterministicMath::Sqrt(wind_xz.x * wind_xz.x + wind_xz.y * wind_xz.y);
    return {quantize(rain, 1000.0f, 1.0f),
            quantize(sky_open, 1000.0f, 1.0f),
            quantize(speed, 100.0f, 1000.0f)};
}

enum class FuelBedRefusal : std::uint8_t {
    None = 0,
    InvalidLog,     // add: no fuel left, more than a full log, or impossible moisture
    BedFull,        // add: every slot is taken
    EmptySlot,      // take: nothing in that slot, or no such slot
    LogBurning,     // take: the log is alight
    NoWood,         // light: nothing to burn
    WoodWet,        // light: every log is too wet
    AlreadyBurning, // light
    NotBurning,     // extinguish: there are no flames
    Count
};

struct FuelBedResult {
    FuelBedRefusal refusal = FuelBedRefusal::None;
    std::size_t slot = 0;                    // add: the slot used
    ::Luminumbra::Components::FuelLog log{}; // take: the wood handed back

    [[nodiscard]] bool ok() const {
        return refusal == FuelBedRefusal::None;
    }
};

struct FuelBedReadings {
    ::Luminumbra::Components::FuelBedState state{};
    std::uint32_t heat_milli = 0;   // flames or embers, 0..1000
    std::uint32_t ember_milli = 0;  // 1000 is freshly burnt down; 0 while burning
    std::uint32_t burning_logs = 0; // 0..4
};

struct FuelBedChange {
    std::uint64_t tick = 0;    // ticks into the Advance call, from 1
    std::uint64_t ordinal = 0; // FuelBedComponent::transitions after the change
    ::Luminumbra::Components::FuelBedState before{};
    ::Luminumbra::Components::FuelBedState after{};

    bool operator==(const FuelBedChange&) const = default;
};

struct FuelBedAdvance {
    std::uint64_t fuel_burnt = 0;
    std::vector<FuelBedChange> changes;
    std::uint32_t segments = 0; // observational work counter; never saved or hashed
};

class FuelBedRules {
public:
    using Bed = ::Luminumbra::Components::FuelBedComponent;
    using Slot = ::Luminumbra::Components::FuelBedSlot;
    using Log = ::Luminumbra::Components::FuelLog;
    using LogFire = ::Luminumbra::Components::FuelLogFire;
    using State = ::Luminumbra::Components::FuelBedState;
    static constexpr std::uint32_t kSoaked = ::Luminumbra::Components::kSoakedMoisture;

    explicit FuelBedRules(const FuelBedTuning& tuning = {})
        : m_tuning(tuning) {
        constexpr std::uint32_t kMaxRate = 1'000'000;
        constexpr std::uint32_t kMaxEmberTicks = 4'000'000; // keeps embers inside 32 bits
        const auto rate = [](std::uint32_t value) {
            return value > 0 && value <= kMaxRate;
        };
        bool valid = tuning.log_fuel > 0 && rate(tuning.burn_per_tick) &&
                     tuning.wind_burn_per_tick <= kMaxRate && tuning.wind_full_cm_s > 0 &&
                     tuning.rain_burn_per_tick <= kMaxRate && tuning.wet_moisture < kSoaked &&
                     rate(tuning.soak_per_tick) && rate(tuning.fire_dry_per_tick) &&
                     rate(tuning.air_dry_per_tick) && tuning.heavy_rain_milli > 0 &&
                     tuning.heavy_rain_milli <= 1000 && tuning.ember_ticks > 0 &&
                     tuning.ember_ticks <= kMaxEmberTicks && tuning.smothered_ember_ticks > 0 &&
                     tuning.smothered_ember_ticks <= tuning.ember_ticks &&
                     tuning.rain_ember_cooling <= 1000 && tuning.ember_heat_milli <= 1000;
        for (const auto heat : tuning.flame_heat_milli)
            valid = valid && heat > 0 && heat <= 1000;
        if (!valid)
            throw std::invalid_argument("Invalid fuel bed tuning");
    }

    [[nodiscard]] const FuelBedTuning& Tuning() const {
        return m_tuning;
    }
    [[nodiscard]] Log DryLog() const {
        return {m_tuning.log_fuel, 0};
    }

    // True for every state these rules can produce. Check a decoded bed with it.
    [[nodiscard]] bool Valid(const Bed& bed) const {
        const bool burning = BurningLogs(bed) != 0;
        if (bed.embers > EmberUnits(m_tuning.ember_ticks) || (burning && bed.embers != 0) ||
            ((burning || bed.embers != 0) && !bed.ash))
            return false;
        for (const Slot& slot : bed.slots) {
            if (slot.log.fuel == 0) {
                if (slot != Slot{})
                    return false;
                continue;
            }
            if (!ValidLog(slot.log))
                return false;
            switch (slot.fire) {
                case LogFire::Unlit: // dry wood beside a fire would already have caught
                    if (Dry(slot.log) && (burning || bed.embers != 0))
                        return false;
                    break;
                case LogFire::Burning:
                    if (slot.log.moisture == kSoaked)
                        return false;
                    break;
                case LogFire::Smothered:
                    if (bed.embers == 0)
                        return false;
                    break;
                default:
                    return false;
            }
        }
        return true;
    }

    [[nodiscard]] State StateOf(const Bed& bed) const {
        if (BurningLogs(bed) != 0)
            return State::Burning;
        if (bed.embers != 0)
            return State::Embers;
        bool wood = false;
        for (const Slot& slot : bed.slots) {
            if (slot.log.fuel == 0)
                continue;
            if (Dry(slot.log))
                return State::Laid;
            wood = true;
        }
        return wood ? State::Wet : bed.ash ? State::BurntOut : State::Cold;
    }

    [[nodiscard]] FuelBedReadings Read(const Bed& bed) const {
        FuelBedReadings result;
        result.state = StateOf(bed);
        result.burning_logs = BurningLogs(bed);
        if (result.burning_logs != 0) {
            // Damp logs burn lower: scale by the mean dryness of the burning ones.
            std::uint64_t dryness = 0;
            for (const Slot& slot : bed.slots)
                if (slot.fire == LogFire::Burning)
                    dryness += kSoaked - slot.log.moisture;
            const std::uint64_t full = m_tuning.flame_heat_milli[result.burning_logs - 1];
            result.heat_milli = static_cast<std::uint32_t>((std::max)(
                std::uint64_t{1}, full * dryness / (std::uint64_t{result.burning_logs} * kSoaked)));
        } else if (bed.embers != 0) {
            const std::uint64_t fresh = EmberUnits(m_tuning.ember_ticks);
            result.ember_milli =
                static_cast<std::uint32_t>((std::uint64_t{bed.embers} * 1000 + fresh - 1) / fresh);
            result.heat_milli = result.ember_milli * m_tuning.ember_heat_milli / 1000;
        }
        return result;
    }

    // --- Actions. Instant, between ticks. A refusal leaves the bed untouched. ---

    // Wet wood is accepted. Dry wood on a fire or on embers catches at once.
    FuelBedResult AddLog(Bed& bed, const Log& log) const {
        Require(bed);
        if (!ValidLog(log))
            return {FuelBedRefusal::InvalidLog};
        for (std::size_t i = 0; i < bed.slots.size(); ++i) {
            if (bed.slots[i].log.fuel != 0)
                continue;
            const State before = StateOf(bed);
            bed.slots[i] = {log, LogFire::Unlit};
            Catch(bed);
            CountChange(bed, before);
            return {FuelBedRefusal::None, i};
        }
        return {FuelBedRefusal::BedFull};
    }

    FuelBedResult TakeLog(Bed& bed, std::size_t slot) const {
        Require(bed);
        if (slot >= bed.slots.size() || bed.slots[slot].log.fuel == 0)
            return {FuelBedRefusal::EmptySlot};
        if (bed.slots[slot].fire == LogFire::Burning)
            return {FuelBedRefusal::LogBurning};
        const State before = StateOf(bed);
        const Log log = bed.slots[slot].log;
        bed.slots[slot] = {};
        CountChange(bed, before);
        return {FuelBedRefusal::None, slot, log};
    }

    FuelBedResult Light(Bed& bed) const {
        Require(bed);
        const State before = StateOf(bed);
        if (before == State::Burning)
            return {FuelBedRefusal::AlreadyBurning};
        bool wood = false;
        bool dry = false;
        for (const Slot& slot : bed.slots) {
            wood = wood || slot.log.fuel != 0;
            dry = dry || (slot.log.fuel != 0 && Dry(slot.log));
        }
        if (!dry)
            return {wood ? FuelBedRefusal::WoodWet : FuelBedRefusal::NoWood};
        Ignite(bed);
        CountChange(bed, before);
        return {};
    }

    // Keeps all remaining wood. The short-lived embers light only wood added later.
    FuelBedResult Extinguish(Bed& bed) const {
        Require(bed);
        if (BurningLogs(bed) == 0)
            return {FuelBedRefusal::NotBurning};
        const State before = StateOf(bed);
        for (Slot& slot : bed.slots)
            if (slot.log.fuel != 0)
                slot.fire = LogFire::Smothered;
        bed.embers = EmberUnits(m_tuning.smothered_ember_ticks);
        CountChange(bed, before);
        return {};
    }

    // --- Time ---

    FuelBedAdvance
    Advance(Bed& bed, const FuelBedEnvironment& environment, std::uint64_t ticks) const {
        Require(bed);
        if (environment.rain_milli > 1000 || environment.sky_open_milli > 1000)
            throw std::invalid_argument("Invalid fuel bed environment");
        const std::uint32_t rain = environment.rain_milli * environment.sky_open_milli / 1000;
        FuelBedAdvance report;
        std::uint64_t done = 0;
        while (done < ticks) {
            const std::uint64_t step =
                (std::min)(ticks - done, TicksToEvent(bed, environment, rain));
            const State before = StateOf(bed);
            report.fuel_burnt += Step(bed, environment, rain, step);
            done += step;
            ++report.segments;
            const State after = StateOf(bed);
            if (CountChange(bed, before))
                report.changes.push_back({done, bed.transitions, before, after});
        }
        return report;
    }

    // Moisture of a log after `ticks`, for wood in a bed, on the ground or carried.
    // `rain` is what reaches it, 0..1000.
    [[nodiscard]] std::uint32_t AdvanceMoisture(std::uint32_t moisture,
                                                std::uint32_t rain,
                                                bool beside_fire,
                                                std::uint64_t ticks) const {
        if (moisture > kSoaked || rain > 1000)
            throw std::invalid_argument("Invalid wood moisture input");
        const Drift drift = DriftOf(rain, beside_fire);
        if (moisture < drift.target)
            return drift.target - Spend(drift.target - moisture, drift.up, ticks);
        return drift.target + Spend(moisture - drift.target, drift.down, ticks);
    }

private:
    static constexpr std::uint64_t kNever = (std::numeric_limits<std::uint64_t>::max)();

    // Moisture moves in a straight line to `target` and stays there.
    struct Drift {
        std::uint32_t target;
        std::uint32_t up;
        std::uint32_t down;
    };

    static std::uint64_t CeilDivide(std::uint64_t amount, std::uint64_t rate) {
        return amount / rate + (amount % rate != 0 ? 1 : 0);
    }
    // `amount` after losing `rate` per tick, stopping at zero, without overflow.
    static std::uint32_t Spend(std::uint32_t amount, std::uint32_t rate, std::uint64_t ticks) {
        return ticks >= CeilDivide(amount, rate)
                   ? 0u
                   : static_cast<std::uint32_t>(amount - rate * ticks);
    }
    static std::uint32_t EmberUnits(std::uint32_t ticks) {
        return ticks * 1000u;
    }

    bool ValidLog(const Log& log) const {
        return log.fuel > 0 && log.fuel <= m_tuning.log_fuel && log.moisture <= kSoaked;
    }
    bool Dry(const Log& log) const {
        return log.moisture <= m_tuning.wet_moisture;
    }
    void Require(const Bed& bed) const {
        if (!Valid(bed))
            throw std::invalid_argument("Invalid fuel bed state");
    }
    static std::uint32_t BurningLogs(const Bed& bed) {
        std::uint32_t count = 0;
        for (const Slot& slot : bed.slots)
            count += slot.fire == LogFire::Burning ? 1u : 0u;
        return count;
    }
    // One log feeds the fire at a time: the one with least fuel, then the lowest slot.
    static Slot* Feeding(Bed& bed) {
        Slot* feeding = nullptr;
        for (Slot& slot : bed.slots)
            if (slot.fire == LogFire::Burning && (!feeding || slot.log.fuel < feeding->log.fuel))
                feeding = &slot;
        return feeding;
    }

    bool CountChange(Bed& bed, State before) const {
        if (StateOf(bed) == before)
            return false;
        ++bed.transitions;
        return true;
    }

    // Set every dry log alight.
    void Ignite(Bed& bed) const {
        for (Slot& slot : bed.slots)
            if (slot.log.fuel != 0 && Dry(slot.log))
                slot.fire = LogFire::Burning;
        for (Slot& slot : bed.slots)
            if (slot.fire == LogFire::Smothered) // wet: free to catch once it dries
                slot.fire = LogFire::Unlit;
        bed.embers = 0;
        bed.ash = true;
    }

    // Spread fire inside the bed. Embers need one dry log that was not smothered.
    void Catch(Bed& bed) const {
        bool fire = BurningLogs(bed) != 0;
        if (bed.embers != 0)
            for (const Slot& slot : bed.slots)
                fire = fire || (slot.log.fuel != 0 && slot.fire == LogFire::Unlit && Dry(slot.log));
        if (fire)
            Ignite(bed);
    }

    std::uint32_t BurnRate(const FuelBedEnvironment& environment, std::uint32_t rain) const {
        const std::uint64_t wind = (std::min)(environment.wind_cm_s, m_tuning.wind_full_cm_s);
        return m_tuning.burn_per_tick +
               static_cast<std::uint32_t>(m_tuning.wind_burn_per_tick * wind /
                                          m_tuning.wind_full_cm_s) +
               m_tuning.rain_burn_per_tick * rain / 1000;
    }
    std::uint32_t EmberCooling(std::uint32_t rain) const {
        return 1000 + m_tuning.rain_ember_cooling * rain;
    }

    Drift DriftOf(std::uint32_t rain, bool beside_fire) const {
        if (!beside_fire) {
            if (rain == 0)
                return {0, 1, m_tuning.air_dry_per_tick};
            const std::uint64_t soak = std::uint64_t{m_tuning.soak_per_tick} * rain / 1000;
            return {kSoaked, static_cast<std::uint32_t>((std::max)(std::uint64_t{1}, soak)), 1};
        }
        // A fire holds its own against lighter rain: its wood stays damp but lit.
        const std::uint64_t target =
            rain >= m_tuning.heavy_rain_milli
                ? kSoaked
                : std::uint64_t{m_tuning.wet_moisture} * rain / m_tuning.heavy_rain_milli;
        return {
            static_cast<std::uint32_t>(target), m_tuning.soak_per_tick, m_tuning.fire_dry_per_tick};
    }

    // Ticks until something other than a steady change can happen; at least 1.
    std::uint64_t
    TicksToEvent(Bed& bed, const FuelBedEnvironment& environment, std::uint32_t rain) const {
        std::uint64_t next = kNever;
        if (const Slot* feeding = Feeding(bed))
            next = CeilDivide(feeding->log.fuel, BurnRate(environment, rain));
        if (bed.embers != 0)
            next = CeilDivide(bed.embers, EmberCooling(rain));
        const bool fire = next != kNever;
        const Drift drift = DriftOf(rain, fire);
        const std::uint32_t wet = m_tuning.wet_moisture;
        for (const Slot& slot : bed.slots) {
            if (slot.log.fuel == 0)
                continue;
            const std::uint32_t moisture = slot.log.moisture;
            if (slot.fire == LogFire::Burning) {
                if (drift.target == kSoaked)
                    next = (std::min)(next, CeilDivide(kSoaked - moisture, drift.up));
            } else if (moisture > wet && drift.target <= wet) {
                next = (std::min)(next, CeilDivide(moisture - wet, drift.down));
            } else if (moisture <= wet && drift.target > wet) {
                next = (std::min)(next, std::uint64_t{(wet - moisture) / drift.up} + 1);
            }
        }
        return next;
    }

    // Advance by `ticks`, which must not pass the next event. Returns the fuel burnt.
    std::uint32_t Step(Bed& bed,
                       const FuelBedEnvironment& environment,
                       std::uint32_t rain,
                       std::uint64_t ticks) const {
        const bool burning = BurningLogs(bed) != 0;
        const bool fire = burning || bed.embers != 0;
        std::uint32_t burnt = 0;
        if (Slot* feeding = Feeding(bed)) {
            const std::uint32_t left = Spend(feeding->log.fuel, BurnRate(environment, rain), ticks);
            burnt = feeding->log.fuel - left;
            feeding->log.fuel = left;
            if (left == 0)
                *feeding = {};
        }
        bed.embers = Spend(bed.embers, EmberCooling(rain), ticks);

        bool rained_out = false;
        for (Slot& slot : bed.slots) {
            if (slot.log.fuel == 0)
                continue;
            slot.log.moisture = AdvanceMoisture(slot.log.moisture, rain, fire, ticks);
            if (slot.fire == LogFire::Burning && slot.log.moisture == kSoaked) {
                slot.fire = LogFire::Unlit;
                rained_out = true;
            }
        }
        if (burning && BurningLogs(bed) == 0 && !rained_out)
            bed.embers = EmberUnits(m_tuning.ember_ticks);
        if (bed.embers == 0)
            for (Slot& slot : bed.slots)
                if (slot.fire == LogFire::Smothered)
                    slot.fire = LogFire::Unlit;
        Catch(bed);
        return burnt;
    }

    FuelBedTuning m_tuning;
};

} // namespace luminumbra::sim
