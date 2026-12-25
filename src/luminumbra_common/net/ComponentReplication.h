#pragma once

// Server-to-client state of the required module components (core/ComponentRegistry.h).
//
// Each client gets a stream of deltas against the state it was sent before, so the first
// packet carries everything. Packets are cut into slices and rely on reliable, ordered
// delivery, like destruction frames, so there is no acknowledgement. A packet starts with
// the schema that the server registered, and a client whose own differs applies nothing.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "../core/ComponentRegistry.h"

namespace Luminumbra::Net {

// One client can hold a whole state, its replacement and every removal.
inline constexpr std::size_t kMaxComponentPacketBytes =
    2u * ComponentRegistry::kMaxBytes + 64u * 1024u;
inline constexpr std::size_t kDefaultComponentBudgetBytes = 64u * 1024u;

// The required components of one tick, shared by every client's stream.
struct ComponentState {
    std::string schema;
    std::string bytes; // EncodeComponentBlocks(blocks)
    std::vector<ComponentBlock> blocks;
};

class ComponentSender {
public:
    // Moves on to `state` once the previous packet is fully sent. Null leaves it alone.
    void Update(std::uint64_t server_tick, const std::shared_ptr<const ComponentState>& state);
    // The next reliable frame within `limit` bytes, or nothing when all is sent.
    [[nodiscard]] std::vector<std::uint8_t> Frame(std::size_t limit) const;
    // Call when the transport took that frame.
    void FrameSent(std::size_t frame_bytes);

private:
    std::shared_ptr<const ComponentState> m_sent;
    std::uint64_t m_sequence = 0;
    std::vector<std::uint8_t> m_packet;
    std::size_t m_offset = 0;
};

class ComponentReceiver {
public:
    // The components this peer registered. Set them before the first frame arrives.
    void SetRegistry(ComponentRegistry registry) {
        m_registry = std::move(registry);
    }
    void Receive(const std::vector<std::uint8_t>& frame);

    // The last complete server state. The host restores it on its own thread with
    // ComponentRegistry::Restore(entities, blocks(), ComponentScope::Required).
    [[nodiscard]] const std::vector<ComponentBlock>& blocks() const noexcept {
        return m_blocks;
    }
    // Counts applied packets, so a host can tell when blocks() changed.
    [[nodiscard]] std::uint64_t sequence() const noexcept {
        return m_sequence;
    }
    [[nodiscard]] std::uint64_t server_tick() const noexcept {
        return m_server_tick;
    }
    // Why the stream was refused. It stays refused: blocks() keeps the last good state and
    // the host should leave the session.
    [[nodiscard]] const std::string& error() const noexcept {
        return m_error;
    }

private:
    [[nodiscard]] bool Apply(std::span<const std::uint8_t> packet, std::string& error);

    ComponentRegistry m_registry;
    std::vector<ComponentBlock> m_blocks;
    std::uint64_t m_sequence = 0;
    std::uint64_t m_server_tick = 0;
    std::vector<std::uint8_t> m_partial;
    std::string m_error;
};

} // namespace Luminumbra::Net
