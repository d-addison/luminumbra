#pragma once

#include "input/GamepadInput.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Luminumbra::Client::Input {

// The two button fields are separate v4 bitfields. Guide is a system button.
// Keep the public SDK types and Windows headers inside the runtime adapter.
struct GameInputPadReading {
    std::uint32_t buttons = 0;
    std::uint32_t system_buttons = 0;
    float left_trigger = 0;
    float right_trigger = 0;
    float left_x = 0;
    float left_y = 0;
    float right_x = 0;
    float right_y = 0;
};

GamepadRawState ConvertGameInputGamepadState(int device_id, const GameInputPadReading& reading);

// v4 enumerates existing devices and reports subsequent changes asynchronously.
// Keep the oldest live connection as primary. Even a reused device object gets a
// new serial after disconnect. A snapshot owns its device during an unlocked read.
template<typename Device>
class GameInputConnections {
public:
    struct Connection {
        Device device{};
        int id = -1;
    };

    void Connect(const Device& device) {
        const std::lock_guard lock(m_mutex);
        if (std::ranges::find(m_pads, device, &Connection::device) != m_pads.end())
            return;
        m_pads.push_back({device, m_nextId});
        m_nextId = m_nextId == std::numeric_limits<int>::max() ? 0 : m_nextId + 1;
    }

    void Disconnect(const Device& device) {
        const std::lock_guard lock(m_mutex);
        std::erase_if(m_pads, [&](const Connection& pad) { return pad.device == device; });
    }

    Connection Primary() const {
        const std::lock_guard lock(m_mutex);
        return m_pads.empty() ? Connection{} : m_pads.front();
    }

private:
    mutable std::mutex m_mutex;
    std::vector<Connection> m_pads;
    int m_nextId = 0;
};

#if defined(_WIN32) && defined(LUMINUMBRA_ENABLE_GAMEINPUT)
std::unique_ptr<IGamepadBackend> TryCreateGameInputGamepadBackend(std::string& failure);
#endif

} // namespace Luminumbra::Client::Input
