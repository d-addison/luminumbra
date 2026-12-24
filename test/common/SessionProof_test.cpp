#include "luminumbra_common/net/SessionProof.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using namespace Luminumbra::Net;

SessionCredential Filled(std::uint8_t value) {
    SessionCredential bytes{};
    bytes.fill(value);
    return bytes;
}

// Both sides have to build the same message, and no field may run into the next one.
TEST(SessionProofTest, TheProvenMessageHasThisLayout) {
    const SessionJoinRequest request{.fingerprint = 5,
                                     .player = 3,
                                     .credential_number = 2,
                                     .nonce = Filled(8),
                                     .completed_tick = 70,
                                     .completed_hash = 71};
    const SessionProofContext context{.link = Filled(1),
                                      .nonce = Filled(2),
                                      .world = {.seed = 0x0102030405060708u, .preset = "isles"}};
    for (const auto side : {SessionProofSide::Player, SessionProofSide::Host}) {
        constexpr std::string_view kLabel = "luminumbra session return";
        std::vector<std::uint8_t> message(kLabel.begin(), kLabel.end());
        const auto put = [&](const auto& bytes) {
            message.insert(message.end(), bytes.begin(), bytes.end());
        };
        message.push_back(side == SessionProofSide::Player ? 1 : 2);
        put(context.link);
        put(context.nonce);
        put(std::vector<std::uint8_t>{8, 7, 6, 5, 4, 3, 2, 1});
        put(std::vector<std::uint8_t>{5, 0, 0, 0});
        put(context.world.preset);
        put(EncodeSessionJoinRequest(request));
        EXPECT_EQ(ProveSession(Filled(9), side, request, context), HmacSha256(Filled(9), message));
    }
}

TEST(SessionProofTest, ASystemWithoutRandomBytesGivesNoSecret) {
    EXPECT_NE(MakeSessionSecret(), MakeSessionSecret());
    Detail::SetSessionRandomForTests([](std::span<std::uint8_t>) { return false; });
    const auto none = TryMakeSessionSecret();
    EXPECT_THROW((void)MakeSessionSecret(), std::runtime_error);
    Detail::SetSessionRandomForTests(nullptr);
    EXPECT_FALSE(none);
    EXPECT_TRUE(TryMakeSessionSecret());
}

TEST(SessionProofTest, AWiperClearsItsSecret) {
    auto plain = Filled(4);
    std::optional<SessionCredential> kept = Filled(5);
    std::optional<SessionCredential> none;
    {
        const SecretWiper first(plain);
        const SecretWiper second(kept);
        const SecretWiper third(none);
        EXPECT_EQ(plain, Filled(4));
    }
    EXPECT_EQ(plain, Filled(0));
    EXPECT_EQ(kept, Filled(0));
    EXPECT_FALSE(none);
}
} // namespace
