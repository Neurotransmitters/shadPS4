// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "thd_test_support.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <utility>

namespace BbThd {
namespace {
std::mutex g_test_mu;
std::vector<Test::Scheduled> g_tasks;
std::map<std::uint16_t, Peer> g_peers;
std::uint32_t g_resolve_addr = 0;
std::uint16_t g_resolve_port = 0;
int g_p2p_bound = 0;
constexpr int kTestConfiguredP2pPort = 3658; // Must match Config::p2p_port default in thd_internal.h.
std::int64_t g_now_ms = 1000;
}

void Log(const char* format, ...) {
    (void)format;
}
bool Trace() { return false; }
bool SignedIn() { return true; }
std::string OnlineId() { return "LocalHunter"; }
std::string StrOf(const Json& o, const char* key, const std::string& dflt) {
    const auto it = o.find(key);
    return it != o.end() && it->is_string() ? it->get<std::string>() : dflt;
}
long long IntOf(const Json& o, const char* key, long long dflt) {
    const auto it = o.find(key);
    return it != o.end() && it->is_number_integer() ? it->get<long long>() : dflt;
}
std::string NpBase() { return "http://127.0.0.1"; }
void DispatchAfter(int delay_ms, Prio prio, std::function<void()> fn) {
    std::lock_guard lk(g_test_mu);
    g_tasks.push_back({delay_ms, prio, std::move(fn)});
}
std::int64_t NowMs() { return g_now_ms; }
int StunRttUs() { return 1000; }
void FillNpId(void* out, const char* online) {
    if (!out) return;
    std::memset(out, 0, 36);
    std::snprintf(static_cast<char*>(out), 17, "%s", online && *online ? online : "Player");
}
std::string NpIdText(const void* npid) {
    if (!npid) return {};
    char value[17]{};
    std::memcpy(value, npid, 16);
    return value;
}
void PeersClear() {
    std::lock_guard lk(g_test_mu);
    g_peers.clear();
}
void PeersUpsert(const Peer& p) {
    std::lock_guard lk(g_test_mu);
    g_peers[p.member_id] = p;
}
bool PeersGet(std::uint16_t id, Peer* out) {
    std::lock_guard lk(g_test_mu);
    const auto it = g_peers.find(id);
    if (it == g_peers.end()) return false;
    if (out) *out = it->second;
    return true;
}
bool PeersFindOnline(const std::string& id, Peer* out) {
    std::lock_guard lk(g_test_mu);
    for (const auto& entry : g_peers) {
        const Peer& peer = entry.second;
        if (peer.online_id == id) {
            if (out) *out = peer;
            return true;
        }
    }
    return false;
}
void PeersSetConn(std::uint16_t id, unsigned conn, int status) {
    std::lock_guard lk(g_test_mu);
    if (auto it = g_peers.find(id); it != g_peers.end()) {
        it->second.conn_id = conn;
        it->second.sig_status = status;
    }
}
void PeersErase(std::uint16_t id) {
    std::lock_guard lk(g_test_mu);
    g_peers.erase(id);
}
std::vector<Peer> PeersAll() {
    std::lock_guard lk(g_test_mu);
    std::vector<Peer> result;
    for (const auto& entry : g_peers) result.push_back(entry.second);
    return result;
}
int PeersFromMembers(const Json& members) {
    if (!members.is_array()) return 0;
    for (const auto& item : members) {
        Peer p;
        p.member_id = static_cast<std::uint16_t>(IntOf(item, "MemberId", 0));
        p.online_id = StrOf(item, "OnlineId", {});
        PeersUpsert(p);
    }
    return static_cast<int>(members.size());
}
Peer PeersProvisional(const std::string& id, std::uint32_t addr, std::uint16_t port) {
    Peer p;
    p.member_id = 1;
    p.online_id = id;
    p.addr = addr;
    p.port = port;
    PeersUpsert(p);
    return p;
}
bool ServerSignalingResolve(const std::string&, std::uint32_t* addr, std::uint16_t* port,
                            std::string& error) {
    std::lock_guard lk(g_test_mu);
    if (!g_resolve_addr || !g_resolve_port) {
        error = "test endpoint not configured";
        return false;
    }
    if (addr) *addr = g_resolve_addr;
    if (port) *port = g_resolve_port;
    return true;
}
bool ServerContextStart(Json&, std::string& error) { error = "unused in L4/L5"; return false; }
bool ServerCreateRoom(int, const Json&, Json&, std::string& error) { error = "unused in L4/L5"; return false; }
bool ServerJoinRoom(std::uint64_t, Json&, std::string& error) { error = "unused in L4/L5"; return false; }
bool ServerLeaveRoom(const std::string&, int, Json&, std::string&) { return true; }
int ServerHeartbeat(const std::string&, int) { return -1; }
bool ServerKickMember(const std::string&, int, int, const std::uint8_t*, std::size_t,
                      std::string& error) { error = "unused in L4/L5"; return false; }
void RoomSet(const std::string&, int) {}
void RoomClear() {}
void PollerStart(std::function<void(const Json&)>) {}
void PollerStop() {}
void SetSignalingGate() {}
void HostExtra(Json&) {}
std::string LocalAddrText() { return "127.0.0.1"; }
int P2pPort() {
    std::lock_guard lk(g_test_mu);
    const int bound = g_p2p_bound;
    return bound > 0 ? bound : kTestConfiguredP2pPort;
}
void SetP2pPortBound(int port) {
    std::lock_guard lk(g_test_mu);
    g_p2p_bound = port;
}

namespace Test {
void Reset() {
    std::lock_guard lk(g_test_mu);
    g_tasks.clear();
    g_peers.clear();
    g_resolve_addr = 0;
    g_resolve_port = 0;
    g_p2p_bound = 0;
    g_now_ms = 1000;
}
void RunImmediate() {
    for (;;) {
        std::vector<Scheduled> ready;
        {
            std::lock_guard lk(g_test_mu);
            auto it = std::stable_partition(g_tasks.begin(), g_tasks.end(),
                                            [](const Scheduled& task) { return task.delay_ms != 0; });
            ready.assign(std::make_move_iterator(it), std::make_move_iterator(g_tasks.end()));
            g_tasks.erase(it, g_tasks.end());
        }
        if (ready.empty()) return;
        std::stable_sort(ready.begin(), ready.end(), [](const Scheduled& a, const Scheduled& b) {
            return a.priority < b.priority;
        });
        for (auto& task : ready) task.fn();
    }
}
void SetResolveEndpoint(std::uint32_t addr, std::uint16_t port) {
    std::lock_guard lk(g_test_mu);
    g_resolve_addr = addr;
    g_resolve_port = port;
}
std::vector<Scheduled> Pending() {
    std::lock_guard lk(g_test_mu);
    return g_tasks;
}
} // namespace Test
} // namespace BbThd
