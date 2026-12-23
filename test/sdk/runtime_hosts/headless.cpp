#include "Host.h"

#include <luminumbra/core/Behavior.h>
#include <luminumbra/core/CommandRegistry.h>
#include <luminumbra/core/FieldService.h>
#include <luminumbra/core/OrderedEventBus.h>
#include <luminumbra/modules/AuthorityContributor.h>
#include <luminumbra/modules/ConfigRegistry.h>

#include <string>
#include <string_view>

namespace {
namespace Commands = Luminumbra::Commands;

namespace core = luminumbra::core;

class MachineSnapshot final : public Luminumbra::IAuthorityStateContributor {
public:
    std::string_view contributor_id() const noexcept override {
        return "machine";
    }
    std::string_view canonical_state() const noexcept override {
        return "A";
    }
};

bool RegisterMachine() {
    Luminumbra::ConfigRegistry config;
    const MachineSnapshot snapshot;
    Luminumbra::AuthorityContributorRegistry<> contributors;
    return config.RegisterKey(
               {3, "machine", Luminumbra::ConfigRegistry::Residency::Hashed, true}) &&
           config.RegisterParam({2, 3, "charge", 1.0f}) &&
           config.SerializeCanonical() == "config:v1:machine:en=1;charge=1;" &&
           contributors.Register(snapshot) && !contributors.Register(snapshot) &&
           snapshot.ComputeHash() == "af63fc4c860222ec" &&
           contributors.SerializeCanonicalState().ends_with("A");
}

struct Machine {
    float charge = 1;
    std::uint32_t age = 0;
    std::uint32_t service_interval = 4;
};

bool RunMachine() {
    constexpr core::Resource battery(&Machine::charge, 0.0f, 10.0f);
    constexpr core::Lifetime service(&Machine::age, &Machine::service_interval);
    constexpr std::uint32_t heat = 23;
    core::FieldService fields;
    if (!fields.channels().empty() || fields.step() != 0 ||
        !fields.register_channel(heat, 3, 1, {.diffusion_shift = 2}))
        return false;

    core::SimulationClock clock;
    core::OrderedEventBus events;
    const auto first = events.schedule_after(clock, 2, "charge", "A");
    const auto canceled = events.schedule_at(2, "charge", "B");
    const auto last = events.schedule_at(2, "charge", "C");
    if (first != 0 || last != 2 || !events.cancel(canceled) || events.cancel(canceled))
        return false;
    const auto saved = events.snapshot();
    events.clear();
    Machine machine;
    Commands::Registry commands;
    Commands::Definition adjust;
    adjust.name = "machine.adjust";
    adjust.arguments = {{"delta", Commands::ArgumentType::Float, false, {}, -10, 10}};
    adjust.authority = Commands::Authority::Authoritative;
    adjust.state = &machine;
    adjust.execute = [](void* state, const Commands::Invocation& invocation) {
        constexpr core::Resource charge(&Machine::charge, 0.0f, 10.0f);
        charge.adjust(*static_cast<Machine*>(state), std::get<float>(invocation.arguments.front()));
        return Commands::Result{};
    };
    if (!commands.Register(adjust) || !commands.SealForTicks(clock.tick_count()))
        return false;
    std::string order;
    events.subscribe_when(
        [&](const auto& event) { return event.topic == "charge" && machine.charge < 10; },
        [&](const auto& event) {
            order += event.payload;
            battery.adjust(machine, 6);
            fields.channel(heat).adjust(1, 0, 8);
        });
    events.restore(saved);
    for (std::uint32_t tick = 1; tick <= 4; ++tick) {
        if (tick == 2) {
            const auto queued = commands.Submit(
                "machine.adjust -1",
                {Commands::EntryPoint::Headless, Commands::Authority::Authoritative});
            if (queued.status != Commands::Status::Queued || queued.tick != tick ||
                machine.charge != 1)
                return false;
        }
        if (clock.advance(clock.fixed_dt()) != 1)
            return false;
        const auto batch = commands.ApplyTick(clock.tick_count());
        if (!batch.accepted || batch.entries.size() != (tick == 2 ? 1u : 0u))
            return false;
        if (tick == 2 &&
            (batch.entries.front().result.status != Commands::Status::Ok || machine.charge != 0))
            return false;
        events.drain_without_capture(clock.tick_count());
        core::UtilityChoice choice;
        if (!choice.register_action(2, machine.charge) || !choice.register_action(1, 1) ||
            choice.selected() != (tick == 1 ? 1 : 2) ||
            service.advance(machine, 1) != (tick == 4) || fields.step() != 6)
            return false;
        if (tick == 2 && fields.channel(heat).sample(1, 0) != 8)
            return false;
    }
    return order == "AC" && events.next_sequence() == 3 && machine.charge == 10 &&
           events.pending_count() == 0;
}

struct Console {
    Commands::Registry commands;
    std::uint64_t current = 0;

    bool start() noexcept {
        return true;
    }
    bool emit(std::uint64_t value) {
        current = value;
        const auto result = commands.Submit("host.read",
                                            {Commands::EntryPoint::Headless,
                                             Commands::Authority::Local,
                                             Commands::Permission::ReadOnly});
        return result.status == Commands::Status::Ok && result.message == std::to_string(value);
    }
    void stop() noexcept {
        current = 0;
    }
};
} // namespace

int main() {
    if (!RegisterMachine() || !RunMachine())
        return 7;
    Console console;
    Commands::Definition read;
    read.name = "host.read";
    read.state = &console;
    read.permission = Commands::Permission::ReadOnly;
    read.execute = [](void* context, const Commands::Invocation&) {
        return Commands::Result{Commands::Status::Ok,
                                std::to_string(static_cast<Console*>(context)->current)};
    };
    if (!console.commands.Register(read)) {
        return 5;
    }
    console.commands.Seal();
    const int result = fixture::RunHost(console);
    return console.current == 0 && console.commands.History().size() == 4 ? result : 6;
}
