#include "Host.h"

#include <luminumbra/core/CommandRegistry.h>

#include <string>

namespace {
namespace Commands = Luminumbra::Commands;

struct Console {
    Commands::Registry commands;
    std::uint64_t current = 0;

    bool start() noexcept {
        return true;
    }
    bool emit(std::uint64_t value) {
        current = value;
        const auto result = commands.Submit("host.read");
        return result.status == Commands::Status::Ok && result.message == std::to_string(value);
    }
    void stop() noexcept {
        current = 0;
    }
};
} // namespace

int main() {
    Console console;
    Commands::Definition read;
    read.name = "host.read";
    read.state = &console;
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
