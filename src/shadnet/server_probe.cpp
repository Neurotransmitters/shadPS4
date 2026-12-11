// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>
#include "common/logging/log.h"
#include "core/libraries/np/thd/windows_trust.h"
#include "shadnet/client.h"
#include "shadnet/server_probe.h"

#ifdef _WIN32
#pragma comment(lib, "Ws2_32.lib")
static void ProbePlatformInit() {
    static std::once_flag once;
    std::call_once(once, [] {
        WSADATA wd{};
        WSAStartup(MAKEWORD(2, 2), &wd);
    });
}
#else
static void ProbePlatformInit() {}
#endif

namespace ShadNet {

static u32 ProbeGetLE32(const u8* p) {
    return static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8) | (static_cast<u32>(p[2]) << 16) |
           (static_cast<u32>(p[3]) << 24);
}

// recv() exactly n bytes (blocking, bounded by the socket's SO_RCVTIMEO).
static bool ProbeRecvN(ShadSocketHandle sock, u8* buf, u32 n) {
    u32 got = 0;
    while (got < n) {
        const int r =
            ::recv(sock, reinterpret_cast<char*>(buf) + got, static_cast<int>(n - got), 0);
        if (r <= 0)
            return false;
        got += static_cast<u32>(r);
    }
    return true;
}

ProbeInfo ProbeServer(const std::string& host, u16 port, u32 timeout_ms) {
    ProbeInfo info{};

    if (host.empty()) {
        info.detail = "shadNet server address is empty";
        LOG_WARNING(ShadNet, "probe skipped: empty shadNet host");
        return info; // Unreachable
    }

    ProbePlatformInit();

    struct addrinfo hints{}, *res_list = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    const int dns_error =
        ::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res_list);
    if (dns_error != 0 || !res_list) {
#ifdef _WIN32
        info.detail = "DNS resolution failed (Winsock code " + std::to_string(dns_error) + ")";
#else
        info.detail = std::string("DNS resolution failed: ") + gai_strerror(dns_error);
#endif
        LOG_WARNING(ShadNet, "probe: DNS resolution failed for '{}': {}", host, info.detail);
        return info; // Unreachable
    }

    ShadSocketHandle sock = ::socket(res_list->ai_family, SOCK_STREAM, IPPROTO_TCP);
    if (sock == SHAD_INVALID_SOCK) {
#ifdef _WIN32
        info.detail = "socket() failed (Winsock code " + std::to_string(WSAGetLastError()) + ")";
#else
        info.detail = "socket() failed (errno " + std::to_string(errno) + ")";
#endif
        ::freeaddrinfo(res_list);
        return info; // Unreachable
    }

#ifdef _WIN32
    {
        u_long nb = 1;
        ::ioctlsocket(sock, FIONBIO, &nb);
    }
#else
    {
        int fl = ::fcntl(sock, F_GETFL, 0);
        ::fcntl(sock, F_SETFL, fl | O_NONBLOCK);
    }
#endif

    const int cr = ::connect(sock, res_list->ai_addr, static_cast<int>(res_list->ai_addrlen));
    ::freeaddrinfo(res_list);

    bool connected = (cr == 0);
    bool connect_timed_out = false;
    int connect_error = 0;
#ifdef _WIN32
    const int initial_connect_error = cr < 0 ? WSAGetLastError() : 0;
    const bool in_progress = (cr < 0 && initial_connect_error == WSAEWOULDBLOCK);
#else
    const int initial_connect_error = cr < 0 ? errno : 0;
    const bool in_progress = (cr < 0 && initial_connect_error == EINPROGRESS);
#endif
    if (cr == 0 || in_progress) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(sock, &wfds);
        struct timeval tv{};
        tv.tv_sec = static_cast<decltype(tv.tv_sec)>(timeout_ms / 1000);
        tv.tv_usec = static_cast<decltype(tv.tv_usec)>((timeout_ms % 1000) * 1000);
        const int selected = ::select(static_cast<int>(sock) + 1, nullptr, &wfds, nullptr, &tv);
        if (selected > 0) {
            socklen_t len = sizeof(connect_error);
            if (::getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&connect_error),
                             &len) == 0) {
                connected = (connect_error == 0);
            } else {
#ifdef _WIN32
                connect_error = WSAGetLastError();
#else
                connect_error = errno;
#endif
            }
        } else if (selected == 0) {
            connect_timed_out = true;
        } else {
#ifdef _WIN32
            connect_error = WSAGetLastError();
#else
            connect_error = errno;
#endif
        }
    } else {
        connect_error = initial_connect_error;
    }

    if (!connected) {
        if (connect_timed_out) {
            info.detail = "TCP connection timed out after " + std::to_string(timeout_ms) + " ms";
        } else {
            info.detail = "TCP connect failed (socket error " + std::to_string(connect_error) + ")";
        }
        SHAD_CLOSE(sock);
        LOG_WARNING(ShadNet, "probe: {}:{} {}", host, port, info.detail);
        return info; // Unreachable
    }

    // Restore blocking mode and apply a receive timeout for the ServerInfo read.
#ifdef _WIN32
    {
        u_long nb = 0;
        ::ioctlsocket(sock, FIONBIO, &nb);
    }
    DWORD so_rcv = static_cast<DWORD>(timeout_ms);
#else
    {
        int fl = ::fcntl(sock, F_GETFL, 0);
        ::fcntl(sock, F_SETFL, fl & ~O_NONBLOCK);
    }
    struct timeval so_rcv{};
    so_rcv.tv_sec = static_cast<decltype(so_rcv.tv_sec)>(timeout_ms / 1000);
    so_rcv.tv_usec = static_cast<decltype(so_rcv.tv_usec)>((timeout_ms % 1000) * 1000);
#endif
    ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&so_rcv),
                 sizeof(so_rcv));

    info.result = ProbeResult::ProtocolError;

    u8 hdr[SHAD_HEADER_SIZE];
    if (!ProbeRecvN(sock, hdr, SHAD_HEADER_SIZE)) {
        SHAD_CLOSE(sock);
        info.detail = "TCP connected, but no ServerInfo header was received before timeout";
        LOG_WARNING(ShadNet, "probe: {}:{} {}", host, port, info.detail);
        return info;
    }
    if (static_cast<PacketType>(hdr[0]) != PacketType::ServerInfo) {
        SHAD_CLOSE(sock);
        info.detail =
            "Server sent packet type " + std::to_string(hdr[0]) + " instead of ServerInfo";
        LOG_WARNING(ShadNet, "probe: {}:{} {}", host, port, info.detail);
        return info;
    }

    const u32 total_sz = ProbeGetLE32(hdr + 3);
    if (total_sz < SHAD_HEADER_SIZE || total_sz > SHAD_MAX_PACKET_SIZE) {
        SHAD_CLOSE(sock);
        info.detail =
            "Server sent corrupt ServerInfo packet (size " + std::to_string(total_sz) + ")";
        LOG_WARNING(ShadNet, "probe: {}:{} {}", host, port, info.detail);
        return info;
    }
    const u32 payload_sz = total_sz - SHAD_HEADER_SIZE;
    std::vector<u8> payload(payload_sz);
    if (payload_sz > 0 && !ProbeRecvN(sock, payload.data(), payload_sz)) {
        SHAD_CLOSE(sock);
        info.detail = "ServerInfo payload was incomplete or timed out";
        LOG_WARNING(ShadNet, "probe: {}:{} {}", host, port, info.detail);
        return info;
    }
    SHAD_CLOSE(sock);

    if (payload_sz < 4) {
        info.result = ProbeResult::Ok;
        info.detail = "ServerInfo received; server did not include a protocol version";
        LOG_INFO(ShadNet, "probe: server {}:{} is reachable (no version field in ServerInfo)", host,
                 port);
        return info;
    }

    info.server_version = ProbeGetLE32(payload.data());
    if (info.server_version != SHAD_PROTOCOL_VERSION) {
        info.result = ProbeResult::VersionMismatch;
        info.detail = "Protocol version mismatch: server v" + std::to_string(info.server_version) +
                      ", emulator v" + std::to_string(SHAD_PROTOCOL_VERSION);
        LOG_WARNING(ShadNet, "probe: server {}:{} protocol version mismatch (server v{}, ours v{})",
                    host, port, info.server_version, SHAD_PROTOCOL_VERSION);
        return info;
    }

    info.result = ProbeResult::Ok;
    info.detail =
        "ServerInfo handshake succeeded (protocol v" + std::to_string(info.server_version) + ")";
    LOG_INFO(ShadNet, "probe: server {}:{} is reachable (protocol v{})", host, port,
             info.server_version);
    return info;
}

UdpProbeInfo ProbeShadNetUdp(const std::string& host, u16 port, u32 timeout_ms) {
    UdpProbeInfo info;
    if (host.empty()) {
        info.detail = "shadNet UDP host is empty";
        return info;
    }

    ProbePlatformInit();
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* addresses = nullptr;
    const int dns = ::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &addresses);
    if (dns != 0 || !addresses) {
#ifdef _WIN32
        info.detail =
            "shadNet UDP DNS resolution failed (Winsock code " + std::to_string(dns) + ")";
#else
        info.detail = std::string("shadNet UDP DNS resolution failed: ") + gai_strerror(dns);
#endif
        return info;
    }

    ShadSocketHandle sock = ::socket(addresses->ai_family, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == SHAD_INVALID_SOCK) {
        info.detail = "shadNet UDP socket creation failed";
        ::freeaddrinfo(addresses);
        return info;
    }
#ifdef _WIN32
    DWORD receive_timeout = timeout_ms;
#else
    timeval receive_timeout{};
    receive_timeout.tv_sec = static_cast<decltype(receive_timeout.tv_sec)>(timeout_ms / 1000);
    receive_timeout.tv_usec =
        static_cast<decltype(receive_timeout.tv_usec)>((timeout_ms % 1000) * 1000);
#endif
    ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&receive_timeout),
                 sizeof(receive_timeout));

    // shadNet's Matching2/STUN frame: six-byte PS4 signaling header, command 0x01,
    // a 16-byte NPID field, then the local IPv4 address. A synthetic probe ID avoids
    // changing the selected player's public UDP endpoint on the server.
    std::array<u8, 27> request{};
    request[0] = 0xFF;
    request[1] = 0x83;
    request[2] = 0xFF;
    request[3] = 0xFF;
    request[4] = 0xFF;
    request[5] = 0xFF;
    request[6] = 0x01;
    constexpr std::string_view probe_id = "MAJKA_PROBE";
    std::copy(probe_id.begin(), probe_id.end(), request.begin() + 7);

    const int connected =
        ::connect(sock, addresses->ai_addr, static_cast<int>(addresses->ai_addrlen));
    ::freeaddrinfo(addresses);
    if (connected != 0) {
        info.detail = "shadNet UDP connect failed";
        SHAD_CLOSE(sock);
        return info;
    }
    const int sent = ::send(sock, reinterpret_cast<const char*>(request.data()),
                            static_cast<int>(request.size()), 0);
    if (sent != static_cast<int>(request.size())) {
        info.detail = "shadNet UDP matching/STUN request could not be sent";
        SHAD_CLOSE(sock);
        return info;
    }

    std::array<u8, 64> response{};
    const int received = ::recv(sock, reinterpret_cast<char*>(response.data()),
                                static_cast<int>(response.size()), 0);
    SHAD_CLOSE(sock);
    if (received < 12) {
        info.detail = "No shadNet matching/STUN UDP response before timeout";
        return info;
    }
    const u16 observed_port =
        static_cast<u16>((static_cast<u16>(response[10]) << 8) | response[11]);
    const bool observed_ip_valid =
        response[6] != 0 || response[7] != 0 || response[8] != 0 || response[9] != 0;
    const bool valid = response[0] == 0xFF && response[1] == 0x83 && response[2] == 0xFF &&
                       response[3] == 0xFF && response[4] == 0xFF && response[5] == 0xFF &&
                       observed_ip_valid && observed_port != 0;
    if (!valid) {
        info.detail = "shadNet UDP service replied, but its mapped IPv4 endpoint was invalid";
        return info;
    }
    info.reachable = true;
    info.detail = "Matching/STUN response received; server observed " +
                  std::to_string(response[6]) + "." + std::to_string(response[7]) + "." +
                  std::to_string(response[8]) + "." + std::to_string(response[9]) + ":" +
                  std::to_string(observed_port);
    return info;
}

HttpProbeInfo ProbeLocalUdpPort(u16 port) {
    HttpProbeInfo info;
    ProbePlatformInit();
    ShadSocketHandle sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == SHAD_INVALID_SOCK) {
        info.detail = "UDP socket creation failed";
        return info;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);
    if (::bind(sock, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
#ifdef _WIN32
        info.detail =
            "UDP port bind failed (Winsock code " + std::to_string(WSAGetLastError()) + ")";
#else
        info.detail = "UDP port bind failed (errno " + std::to_string(errno) + ")";
#endif
        SHAD_CLOSE(sock);
        return info;
    }
    sockaddr_in bound{};
#ifdef _WIN32
    int bound_size = sizeof(bound);
#else
    socklen_t bound_size = sizeof(bound);
#endif
    if (::getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &bound_size) == 0)
        info.status = ntohs(bound.sin_port);
    else
        info.status = port;
    info.reachable = true;
    info.detail = "UDP port " + std::to_string(info.status) + " is available locally";
    SHAD_CLOSE(sock);
    return info;
}

HttpProbeInfo ProbeWebApi(const std::string& url, u32 timeout_ms) {
    ProbePlatformInit();
    HttpProbeInfo info;
    if (url.empty()) {
        info.detail = "WebAPI URL is empty";
        return info;
    }
    try {
        httplib::Client client(url);
        BbThd::WindowsTrust::Apply(client, url);
        client.set_connection_timeout(std::chrono::milliseconds(timeout_ms));
        client.set_read_timeout(std::chrono::milliseconds(timeout_ms));
        client.set_write_timeout(std::chrono::milliseconds(timeout_ms));
        client.set_keep_alive(false);
        client.set_follow_location(false);
        const auto response = client.Get("/");
        if (!response) {
            info.detail = "HTTP request failed: " + httplib::to_string(response.error());
            return info;
        }
        info.status = response->status;
        info.reachable = true; // A 401/404 still proves the WebAPI HTTP listener answered.
        info.detail = "HTTP listener answered with status " + std::to_string(info.status);
    } catch (const std::exception& e) {
        info.detail = std::string("HTTP probe failed: ") + e.what();
    }
    return info;
}

ShadNetLoginProbeInfo ProbeShadNetLogin(const std::string& host, u16 port, const std::string& npid,
                                        const std::string& password, const std::string& token,
                                        u32 timeout_ms) {
    ShadNetLoginProbeInfo info;
    if (host.empty() || npid.empty() || password.empty()) {
        info.detail = "NPID or password is empty; account login was not attempted";
        return info;
    }

    info.attempted = true;
    ShadNetClient client;
    client.Start(host, port, npid, password, token, "CUSA03173", "Bloodborne", false);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (client.IsAuthenticated() && !client.GetBearerToken().empty()) {
            info.authenticated = true;
            info.credentials_valid = true;
            info.state = ShadNetState::Ok;
            info.detail = "Account login accepted and bearer token received";
            client.Stop();
            return info;
        }

        info.state = client.GetState();
        if (info.state != ShadNetState::Ok)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    if (info.state == ShadNetState::FailureAlreadyIn) {
        info.credentials_valid = true;
        info.detail = "NPID/password accepted; account is already logged in elsewhere";
    } else if (info.state == ShadNetState::Ok) {
        info.detail = client.IsAuthenticated()
                          ? "Login was accepted, but the bearer-token response did not arrive"
                          : "Timed out waiting for the shadNet login reply";
    } else {
        switch (info.state) {
        case ShadNetState::FailureInput:
            info.detail = "Login input was rejected";
            break;
        case ShadNetState::FailureResolve:
            info.detail = "shadNet hostname could not be resolved";
            break;
        case ShadNetState::FailureConnect:
            info.detail = "shadNet TCP connection failed";
            break;
        case ShadNetState::FailureServerInfo:
            info.detail = "shadNet ServerInfo handshake failed";
            break;
        case ShadNetState::FailureAuth:
            info.detail = "shadNet rejected the account credentials";
            break;
        case ShadNetState::FailureAlreadyIn:
            info.detail = "This account is already logged in";
            break;
        case ShadNetState::FailureUsername:
            info.detail = "shadNet rejected the NPID";
            break;
        case ShadNetState::FailurePassword:
            info.detail = "shadNet rejected the password";
            break;
        case ShadNetState::FailureToken:
            info.detail = "shadNet rejected the account token";
            break;
        case ShadNetState::FailureProtocol:
            info.detail = "shadNet protocol or client version was rejected";
            break;
        case ShadNetState::FailureOther:
            info.detail = "shadNet login failed for an unspecified reason";
            break;
        case ShadNetState::Ok:
            break;
        }
    }
    client.Stop();
    return info;
}

namespace {
std::string DecodeBase64(std::string_view input) {
    constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::array<int, 256> values{};
    values.fill(-1);
    for (std::size_t i = 0; i < alphabet.size(); ++i)
        values[static_cast<unsigned char>(alphabet[i])] = static_cast<int>(i);

    std::string output;
    std::uint32_t value = 0;
    int bits = -8;
    for (const unsigned char c : input) {
        if (c == '=')
            break;
        if (std::isspace(c))
            continue;
        const int digit = values[c];
        if (digit < 0)
            return {};
        value = (value << 6) | static_cast<std::uint32_t>(digit);
        bits += 6;
        if (bits >= 0) {
            output.push_back(static_cast<char>((value >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return output;
}

HttpProbeInfo ProbeThdGameApi(const std::string& url, u32 timeout_ms) {
    ProbePlatformInit();
    HttpProbeInfo info;
    try {
        httplib::Client client(url);
        BbThd::WindowsTrust::Apply(client, url);
        client.set_connection_timeout(std::chrono::milliseconds(timeout_ms));
        client.set_read_timeout(std::chrono::milliseconds(timeout_ms));
        client.set_write_timeout(std::chrono::milliseconds(timeout_ms));
        client.set_keep_alive(false);
        client.set_follow_location(false);
        const auto response = client.Get("/bb-eu/ss.info");
        if (!response) {
            info.detail = "Game API request failed: " + httplib::to_string(response.error());
            return info;
        }
        info.status = response->status;
        if (response->status != 200) {
            info.detail = "Game API returned HTTP " + std::to_string(response->status);
            return info;
        }
        const std::string xml = DecodeBase64(response->body);
        if (xml.find("<api_") == std::string::npos) {
            info.detail = "HTTP 200, but the response is not a valid Bloodborne ss.info document";
            return info;
        }
        info.reachable = true;
        info.detail = "Valid Bloodborne ss.info received over HTTPS";
    } catch (const std::exception& e) {
        info.detail = std::string("Game API probe failed: ") + e.what();
    }
    return info;
}

HttpProbeInfo ProbeThdHttps(const std::string& url, const std::string& path, u32 timeout_ms) {
    ProbePlatformInit();
    HttpProbeInfo info;
    try {
        httplib::Client client(url);
        BbThd::WindowsTrust::Apply(client, url);
        client.set_connection_timeout(std::chrono::milliseconds(timeout_ms));
        client.set_read_timeout(std::chrono::milliseconds(timeout_ms));
        client.set_write_timeout(std::chrono::milliseconds(timeout_ms));
        client.set_keep_alive(false);
        client.set_follow_location(false);
        const auto response = client.Get(path);
        if (!response) {
            info.detail = "HTTPS request failed: " + httplib::to_string(response.error());
            return info;
        }
        info.status = response->status;
        info.reachable = true;
        info.detail = "HTTPS listener answered with status " + std::to_string(info.status);
    } catch (const std::exception& e) {
        info.detail = std::string("HTTPS probe failed: ") + e.what();
    }
    return info;
}

bool ProbeThdStun(std::string& detail, u32 timeout_ms) {
    ProbePlatformInit();
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* addresses = nullptr;
    const int dns = ::getaddrinfo("thehuntersdream.com", "3478", &hints, &addresses);
    if (dns != 0 || !addresses) {
#ifdef _WIN32
        detail = "STUN DNS resolution failed (Winsock code " + std::to_string(dns) + ")";
#else
        detail = std::string("STUN DNS resolution failed: ") + gai_strerror(dns);
#endif
        return false;
    }
    ShadSocketHandle sock = ::socket(addresses->ai_family, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == SHAD_INVALID_SOCK) {
        detail = "STUN UDP socket creation failed";
        ::freeaddrinfo(addresses);
        return false;
    }
#ifdef _WIN32
    DWORD receive_timeout = timeout_ms;
#else
    timeval receive_timeout{};
    receive_timeout.tv_sec = static_cast<decltype(receive_timeout.tv_sec)>(timeout_ms / 1000);
    receive_timeout.tv_usec =
        static_cast<decltype(receive_timeout.tv_usec)>((timeout_ms % 1000) * 1000);
#endif
    ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&receive_timeout),
                 sizeof(receive_timeout));

    // Match the THD client: STUN Binding Request plus BBHOST-HELLO ("bbr1", zero relay token).
    // The server may return a BBHOST-RELAY attribute alongside the mapped endpoint.
    std::array<u8, 36> request{};
    request[1] = 0x01;
    request[3] = 0x10;
    request[4] = 0x21;
    request[5] = 0x12;
    request[6] = 0xA4;
    request[7] = 0x42;
    std::random_device random;
    for (std::size_t i = 8; i < 20; ++i)
        request[i] = static_cast<u8>(random());
    request[20] = 0x81;
    request[21] = 0x00;
    request[23] = 0x0C;
    std::memcpy(request.data() + 24, "bbr1", 4);

    const int sent = ::sendto(sock, reinterpret_cast<const char*>(request.data()),
                              static_cast<int>(request.size()), 0, addresses->ai_addr,
                              static_cast<int>(addresses->ai_addrlen));
    ::freeaddrinfo(addresses);
    if (sent != static_cast<int>(request.size())) {
        detail = "STUN Binding Request with BBHOST-HELLO could not be sent";
        SHAD_CLOSE(sock);
        return false;
    }

    std::array<u8, 512> response{};
    sockaddr_storage peer{};
#ifdef _WIN32
    int peer_size = sizeof(peer);
#else
    socklen_t peer_size = sizeof(peer);
#endif
    const int received = ::recvfrom(sock, reinterpret_cast<char*>(response.data()),
                                    static_cast<int>(response.size()), 0,
                                    reinterpret_cast<sockaddr*>(&peer), &peer_size);
    SHAD_CLOSE(sock);
    if (received < 20) {
        detail = "No STUN response before timeout";
        return false;
    }

    const auto read_u16 = [](const u8* value) {
        return static_cast<u16>((static_cast<u16>(value[0]) << 8) | value[1]);
    };
    const u16 message_length = read_u16(response.data() + 2);
    const std::size_t message_end = 20 + message_length;
    const bool valid_header =
        response[0] == 0x01 && response[1] == 0x01 &&
        std::equal(request.begin() + 8, request.begin() + 20, response.begin() + 8) &&
        message_end <= static_cast<std::size_t>(received);
    if (!valid_header) {
        detail = "STUN server replied with an invalid Binding Response";
        return false;
    }

    bool mapped_endpoint = false;
    bool relay_available = false;
    for (std::size_t offset = 20; offset + 4 <= message_end;) {
        const u16 attribute_type = read_u16(response.data() + offset);
        const u16 attribute_length = read_u16(response.data() + offset + 2);
        const std::size_t value_offset = offset + 4;
        if (value_offset + attribute_length > message_end)
            break;
        const u8* value = response.data() + value_offset;
        if ((attribute_type == 0x0001 || attribute_type == 0x0020 || attribute_type == 0x8020) &&
            attribute_length >= 8 && value[1] == 0x01) {
            mapped_endpoint = true;
        } else if (attribute_type == 0x8101 && attribute_length >= 20 &&
                   std::memcmp(value, "bbr1", 4) == 0) {
            relay_available = true;
        }
        offset += 4 + ((attribute_length + 3u) & ~std::size_t{3});
    }

    if (!mapped_endpoint) {
        detail = "STUN response received without a mapped IPv4 endpoint";
        return false;
    }
    detail = relay_available ? "STUN mapped endpoint received; THD BBHOST relay allocation offered"
                             : "STUN mapped endpoint received; no THD relay allocation offered";
    return true;
}
} // namespace

static std::string NormalizeThdOnlineId(std::string value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())))
        value.erase(value.begin());
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())))
        value.pop_back();
    if (value.size() > 16)
        value.resize(16);
    return value;
}

static bool ThdOnlineIdMatches(const std::string& expected, const std::string& actual) {
    if (expected.empty())
        return true;
    return expected.size() == actual.size() &&
           std::equal(
               expected.begin(), expected.end(), actual.begin(),
               [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); });
}

ThdProbeInfo ProbeTheHuntersDream(const std::string& token, const std::string& expected_online_id,
                                  u32 timeout_ms) {
    ProbePlatformInit();
    ThdProbeInfo info;
    info.game_api = ProbeThdGameApi("https://thehuntersdream.com", timeout_ms);
    info.game_api_20443 =
        ProbeThdGameApi("https://thehuntersdream.com:20443", timeout_ms);
    info.authentication = ProbeThdHttps("https://thehuntersdream.com", "/", timeout_ms);
    info.session_api = ProbeThdHttps("https://thehuntersdream.com:18671", "/", timeout_ms);
    info.stun_reachable = ProbeThdStun(info.stun_detail, timeout_ms);

    const std::string online_id = NormalizeThdOnlineId(expected_online_id);
    if (token.empty() || online_id.empty()) {
        info.session_authentication.detail =
            "THD Online ID or token is empty; session authentication was not attempted";
        return info;
    }

    try {
        httplib::Client client("https://thehuntersdream.com:18671");
        BbThd::WindowsTrust::Apply(client, "https://thehuntersdream.com:18671");
        client.set_connection_timeout(std::chrono::milliseconds(timeout_ms));
        client.set_read_timeout(std::chrono::milliseconds(timeout_ms));
        client.set_write_timeout(std::chrono::milliseconds(timeout_ms));
        client.set_keep_alive(false);
        client.set_follow_location(false);

        std::string client_version = "BloodBorneButPc";
        if (const char* configured = std::getenv("BB_CLIENT_VERSION");
            configured && configured[0] != '\\0') {
            client_version = configured;
        }
        std::replace(client_version.begin(), client_version.end(), ' ', '/');
        const char* configured_ruleset = std::getenv("BB_THD_RULESET");
        const std::string ruleset =
            configured_ruleset && configured_ruleset[0] != '\\0' ? configured_ruleset : "vanilla";
        const httplib::Headers headers{{"Accept", "application/json"},
                                       {"User-Agent", client_version},
                                       {"X-BBHost-Ruleset", ruleset},
                                       {"X-BB-Token", token}};
        const nlohmann::json body = {
            {"OnlineId", online_id}, {"Cursor", 0}, {"Categories", {"matching2"}}};
        const auto response =
            client.Post("/np/events/poll", headers, body.dump(), "application/json");
        if (!response) {
            info.session_authentication.detail = "THD session authentication request failed: " +
                                                 httplib::to_string(response.error());
            return info;
        }
        info.session_authentication.status = response->status;
        if (response->status == 401) {
            const auto json = nlohmann::json::parse(response->body, nullptr, false);
            const std::string reason =
                json.is_object() ? json.value("Message", std::string{}) : std::string{};
            info.session_authentication.detail = "THD refused this client/session (HTTP 401)" +
                                                 (reason.empty() ? std::string{} : ": " + reason);
            return info;
        }
        if (response->status < 200 || response->status >= 300) {
            info.session_authentication.detail =
                "THD session service returned HTTP " + std::to_string(response->status);
            return info;
        }
        const auto json = nlohmann::json::parse(response->body, nullptr, false);
        if (!json.is_object()) {
            info.session_authentication.detail =
                "THD session service answered, but did not return a valid JSON event-poll reply";
            return info;
        }
        info.session_authentication.reachable = true;
        info.session_authentication.detail =
            "THD accepted X-BB-Token for Online ID " + online_id + " through /np/events/poll";
    } catch (const std::exception& e) {
        info.session_authentication.detail =
            std::string("THD session authentication probe failed: ") + e.what();
    }
    return info;
}

} // namespace ShadNet
