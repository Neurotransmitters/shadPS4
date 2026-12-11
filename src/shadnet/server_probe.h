// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include "common/types.h"
#include "shadnet/client.h"

namespace ShadNet {

// Default timeout for the startup reachability probe.
static constexpr u32 SHAD_PROBE_TIMEOUT_MS = 3000;

enum class ProbeResult {
    Ok,              // reachable and protocol version matches SHAD_PROTOCOL_VERSION
    Unreachable,     // DNS failure, connect failure, or timeout
    VersionMismatch, // reachable, but ServerInfo protocol version differs from ours
    ProtocolError,   // reachable, but the ServerInfo handshake was malformed/absent
};

struct ProbeInfo {
    ProbeResult result = ProbeResult::Unreachable;
    // Protocol version reported by the server's ServerInfo packet.
    // 0 when unknown (unreachable / malformed / server sent no version field).
    u32 server_version = 0;
    std::string detail;
};

ProbeInfo ProbeServer(const std::string& host, u16 port, u32 timeout_ms = SHAD_PROBE_TIMEOUT_MS);

struct HttpProbeInfo {
    bool reachable = false;
    int status = 0;
    std::string detail;
};

HttpProbeInfo ProbeWebApi(const std::string& url, u32 timeout_ms = SHAD_PROBE_TIMEOUT_MS);

struct UdpProbeInfo {
    bool reachable = false;
    std::string detail;
};

UdpProbeInfo ProbeShadNetUdp(const std::string& host, u16 port = 31314,
                             u32 timeout_ms = SHAD_PROBE_TIMEOUT_MS);
HttpProbeInfo ProbeLocalUdpPort(u16 port);

struct ShadNetLoginProbeInfo {
    bool attempted = false;
    bool authenticated = false;
    bool credentials_valid = false;
    ShadNetState state = ShadNetState::Ok;
    std::string detail;
};

ShadNetLoginProbeInfo ProbeShadNetLogin(const std::string& host, u16 port, const std::string& npid,
                                        const std::string& password, const std::string& token = {},
                                        u32 timeout_ms = 20000);

struct ThdProbeInfo {
    HttpProbeInfo game_api;
    HttpProbeInfo game_api_20443;
    HttpProbeInfo session_api;
    HttpProbeInfo authentication;
    HttpProbeInfo session_authentication;
    bool stun_reachable = false;
    std::string stun_detail;
};

ThdProbeInfo ProbeTheHuntersDream(const std::string& token,
                                  const std::string& expected_online_id = {},
                                  u32 timeout_ms = SHAD_PROBE_TIMEOUT_MS);

} // namespace ShadNet
