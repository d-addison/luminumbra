#pragma once

// The results of the session's commands, drained once per frame and handed to every reader.
//
// A session keeps its command results until somebody takes them, and taking empties it. Two
// readers that each took them would split the results between them by the order they run in.
// So the frame takes them once (`Drain`, in the frame's simulation step) and every reader gets
// the same span (`Results`): the developer console, the pack sounds, and any reader added later.
// A reader never calls TakeCommandResults itself.
//
// Order in a frame: `BeginFrame` (drops the last frame's batch), `Drain`, then the readers in
// any order. The span stays valid until the next `BeginFrame` or `Drain`.

#include "luminumbra_common/core/CommandRegistry.h"

#include <iterator>
#include <span>
#include <utility>
#include <vector>

namespace Luminumbra::Client::App {

class CommandResultFeed {
public:
    // The frame's first call: results of a frame that did not drain again are not read twice.
    void BeginFrame() {
        m_batch.clear();
    }
    // Takes everything the session has kept. A second drain in one frame adds to the batch.
    template<class Session>
    void Drain(Session& session) {
        Add(session.TakeCommandResults());
    }
    void Add(std::vector<Commands::HistoryEntry> results) {
        m_batch.insert(m_batch.end(),
                       std::make_move_iterator(results.begin()),
                       std::make_move_iterator(results.end()));
    }
    [[nodiscard]] std::span<const Commands::HistoryEntry> Results() const {
        return m_batch;
    }

private:
    std::vector<Commands::HistoryEntry> m_batch;
};

} // namespace Luminumbra::Client::App
