#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <utility>

#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/net/NetSocketsTransport.h"
#include "steam/isteamnetworkingsockets.h"

// This isolated target needs only the public log accessor, without engine startup.
const std::shared_ptr<spdlog::logger>& Log::GetCoreLogger() {
    static const auto logger = spdlog::default_logger();
    return logger;
}

namespace {
using namespace Luminumbra::Net;

TEST(NetSocketsConnectionTest, ListensOnTheRequestedAddress) {
    auto& sockets = *SteamNetworkingSockets();
    for (const auto& [host, bound] : {std::pair<std::string, std::string>{"127.0.0.1", "127.0.0.1"},
                                      {"192.168.1.20", "192.168.1.20"},
                                      {"0.0.0.0", ""}}) {
        SCOPED_TRACE(host);
        sockets = FakeNetworkingSockets{};
        NetSocketsBackend backend{nullptr, nullptr, nullptr, true};
        NetSocketsTransport connection(backend, "bind");
        ASSERT_TRUE(connection.Listen(1, host));
        EXPECT_EQ(sockets.listen_address, bound);
    }
}

TEST(NetSocketsConnectionTest, FailedAttemptsDisconnectAndReleaseImmediately) {
    for (const bool is_host : {false, true}) {
        SCOPED_TRACE(is_host);
        for (const auto state : {k_ESteamNetworkingConnectionState_ClosedByPeer,
                                 k_ESteamNetworkingConnectionState_ProblemDetectedLocally}) {
            SCOPED_TRACE(static_cast<int>(state));
            auto& sockets = *SteamNetworkingSockets();
            sockets = FakeNetworkingSockets{};
            NetSocketsBackend backend{nullptr, nullptr, nullptr, true};
            NetSocketsTransport connection(backend, "failed-attempt");
            if (is_host) {
                ASSERT_TRUE(connection.Listen(1));
            } else {
                ASSERT_TRUE(connection.Connect("127.0.0.1", 1));
            }
            SteamNetConnectionStatusChangedCallback_t info{};
            info.m_hConn = 2;
            info.m_info.m_hListenSocket = is_host ? 1 : 0;
            info.m_info.m_eState = k_ESteamNetworkingConnectionState_Connecting;
            NetSocketsTransport::OnConnStatusChangedStatic(&info);
            EXPECT_FALSE(connection.IsPeerConnected());
            info.m_info.m_eState = state;
            info.m_info.m_eEndReason = 4001;
            constexpr char reason[] = "connection attempt failed";
            std::copy(reason, reason + sizeof(reason), info.m_info.m_szEndDebug);
            NetSocketsTransport::OnConnStatusChangedStatic(&info);

            // No receive poll should be necessary to observe or release the failure.
            EXPECT_FALSE(connection.IsPeerConnected());
            EXPECT_EQ(sockets.close_calls, 1u);
            EXPECT_EQ(sockets.close_reason, reason);
            EXPECT_FALSE(connection.SendFrame({0xAB}));
            EXPECT_FALSE(connection.SendFrame({0xAB}, FrameDelivery::Unreliable));
            EXPECT_EQ(sockets.send_calls, 0u);
            std::vector<std::uint8_t> received;
            EXPECT_FALSE(connection.TryReceiveFrame(received));
            EXPECT_FALSE(connection.IsPeerConnected());
            connection.Close();
            EXPECT_EQ(sockets.close_calls, 1u);
        }
    }
}

TEST(NetSocketsConnectionTest, PermanentResultsWhileConnectingReleaseImmediately) {
    for (const auto result :
         {k_EResultInvalidParam, k_EResultInvalidState, k_EResultNoConnection, k_EResultFail}) {
        SCOPED_TRACE(static_cast<int>(result));
        auto& sockets = *SteamNetworkingSockets();
        sockets = FakeNetworkingSockets{};
        NetSocketsBackend backend{nullptr, nullptr, nullptr, true};
        NetSocketsTransport connection(backend, "failed-send-attempt");
        ASSERT_TRUE(connection.Connect("127.0.0.1", 1));
        sockets.result = result;
        EXPECT_FALSE(connection.SendFrame({0xAB}));
        EXPECT_FALSE(connection.IsPeerConnected());
        EXPECT_EQ(sockets.close_calls, 1u);
        EXPECT_EQ(sockets.send_calls, 1u);
        EXPECT_FALSE(connection.SendFrame({0xAB}));
        EXPECT_EQ(sockets.send_calls, 1u);
    }
}

TEST(NetSocketsConnectionTest, EstablishedClosuresDrainBackendAndLocalQueueInOrder) {
    for (const auto state : {k_ESteamNetworkingConnectionState_ClosedByPeer,
                             k_ESteamNetworkingConnectionState_ProblemDetectedLocally}) {
        SCOPED_TRACE(static_cast<int>(state));
        auto& sockets = *SteamNetworkingSockets();
        sockets = FakeNetworkingSockets{};
        NetSocketsBackend backend{nullptr, nullptr, nullptr, true};
        NetSocketsTransport connection(backend, "established-closure");
        ASSERT_TRUE(connection.Connect("127.0.0.1", 1));
        SteamNetConnectionStatusChangedCallback_t info{};
        info.m_hConn = 2;
        info.m_info.m_eState = k_ESteamNetworkingConnectionState_Connected;
        NetSocketsTransport::OnConnStatusChangedStatic(&info);
        ASSERT_TRUE(connection.IsPeerConnected());
        // Cross both the per-drain message bound and the local byte budget.
        for (std::uint8_t index = 0; index < 40; ++index)
            sockets.incoming.push_back({.bytes = std::vector<std::uint8_t>(8192, index)});
        std::vector<std::uint8_t> received;
        ASSERT_TRUE(connection.TryReceiveFrame(received));
        EXPECT_EQ(received, (std::vector<std::uint8_t>(8192, 0)));
        ASSERT_FALSE(sockets.incoming.empty());

        info.m_info.m_eState = state;
        NetSocketsTransport::OnConnStatusChangedStatic(&info);
        EXPECT_EQ(sockets.close_calls, 0u);
        EXPECT_TRUE(connection.IsPeerConnected());
        EXPECT_FALSE(connection.SendFrame({0xAB}));
        EXPECT_EQ(sockets.send_calls, 0u);
        for (std::uint8_t index = 1; index < 40; ++index) {
            EXPECT_TRUE(connection.IsPeerConnected());
            ASSERT_TRUE(connection.TryReceiveFrame(received));
            EXPECT_EQ(received, (std::vector<std::uint8_t>(8192, index)));
        }
        EXPECT_FALSE(connection.TryReceiveFrame(received));
        EXPECT_FALSE(connection.IsPeerConnected());
        EXPECT_EQ(sockets.close_calls, 1u);
        EXPECT_EQ(sockets.released_messages, 40u);
        EXPECT_TRUE(sockets.incoming.empty());
    }
}

class NetSocketsTransportTest : public ::testing::Test {
protected:
    NetSocketsBackend backend{nullptr, nullptr, nullptr, true};
    NetSocketsTransport transport{backend, "socket-contract"};

    void SetUp() override {
        *SteamNetworkingSockets() = FakeNetworkingSockets{};
        ASSERT_TRUE(transport.Connect("127.0.0.1", 1));
        SteamNetConnectionStatusChangedCallback_t info{};
        info.m_hConn = 2;
        info.m_info.m_eState = k_ESteamNetworkingConnectionState_Connected;
        NetSocketsTransport::OnConnStatusChangedStatic(&info);
        ASSERT_TRUE(transport.IsPeerConnected());
    }
};

// These connected transports have exchanged no Hello or acknowledgement yet.
TEST_F(NetSocketsTransportTest, BeforeHelloReceiveDrainStopsAtByteBudget) {
    auto& sockets = *SteamNetworkingSockets();
    sockets.incoming.push_back({.bytes = std::vector<std::uint8_t>(kReceiveQueueByteBudget - 1, 1),
                                .flags = k_nSteamNetworkingSend_Reliable});
    sockets.incoming.push_back({.bytes = {2, 2}});
    sockets.incoming.push_back({.bytes = {3}, .flags = k_nSteamNetworkingSend_Reliable});
    std::vector<std::uint8_t> received;
    FrameDelivery delivery = FrameDelivery::Unreliable;
    ASSERT_TRUE(transport.TryReceiveFrameWithDelivery(received, delivery));
    EXPECT_EQ(received, (std::vector<std::uint8_t>(kReceiveQueueByteBudget - 1, 1)));
    EXPECT_EQ(delivery, FrameDelivery::Reliable);
    // The message crossing the byte budget fits; the next stays in the backend.
    EXPECT_EQ(sockets.released_messages, 2u);
    ASSERT_EQ(sockets.incoming.size(), 1u);
    ASSERT_TRUE(transport.TryReceiveFrameWithDelivery(received, delivery));
    EXPECT_EQ(received, (std::vector<std::uint8_t>{2, 2}));
    EXPECT_EQ(delivery, FrameDelivery::Unreliable);
    EXPECT_EQ(sockets.released_messages, 3u);
    ASSERT_TRUE(transport.TryReceiveFrameWithDelivery(received, delivery));
    EXPECT_EQ(received, (std::vector<std::uint8_t>{3}));
    EXPECT_EQ(delivery, FrameDelivery::Reliable);
    EXPECT_FALSE(transport.TryReceiveFrame(received));
    EXPECT_TRUE(transport.IsPeerConnected());
    EXPECT_EQ(sockets.close_calls, 0u);
    EXPECT_EQ(sockets.send_calls, 0u);
}

TEST_F(NetSocketsTransportTest, BeforeHelloEmptyFramesStopAtFrameLimitAndResume) {
    auto& sockets = *SteamNetworkingSockets();
    constexpr std::size_t frame_count = kReceiveQueueFrameLimit + 64;
    for (std::size_t index = 0; index < frame_count; ++index) {
        sockets.incoming.push_back({.bytes = {},
                                    .flags = index % 2 == 0 ? k_nSteamNetworkingSend_Reliable
                                                            : k_nSteamNetworkingSend_Unreliable});
    }
    std::vector<std::uint8_t> received;
    // Repeated drains fill the queue despite returning one empty frame per call.
    for (std::size_t delivered = 0; delivered < frame_count; ++delivered) {
        const auto released_before = sockets.released_messages;
        const auto queued_before = released_before - delivered;
        FrameDelivery delivery = FrameDelivery::Unreliable;
        ASSERT_TRUE(transport.TryReceiveFrameWithDelivery(received, delivery));
        EXPECT_TRUE(received.empty());
        EXPECT_EQ(delivery,
                  delivered % 2 == 0 ? FrameDelivery::Reliable : FrameDelivery::Unreliable);
        const auto pulled = sockets.released_messages - released_before;
        EXPECT_LE(pulled, 32u);
        EXPECT_LE(queued_before + pulled, kReceiveQueueFrameLimit);
        if (delivered == 0) {
            EXPECT_EQ(pulled, 32u);
        }
        if (delivered == 34) {
            EXPECT_EQ(queued_before, kReceiveQueueFrameLimit - 1);
            EXPECT_EQ(pulled, 1u);
            EXPECT_FALSE(sockets.incoming.empty());
        }
    }
    EXPECT_EQ(sockets.released_messages, frame_count);
    EXPECT_TRUE(sockets.incoming.empty());
    EXPECT_FALSE(transport.TryReceiveFrame(received));
    EXPECT_TRUE(transport.IsPeerConnected());
    EXPECT_EQ(sockets.close_calls, 0u);
    EXPECT_EQ(sockets.send_calls, 0u);
}

TEST_F(NetSocketsTransportTest, BeforeHelloMaximumFrameDrainsBeforeOversizedClosure) {
    auto& sockets = *SteamNetworkingSockets();
    EXPECT_EQ(kMaxFramePayloadBytes, 64u * 1024u * 1024u);
    sockets.incoming.push_back({.bytes = std::vector<std::uint8_t>(kMaxFramePayloadBytes, 0xAB),
                                .flags = k_nSteamNetworkingSend_Reliable});
    sockets.incoming.push_back({.bytes = {0xCD}});
    sockets.incoming.push_back(
        {.bytes = {}, .reported_size = static_cast<int>(kMaxFramePayloadBytes + 1)});
    std::vector<std::uint8_t> received;
    FrameDelivery delivery = FrameDelivery::Unreliable;
    ASSERT_TRUE(transport.TryReceiveFrameWithDelivery(received, delivery));
    ASSERT_EQ(received.size(), kMaxFramePayloadBytes);
    EXPECT_EQ(received.front(), 0xAB);
    EXPECT_EQ(received.back(), 0xAB);
    EXPECT_EQ(delivery, FrameDelivery::Reliable);
    EXPECT_EQ(sockets.released_messages, 1u);
    EXPECT_EQ(sockets.incoming.size(), 2u);
    EXPECT_EQ(sockets.close_calls, 0u);
    ASSERT_TRUE(transport.TryReceiveFrameWithDelivery(received, delivery));
    EXPECT_EQ(received, (std::vector<std::uint8_t>{0xCD}));
    EXPECT_EQ(delivery, FrameDelivery::Unreliable);
    EXPECT_EQ(sockets.released_messages, 3u);
    EXPECT_EQ(sockets.close_calls, 1u);
    EXPECT_TRUE(transport.IsPeerConnected());
    EXPECT_FALSE(transport.TryReceiveFrame(received));
    EXPECT_FALSE(transport.IsPeerConnected());
    EXPECT_EQ(sockets.send_calls, 0u);
}

TEST_F(NetSocketsTransportTest, DeliveryFlagsDrainWithPayloadsAcrossBoundsAndClosure) {
    auto& sockets = *SteamNetworkingSockets();
    constexpr std::uint8_t frame_count = 80;
    for (std::uint8_t index = 0; index < frame_count; ++index) {
        sockets.incoming.push_back({.bytes = std::vector<std::uint8_t>(8192, index),
                                    .flags = index % 2 == 0 ? k_nSteamNetworkingSend_Reliable
                                                            : k_nSteamNetworkingSend_Unreliable});
    }
    std::vector<std::uint8_t> received;
    FrameDelivery delivery = FrameDelivery::Unreliable;
    ASSERT_TRUE(transport.TryReceiveFrameWithDelivery(received, delivery));
    EXPECT_EQ(received, (std::vector<std::uint8_t>(8192, 0)));
    EXPECT_EQ(delivery, FrameDelivery::Reliable);
    EXPECT_EQ(sockets.released_messages, 32u);
    SteamNetConnectionStatusChangedCallback_t info{};
    info.m_hConn = 2;
    info.m_info.m_eState = k_ESteamNetworkingConnectionState_ClosedByPeer;
    NetSocketsTransport::OnConnStatusChangedStatic(&info);
    EXPECT_EQ(sockets.close_calls, 0u);
    for (std::uint8_t index = 1; index < frame_count; ++index) {
        EXPECT_TRUE(transport.IsPeerConnected());
        ASSERT_TRUE(transport.TryReceiveFrameWithDelivery(received, delivery));
        EXPECT_EQ(received, (std::vector<std::uint8_t>(8192, index)));
        EXPECT_EQ(delivery, index % 2 == 0 ? FrameDelivery::Reliable : FrameDelivery::Unreliable);
    }
    EXPECT_FALSE(transport.TryReceiveFrameWithDelivery(received, delivery));
    EXPECT_FALSE(transport.IsPeerConnected());
    EXPECT_EQ(sockets.close_calls, 1u);
    EXPECT_EQ(sockets.released_messages, frame_count);
    EXPECT_TRUE(sockets.incoming.empty());
}

TEST_F(NetSocketsTransportTest, TemporaryResultsRetryIdenticalBytes) {
    auto& sockets = *SteamNetworkingSockets();
    const std::vector<std::uint8_t> frame{1, 0, 0xFF};
    for (const auto delivery : {FrameDelivery::Reliable, FrameDelivery::Unreliable}) {
        for (const auto result : {k_EResultLimitExceeded, k_EResultIgnored}) {
            sockets.result = result;
            EXPECT_FALSE(transport.SendFrame(frame, delivery));
            std::vector<std::uint8_t> received;
            EXPECT_FALSE(transport.TryReceiveFrame(received));
            EXPECT_TRUE(transport.IsPeerConnected());
            EXPECT_EQ(sockets.close_calls, 0u);
            sockets.result = k_EResultOK;
            EXPECT_TRUE(transport.SendFrame(frame, delivery));
        }
    }
    ASSERT_EQ(sockets.attempts.size(), 8u);
    for (const auto& attempted : sockets.attempts)
        EXPECT_EQ(attempted, frame);
}

TEST_F(NetSocketsTransportTest, PermanentResultsDrainBackendAndLocalQueueBeforeClosure) {
    auto& sockets = *SteamNetworkingSockets();
    for (const auto result :
         {k_EResultInvalidParam, k_EResultInvalidState, k_EResultNoConnection, k_EResultFail}) {
        SCOPED_TRACE(static_cast<int>(result));
        NetSocketsTransport connection(backend, "permanent-refusal");
        ASSERT_TRUE(connection.Connect("127.0.0.1", 1));
        SteamNetConnectionStatusChangedCallback_t info{};
        info.m_hConn = 2;
        info.m_info.m_eState = k_ESteamNetworkingConnectionState_Connected;
        NetSocketsTransport::OnConnStatusChangedStatic(&info);
        // Cross both the per-drain message bound and the local byte budget.
        for (std::uint8_t index = 0; index < 40; ++index)
            sockets.incoming.push_back({.bytes = std::vector<std::uint8_t>(8192, index)});
        std::vector<std::uint8_t> received;
        ASSERT_TRUE(connection.TryReceiveFrame(received));
        EXPECT_EQ(received.front(), 0u);
        const auto closes_before = sockets.close_calls;
        sockets.result = result;
        EXPECT_FALSE(connection.SendFrame({0xAB}));
        const auto sends_after_failure = sockets.send_calls;
        EXPECT_FALSE(connection.SendFrame({0xAB}));
        EXPECT_EQ(sockets.send_calls, sends_after_failure);
        for (std::uint8_t index = 1; index < 40; ++index) {
            EXPECT_TRUE(connection.IsPeerConnected());
            ASSERT_TRUE(connection.TryReceiveFrame(received));
            EXPECT_EQ(received, (std::vector<std::uint8_t>(8192, index)));
        }
        EXPECT_FALSE(connection.TryReceiveFrame(received));
        EXPECT_FALSE(connection.IsPeerConnected());
        EXPECT_EQ(sockets.close_calls, closes_before + 1);
        EXPECT_TRUE(sockets.incoming.empty());
    }
    EXPECT_EQ(sockets.released_messages, 160u);
}

TEST_F(NetSocketsTransportTest, BackendLimitIsInclusiveAndOversizeNeverReachesBackend) {
    auto& sockets = *SteamNetworkingSockets();
    EXPECT_EQ(transport.MaxFramePayloadBytes(), 512u * 1024u);
    for (const auto delivery : {FrameDelivery::Reliable, FrameDelivery::Unreliable}) {
        std::vector<std::uint8_t> frame(transport.MaxFramePayloadBytes() + 1, 0xAB);
        const auto sends_before = sockets.send_calls;
        EXPECT_FALSE(transport.SendFrame(frame, delivery));
        EXPECT_EQ(sockets.send_calls, sends_before);
        frame.pop_back();
        EXPECT_TRUE(transport.SendFrame(frame, delivery));
        EXPECT_EQ(sockets.send_calls, sends_before + 1);
    }
}
} // namespace
