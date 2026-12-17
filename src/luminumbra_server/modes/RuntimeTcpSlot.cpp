#include "ModeHelpers.h"
#include "core/Log.h"
#include "core/Profiler.h"
#include "luminumbra_common/ai/DistantPolicy.h"
#include "net/LockstepSession.h"

#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <vector>

namespace {

bool PollRuntimeTcpHello(RuntimeTcpClientSlot& slot,
                         const Luminumbra::Net::HelloMsg& expected,
                         std::chrono::steady_clock::time_point now) {
    if (now >= slot.hello_deadline) {
        LUMINUMBRA_CORE_ERROR("net-host: Hello handshake deadline expired for client slot {}",
                              slot.client_id);
        slot.gate.reset();
        slot.transport->Close();
        slot.transport.reset();
        slot.awaiting_hello = false;
        return false;
    }

    if (slot.body) {
        if (!slot.gate) {
            auto local = expected;
            local.client_id = 0;
            slot.gate = std::make_unique<Luminumbra::Net::AdmittedReplicationTransport>(
                *slot.transport,
                Luminumbra::Net::ReplicationAdmissionRole::Host,
                std::move(local),
                slot.client_id);
            slot.gate->EnableBody(*slot.body);
            slot.gate->Begin(0);
        }
        // The slot's absolute transport deadline above covers the entire exchange.
        slot.gate->PumpAdmission(0);
        if (slot.gate->admission().failed()) {
            slot.gate.reset();
            slot.transport.reset();
            slot.awaiting_hello = false;
            return false;
        }
        if (!slot.gate->admission().body_ready())
            return false;
        slot.awaiting_hello = false;
        slot.accepted = true;
        slot.connected = true;
        return true;
    }
    std::vector<std::uint8_t> frame;
    if (!slot.transport->TryReceiveFrame(frame)) {
        if (!slot.transport->IsPeerConnected()) {
            slot.transport.reset();
            slot.awaiting_hello = false;
        }
        return false;
    }
    Luminumbra::Net::HelloMsg hello;
    slot.awaiting_hello = false;
    if (!Luminumbra::Net::DecodeHello(frame, hello) ||
        !Luminumbra::Net::HelloMatches(expected, hello) || hello.client_id != slot.client_id) {
        const auto* reason = expected.preset_content_hash != hello.preset_content_hash
                                 ? luminumbra::ai::ContentMismatch(expected.preset_content_hash,
                                                                   hello.preset_content_hash)
                                 : "incompatible session identity";
        LUMINUMBRA_CORE_ERROR("net-host: {} for client {}", reason, slot.client_id);
        slot.gate.reset();
        slot.transport->Close();
        slot.transport.reset();
        return false;
    }
    slot.accepted = true;
    slot.connected = true;
    return true;
}

} // namespace

void StartRuntimeTcpAccept(RuntimeTcpClientSlot& slot) {
    slot.transport = std::make_unique<Luminumbra::Net::TcpTransport>();
    Luminumbra::Net::TcpTransport* transport = slot.transport.get();
    const std::uint16_t port = slot.port;
    slot.accepting = true;
    slot.accept_result = std::async(std::launch::async, [transport, port]() {
        // Each attempt uses a disposable thread. Tracy retains explicit thread
        // names for the process lifetime, so keep only the scoped job zone here.
        LUMIN_PROFILE_ZONE_N("TCP accept worker job");
        return transport->Listen(port, /*timeout_ms=*/250);
    });
}

bool PollRuntimeTcpAccept(RuntimeTcpClientSlot& slot, const Luminumbra::Net::HelloMsg& expected) {
    return PollRuntimeTcpAccept(slot, expected, std::chrono::steady_clock::now());
}

bool PollRuntimeTcpAccept(RuntimeTcpClientSlot& slot,
                          const Luminumbra::Net::HelloMsg& expected,
                          std::chrono::steady_clock::time_point now) {
    if (slot.accepted) {
        return false;
    }
    if (slot.awaiting_hello) {
        return PollRuntimeTcpHello(slot, expected, now);
    }
    if (!slot.accepting) {
        StartRuntimeTcpAccept(slot);
    }
    if (!slot.accept_result.valid() ||
        LUMIN_PROFILE_WAIT("TCP accept future poll",
                           slot.accept_result.wait_for(std::chrono::milliseconds(0))) !=
            std::future_status::ready) {
        return false;
    }

    const bool accepted = LUMIN_PROFILE_WAIT("TCP accept future get", slot.accept_result.get());
    slot.accepting = false;
    if (accepted) {
        slot.awaiting_hello = true;
        slot.hello_deadline = now + RuntimeTcpClientSlot::kHelloTimeout;
        return false;
    }

    slot.transport.reset();
    return false;
}

void CloseRuntimeTcpSlot(RuntimeTcpClientSlot& slot) {
    if (slot.accepting && slot.accept_result.valid()) {
        LUMIN_PROFILE_WAIT("TCP accept future wait", slot.accept_result.wait());
    }
    if (slot.transport) {
        slot.gate.reset();
        slot.transport->Close();
    }
}
