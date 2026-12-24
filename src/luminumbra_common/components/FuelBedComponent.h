#pragma once

// sim.fire: the state of a tended fuel bed (a hearth with separate logs).
//
// Integers only, so the bed can be saved, hashed and compared exactly. The rules
// live in systems/FuelBedSystem.h. An entity with this component and WITHOUT
// CombustibleComponent is invisible to RunFireSpreadOnTick: it cannot light
// plants or props, and they cannot light it.

#include <array>
#include <cstddef>
#include <cstdint>

namespace Luminumbra::Components {

inline constexpr std::size_t kFuelBedSlots = 4;

// Moisture in millionths: 0 is dry, this is soaked. Finer than the milli-units of
// CombustibleComponent because drying takes many thousands of ticks.
inline constexpr std::uint32_t kSoakedMoisture = 1'000'000;

// A piece of wood, in a bed or out of it. One fuel unit is a thousandth of what a
// calm, dry fire burns in one tick.
struct FuelLog {
    std::uint32_t fuel = 0;
    std::uint32_t moisture = 0;

    bool operator==(const FuelLog&) const = default;
};

enum class FuelLogFire : std::uint8_t {
    Unlit = 0,     // catches as soon as it is dry enough and the bed has fire
    Burning = 1,   // alight
    Smothered = 2, // put out by hand: the embers left behind do not relight it
    Count
};

struct FuelBedSlot {
    FuelLog log; // zero fuel means the slot is empty
    FuelLogFire fire = FuelLogFire::Unlit;

    bool operator==(const FuelBedSlot&) const = default;
};

struct FuelBedComponent {
    std::array<FuelBedSlot, kFuelBedSlots> slots{};
    std::uint32_t embers = 0;      // thousandths of a dry cooling tick; zero while burning
    bool ash = false;              // has burned before: tells burnt out from cold
    std::uint64_t transitions = 0; // number of state changes so far

    bool operator==(const FuelBedComponent&) const = default;
};

// Derived from the fields above, never stored.
enum class FuelBedState : std::uint8_t {
    Cold = 0,     // no wood, never lit
    Laid = 1,     // at least one log is dry enough to light
    Burning = 2,  // at least one log is alight
    Embers = 3,   // no flame; lights new dry wood by itself
    Wet = 4,      // wood, but all of it too wet to light
    BurntOut = 5, // no wood, ash from an earlier fire
    Count
};

} // namespace Luminumbra::Components
