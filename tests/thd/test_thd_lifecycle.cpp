// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "thd_test_support.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "core/libraries/libs.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using TestSocket = SOCKET;
constexpr TestSocket kInvalidTestSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
using TestSocket = int;
constexpr TestSocket kInvalidTestSocket = -1;
#endif

namespace BbThd {
void RegisterNpSignaling(Libraries::HleModuleDefinition&);
void RegisterNet(Libraries::HleModuleDefinition&);
}

namespace {
using SigCreateCtx = std::int32_t(PS4_SYSV_ABI*)(const void*, void*, void*, unsigned*);
using SigActivate = std::int32_t(PS4_SYSV_ABI*)(unsigned, const void*, unsigned*);
using SigDeactivate = std::int32_t(PS4_SYSV_ABI*)(unsigned, unsigned);
using SigTerm = std::int32_t(PS4_SYSV_ABI*)();
using NetSocket = std::int32_t(PS4_SYSV_ABI*)(const char*, int, int, int);
using NetBind = std::int32_t(PS4_SYSV_ABI*)(int, const void*, int);
using NetClose = std::int32_t(PS4_SYSV_ABI*)(int);

template <typename Fn>
Fn Export(const Libraries::HleModuleDefinition& module, std::string_view library,
          std::string_view nid) {
    for (const auto& lib : module.libraries) {
        if (lib.name != library) continue;
        for (const auto& entry : lib.exports) {
            if (entry.nid == nid)
                return reinterpret_cast<Fn>(entry.address);
        }
    }
    return nullptr;
}

std::int64_t PS4_SYSV_ABI GuestCallback(std::int64_t, std::int64_t, std::int64_t,
                                       std::int64_t, void*) {
    return 0;
}

class LoopbackReceiver {
public:
    LoopbackReceiver() {
#ifdef _WIN32
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
            throw std::runtime_error("WSAStartup failed");
#endif
        socket_ = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (socket_ == kInvalidTestSocket)
            throw std::runtime_error("loopback UDP socket creation failed");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (::bind(socket_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
            CloseSocket();
            throw std::runtime_error("loopback UDP bind failed");
        }
#ifdef _WIN32
        int length = sizeof(address);
#else
        socklen_t length = sizeof(address);
#endif
        if (::getsockname(socket_, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
            CloseSocket();
            throw std::runtime_error("loopback UDP getsockname failed");
        }
        port_ = ntohs(address.sin_port);
#ifdef _WIN32
        u_long nonblocking = 1;
        if (ioctlsocket(socket_, FIONBIO, &nonblocking) != 0) {
            CloseSocket();
            throw std::runtime_error("loopback UDP nonblocking setup failed");
        }
#else
        if (fcntl(socket_, F_SETFL, O_NONBLOCK) < 0) {
            CloseSocket();
            throw std::runtime_error("loopback UDP nonblocking setup failed");
        }
#endif
    }
    ~LoopbackReceiver() { CloseSocket(); }
    std::uint16_t port() const { return port_; }

    void SendToLoopback(const void* data, std::size_t size, std::uint16_t destination_port) {
        sockaddr_in destination{};
        destination.sin_family = AF_INET;
        destination.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        destination.sin_port = htons(destination_port);
#ifdef _WIN32
        const int sent = sendto(socket_, reinterpret_cast<const char*>(data),
                                static_cast<int>(size), 0,
                                reinterpret_cast<const sockaddr*>(&destination),
                                sizeof(destination));
        if (sent != static_cast<int>(size))
#else
        const auto sent = sendto(socket_, data, size, 0,
                                 reinterpret_cast<const sockaddr*>(&destination),
                                 sizeof(destination));
        if (sent != static_cast<ssize_t>(size))
#endif
            throw std::runtime_error("loopback UDP send failed");
    }

    std::vector<std::vector<std::uint8_t>> DrainFor(int timeout_ms = 80) {
        std::vector<std::vector<std::uint8_t>> packets;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(timeout_ms);
        do {
            std::array<std::uint8_t, 2048> buffer{};
#ifdef _WIN32
            const int n = recvfrom(socket_, reinterpret_cast<char*>(buffer.data()),
                                   static_cast<int>(buffer.size()), 0, nullptr, nullptr);
#else
            const auto n = recvfrom(socket_, buffer.data(), buffer.size(), 0, nullptr, nullptr);
#endif
            if (n > 0) {
                packets.emplace_back(buffer.begin(), buffer.begin() + n);
                continue;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (std::chrono::steady_clock::now() < deadline);
        return packets;
    }

private:
    void CloseSocket() {
        if (socket_ == kInvalidTestSocket) return;
#ifdef _WIN32
        closesocket(socket_);
        WSACleanup();
#else
        close(socket_);
#endif
        socket_ = kInvalidTestSocket;
    }

    TestSocket socket_{kInvalidTestSocket};
    std::uint16_t port_{};
};

struct SceSockaddrInTest {
    std::uint8_t len{};
    std::uint8_t family{};
    std::uint16_t port{};
    std::uint32_t addr{};
    std::uint16_t vport{};
    std::uint8_t zero[6]{};
};
static_assert(sizeof(SceSockaddrInTest) == 16);

class ThdLifecycleEnvironment;

class ThdLifecycleTest : public ::testing::Test {
    friend class ThdLifecycleEnvironment;
protected:
    void SetUp() override {
        BbThd::Test::Reset();
        ASSERT_NE(sig_term_, nullptr);
        sig_term_();
        BbThd::Test::Reset();
        BbThd::Test::SetResolveEndpoint(htonl(INADDR_LOOPBACK), receiver_.port());

        // Open a real THD P2P socket before signaling. Closing it tears down thd_net's
        // private UDP reader/socket, so the test does not leak a joinable worker thread.
        p2p_socket_ = net_socket_("thd-majka", 2, 6, 0);
        ASSERT_GT(p2p_socket_, 0);
        SceSockaddrInTest bind{};
        bind.len = sizeof(bind);
        bind.family = 2;
        bind.vport = htons(40);
        ASSERT_EQ(net_bind_(p2p_socket_, &bind, sizeof(bind)), 0);
    }

    void TearDown() override {
        if (sig_term_) sig_term_();
        BbThd::Test::RunImmediate();
        if (p2p_socket_ > 0) net_close_(p2p_socket_);
    }

    unsigned CreateContext() {
        unsigned ctx = 0;
        EXPECT_EQ(sig_create_ctx_(nullptr, reinterpret_cast<void*>(&GuestCallback), nullptr, &ctx), 0);
        return ctx;
    }
    unsigned Activate(unsigned ctx, const char* peer_name = "RemoteHunter") {
        std::array<std::uint8_t, 36> npid{};
        BbThd::FillNpId(npid.data(), peer_name);
        unsigned conn = 0;
        EXPECT_EQ(sig_activate_(ctx, npid.data(), &conn), 0);
        BbThd::Test::RunImmediate();
        receiver_.DrainFor();
        return conn;
    }
    void Establish(const char* peer_name = "RemoteHunter") {
        std::array<std::uint8_t, BbThd::kBbhostSignalPacketLen> packet{};
        std::memcpy(packet.data(), BbThd::kBbhostSignalMagic, sizeof(BbThd::kBbhostSignalMagic));
        packet[4] = 0x14; // CheckAck
        std::memcpy(packet.data() + 6, peer_name, std::min<std::size_t>(16, std::strlen(peer_name)));
        const auto local = BbThd::OnlineId();
        std::memcpy(packet.data() + 22, local.data(), std::min<std::size_t>(16, local.size()));
        BbThd::SignalingControl(packet.data(), packet.size(), htonl(INADDR_LOOPBACK), receiver_.port());
        receiver_.DrainFor();
    }
    std::size_t ClosePackets(const std::vector<std::vector<std::uint8_t>>& packets) const {
        std::size_t count = 0;
        for (const auto& packet : packets) {
            if (packet.size() == BbThd::kBbhostSignalPacketLen &&
                std::memcmp(packet.data(), BbThd::kBbhostSignalMagic, 4) == 0 && packet[4] == 0x03)
                ++count;
        }
        return count;
    }

    LoopbackReceiver receiver_;
    int p2p_socket_{};
    static SigCreateCtx sig_create_ctx_;
    static SigActivate sig_activate_;
    static SigDeactivate sig_deactivate_;
    static SigTerm sig_term_;
    static NetSocket net_socket_;
    static NetBind net_bind_;
    static NetClose net_close_;
};

SigCreateCtx ThdLifecycleTest::sig_create_ctx_{};
SigActivate ThdLifecycleTest::sig_activate_{};
SigDeactivate ThdLifecycleTest::sig_deactivate_{};
SigTerm ThdLifecycleTest::sig_term_{};
NetSocket ThdLifecycleTest::net_socket_{};
NetBind ThdLifecycleTest::net_bind_{};
NetClose ThdLifecycleTest::net_close_{};

class ThdLifecycleEnvironment : public ::testing::Environment {
public:
    void SetUp() override {
        Libraries::HleModuleDefinition np("thd-np-test");
        BbThd::RegisterNpSignaling(np);
        ThdLifecycleTest::sig_create_ctx_ =
            Export<SigCreateCtx>(np, "libSceNpSignaling", "5yYjEdd4t8Y");
        ThdLifecycleTest::sig_activate_ =
            Export<SigActivate>(np, "libSceNpSignaling", "0UvTFeomAUM");
        ThdLifecycleTest::sig_deactivate_ =
            Export<SigDeactivate>(np, "libSceNpSignaling", "6UEembipgrM");
        ThdLifecycleTest::sig_term_ =
            Export<SigTerm>(np, "libSceNpSignaling", "NPhw0UXaNrk");

        Libraries::HleModuleDefinition net("thd-net-test");
        BbThd::RegisterNet(net);
        ThdLifecycleTest::net_socket_ =
            Export<NetSocket>(net, "libSceNet", "Q4qBuN-c0ZM");
        ThdLifecycleTest::net_close_ =
            Export<NetClose>(net, "libSceNet", "45ggEzakPJQ");
        ThdLifecycleTest::net_bind_ =
            Export<NetBind>(net, "libSceNet", "bErx49PgxyY");
        ASSERT_NE(ThdLifecycleTest::sig_create_ctx_, nullptr);
        ASSERT_NE(ThdLifecycleTest::sig_activate_, nullptr);
        ASSERT_NE(ThdLifecycleTest::sig_deactivate_, nullptr);
        ASSERT_NE(ThdLifecycleTest::sig_term_, nullptr);
        ASSERT_NE(ThdLifecycleTest::net_socket_, nullptr);
        ASSERT_NE(ThdLifecycleTest::net_bind_, nullptr);
        ASSERT_NE(ThdLifecycleTest::net_close_, nullptr);
    }
};
} // namespace

TEST_F(ThdLifecycleTest, L9_RxPathIntegration) {
    const unsigned ctx = CreateContext();
    const unsigned conn = Activate(ctx);
    ASSERT_NE(conn, 0u);

    std::array<std::uint8_t, BbThd::kBbhostSignalPacketLen> packet{};
    std::memcpy(packet.data(), BbThd::kBbhostSignalMagic, sizeof(BbThd::kBbhostSignalMagic));
    packet[4] = 0x14; // CheckAck
    constexpr char peer_name[] = "RemoteHunter";
    std::memcpy(packet.data() + 6, peer_name, sizeof(peer_name) - 1);
    const auto local = BbThd::OnlineId();
    std::memcpy(packet.data() + 22, local.data(), std::min<std::size_t>(16, local.size()));

    const int p2p_port = BbThd::P2pPort();
    ASSERT_GT(p2p_port, 0);
    ASSERT_LE(p2p_port, std::numeric_limits<std::uint16_t>::max());
    const int initial_status = BbThd::SignalingTransportStatus(peer_name);
    ASSERT_NE(initial_status, 2);

    receiver_.SendToLoopback(packet.data(), packet.size(), static_cast<std::uint16_t>(p2p_port));

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    int status = initial_status;
    std::vector<std::vector<std::uint8_t>> observed_packets;
    while (status != 2 && std::chrono::steady_clock::now() < deadline) {
        auto received = receiver_.DrainFor(1);
        observed_packets.insert(observed_packets.end(), received.begin(), received.end());
        // The test dispatcher is manually pumped; this does not prove the UDP packet arrived.
        BbThd::Test::RunImmediate();
        status = BbThd::SignalingTransportStatus(peer_name);
        if (status != 2)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    auto tail = receiver_.DrainFor();
    observed_packets.insert(observed_packets.end(), tail.begin(), tail.end());
    const auto close_count = ClosePackets(observed_packets);

    EXPECT_EQ(status, 2)
        << "L9: CheckAck UDP packet was sent to P2pPort(), but transport status was "
        << status << " after the 2s timeout (pre-send status " << initial_status << ")"
        << (status == initial_status
                ? " (status did not change; this status API cannot independently prove RX dispatch)"
                : " (transport state changed, but did not reach Established)");
    EXPECT_EQ(close_count, 0u)
        << "L9: transport reached status 2, but " << close_count
        << " Close packet(s) were sent during the observation window";
}

TEST_F(ThdLifecycleTest, L1_EstablishSetsTransportStatusWithoutClose) {
    const unsigned ctx = CreateContext();
    const unsigned conn = Activate(ctx);
    ASSERT_NE(conn, 0u);

    Establish();

    EXPECT_EQ(BbThd::SignalingTransportStatus("RemoteHunter"), 2);
    auto packets = receiver_.DrainFor();
    EXPECT_EQ(ClosePackets(packets), 0u);
}

TEST_F(ThdLifecycleTest, L2_TwoConnectionsKeepTransportEpochUnchanged) {
    const unsigned ctx_a = CreateContext();
    const unsigned ctx_b = CreateContext();
    const unsigned conn_a = Activate(ctx_a);
    const unsigned conn_b = Activate(ctx_b);
    ASSERT_NE(conn_a, conn_b);

    const auto epoch_before = BbThd::SignalingTransportEpoch("RemoteHunter");
    ASSERT_NE(epoch_before, 0u);
    Establish();

    EXPECT_EQ(BbThd::SignalingTransportEpoch("RemoteHunter"), epoch_before);
    auto packets = receiver_.DrainFor();
    EXPECT_EQ(ClosePackets(packets), 0u);
}

TEST_F(ThdLifecycleTest, L4_DeactivatingOneOfTwoConnectionsDoesNotCloseSharedTransport) {
    const unsigned ctx_a = CreateContext();
    const unsigned ctx_b = CreateContext();
    const unsigned conn_a = Activate(ctx_a);
    const unsigned conn_b = Activate(ctx_b);
    ASSERT_NE(conn_a, conn_b);
    Establish();

    EXPECT_EQ(sig_deactivate_(ctx_a, conn_a), 0);
    BbThd::Test::RunImmediate();
    EXPECT_EQ(BbThd::SignalingTransportStatus("RemoteHunter"), 2);
    auto after_first = receiver_.DrainFor();
    EXPECT_EQ(ClosePackets(after_first), 0u);

    EXPECT_EQ(sig_deactivate_(ctx_b, conn_b), 0);
    BbThd::Test::RunImmediate();
    auto after_last = receiver_.DrainFor();
    EXPECT_EQ(ClosePackets(after_last), 1u);
}

TEST_F(ThdLifecycleTest, L5_Matching2OwnershipKeepsTransportUntilMatching2Stops) {
    const unsigned ctx = CreateContext();
    const unsigned conn = Activate(ctx);
    BbThd::SignalingMatching2Connect("RemoteHunter");
    receiver_.DrainFor();
    Establish();

    EXPECT_EQ(sig_deactivate_(ctx, conn), 0);
    BbThd::Test::RunImmediate();
    auto while_matching2_owns = receiver_.DrainFor();
    EXPECT_EQ(ClosePackets(while_matching2_owns), 0u);

    EXPECT_FALSE(BbThd::SignalingMatching2Stop("RemoteHunter"));
    auto after_matching2_stop = receiver_.DrainFor();
    EXPECT_EQ(ClosePackets(after_matching2_stop), 1u);
}


TEST_F(ThdLifecycleTest, L7_DeactivateAndMatching2StopCloseTransportOnce) {
    const unsigned ctx = CreateContext();
    const unsigned conn = Activate(ctx);
    BbThd::SignalingMatching2Connect("RemoteHunter");
    receiver_.DrainFor();
    Establish();

    EXPECT_EQ(sig_deactivate_(ctx, conn), 0);
    EXPECT_FALSE(BbThd::SignalingMatching2Stop("RemoteHunter"));

    auto packets = receiver_.DrainFor();
    EXPECT_EQ(ClosePackets(packets), 1u);
    EXPECT_EQ(BbThd::SignalingTransportStatus("RemoteHunter"), 0);
}

TEST_F(ThdLifecycleTest, L8_TerminationAndLastSocketCloseLeaveNoOwnedState) {
    const unsigned ctx = CreateContext();
    const unsigned conn = Activate(ctx);
    ASSERT_NE(conn, 0u);
    EXPECT_EQ(BbThd::Test::P2pPortCount(), 1u);

    sig_term_();
    BbThd::Test::RunImmediate();

    // Peer-table cleanup belongs to Matching2 room teardown, not signaling termination.
    // Delayed scheduler entries are also expected here; RunImmediate only drains ready tasks.

    ASSERT_GT(p2p_socket_, 0);
    EXPECT_EQ(net_close_(p2p_socket_), 0);
    p2p_socket_ = 0;
    EXPECT_EQ(BbThd::Test::P2pPortCount(), 0u);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    ::testing::AddGlobalTestEnvironment(new ThdLifecycleEnvironment);
    return RUN_ALL_TESTS();
}
