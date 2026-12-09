// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: droogie
// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// The Hunter's Dream backend: sceNpSignaling over the peer table, and the NP manager, auth,
// lookup, score and WebAPI imports answered here (The Hunter's Dream has no PSN behind it).
// Adapted from droogie/bbhost src/hle/np_signaling.cpp and src/hle/system.cpp (566184a).
#include "thd_internal.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "core/libraries/libs.h"

namespace BbThd {
namespace {

// ---- sceNpSignaling and the shared per-peer transport
// -------------------------------------------------------------------------------

constexpr int kSigErrInvalidArg = static_cast<int>(0x80550003);
constexpr int kSigErrConnNotFound = static_cast<int>(0x8055270E);
constexpr int kSigErrTerminatedByPeer = static_cast<int>(0x80552710);
constexpr int kSigErrTimeout = static_cast<int>(0x80552711);
constexpr int kSigErrTerminatedByMyself = static_cast<int>(0x80552718);
constexpr int kM2ErrTimeout = static_cast<int>(0x80550E11);
constexpr int kM2ErrTerminatedByPeer = static_cast<int>(0x80550E10);
constexpr int kM2ErrTerminatedByMyself = static_cast<int>(0x80550E18);
constexpr std::uint16_t kEvDead = 0x00, kEvEstablished = 0x01, kEvPeerActivated = 0x0a,
                        kEvPeerDeactivated = 0x0b, kEvActive = 0x0c;
constexpr std::size_t kSignalIdLen = 16;
constexpr std::size_t kSignalFromAt = 6, kSignalToAt = 22, kSignalNonceAt = 38;
constexpr int kSignalStepMs = 500, kSignalTimeoutMs = 30000, kM2EstablishDelayMs = 1000;

enum class SignalKind : std::uint8_t {
    ActivationRequest = 0x01,
    ActivationAck = 0x02,
    Close = 0x03,
    Established = 0x04,
    Offer = 0x11,
    Accept = 0x12,
    Check = 0x13,
    CheckAck = 0x14
};
enum class SignalReason : std::uint8_t { Deactivate = 1, Terminate = 2 };
enum class TransportState {
    Inactive,
    SendingOffer,
    WaitOffer,
    SendingAccept,
    WaitAccept,
    ConnCheck,
    Established
};

struct SigCtx {
    void* cb = nullptr;
    void* arg = nullptr;
};
struct Conn {
    unsigned ctx = 0;
    std::string online_id;
    std::uint16_t member_id = 0;
    bool locally_activated = false;
    bool peer_activated = false;
    bool established_fired = false;
    bool active_fired = false;
    bool peer_activated_fired = false;
    bool dead = false;
    bool start_handshake = false;
    int resolve_waited_ms = 0;
    std::uint64_t epoch = 1;
};
struct Transport {
    std::string online_id;
    std::uint16_t member_id = 0;
    std::uint32_t addr = 0; // network order
    std::uint16_t port = 0; // host order
    TransportState state = TransportState::SendingOffer;
    bool peer_activated = false;
    bool peer_established = false;
    bool established_fired = false;
    bool stepping = false;
    bool matching2_active = false;
    int waited_ms = 0;
    std::uint64_t epoch = 1;
};
std::mutex g_sig_mu;
std::map<unsigned, SigCtx> g_sig_ctx;
std::map<unsigned, Conn> g_conn;
std::map<std::string, Transport> g_transports;
std::map<std::string, std::uint64_t> g_transport_epoch_history;
unsigned g_next_sig_ctx = 1;
unsigned g_next_conn = 1;
std::uint64_t g_next_transport_epoch = 1;

std::uint64_t sig_now_us() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}
int transport_status(const Transport& t) {
    return t.state == TransportState::Established ? 2 : t.state == TransportState::Inactive ? 0 : 1;
}
Transport* find_transport_locked(const std::string& online) {
    const auto it = g_transports.find(online);
    return it == g_transports.end() ? nullptr : &it->second;
}
unsigned find_conn_locked(const std::string& online, unsigned ctx = 0) {
    for (const auto& [id, c] : g_conn) {
        if (!c.dead && c.online_id == online && (!ctx || c.ctx == ctx))
            return id;
    }
    return 0;
}
Transport& ensure_transport_locked(const std::string& online, std::uint32_t addr = 0,
                                   std::uint16_t port = 0) {
    auto [it, inserted] = g_transports.try_emplace(online);
    Transport& t = it->second;
    if (inserted) {
        t.online_id = online;
        t.epoch = g_next_transport_epoch++;
        if (g_next_transport_epoch == 0)
            g_next_transport_epoch = 1;
        g_transport_epoch_history[online] = t.epoch;
    }
    if (addr && port) {
        t.addr = addr;
        t.port = port;
    }
    Peer p;
    if (PeersFindOnline(online, &p)) {
        t.member_id = p.member_id;
        if (!t.addr && p.addr && p.port) {
            t.addr = p.addr;
            t.port = p.port;
        }
    }
    return t;
}
void refresh_transport_locked(Transport& t) {
    Peer p;
    if (t.member_id && PeersGet(t.member_id, &p) && p.addr && p.port) {
        t.addr = p.addr;
        t.port = p.port;
    }
}
void send_control_locked(Transport& t, SignalKind kind,
                         SignalReason reason = SignalReason::Deactivate, std::uint64_t nonce = 0) {
    refresh_transport_locked(t);
    if (!t.addr || !t.port)
        return;
    std::uint8_t packet[kBbhostSignalPacketLen]{};
    std::memcpy(packet, kBbhostSignalMagic, sizeof(kBbhostSignalMagic));
    packet[4] = static_cast<std::uint8_t>(kind);
    packet[5] = static_cast<std::uint8_t>(reason);
    const std::string me = OnlineId();
    std::memcpy(packet + kSignalFromAt, me.data(), std::min(me.size(), kSignalIdLen));
    std::memcpy(packet + kSignalToAt, t.online_id.data(),
                std::min(t.online_id.size(), kSignalIdLen));
    std::memcpy(packet + kSignalNonceAt, &nonce, sizeof(nonce));
    if (!P2pSignalSendTo(t.addr, t.port, packet, sizeof(packet)))
        Log("np: signaling TX to %s failed", t.online_id.c_str());
}
void set_transport_peer_status_locked(const std::string& online, int status) {
    for (const auto& [id, c] : g_conn) {
        if (!c.dead && c.online_id == online && c.locally_activated && c.member_id)
            PeersSetConn(c.member_id, id, status);
    }
}
void sig_fire(unsigned ctx, unsigned conn, std::uint16_t event, int error,
              std::uint64_t epoch = 0) {
    SigCtx callback;
    {
        std::lock_guard lk(g_sig_mu);
        const auto ci = g_sig_ctx.find(ctx);
        if (ci == g_sig_ctx.end() || !ci->second.cb)
            return;
        const auto connection = g_conn.find(conn);
        if (connection != g_conn.end() && epoch && connection->second.epoch != epoch)
            return;
        if (event != kEvDead && (connection == g_conn.end() || connection->second.dead))
            return;
        callback = ci->second;
    }
    if (Trace())
        Log("np: NpSignaling event 0x%x conn %u error 0x%x", event, conn,
            static_cast<unsigned>(error));
    CallGuest(callback.cb, static_cast<std::int64_t>(ctx), static_cast<std::int64_t>(conn),
              static_cast<std::int64_t>(event), static_cast<std::int64_t>(error), callback.arg);
}
void queue_sig_event(unsigned ctx, unsigned conn, std::uint16_t event, int error,
                     std::uint64_t epoch) {
    DispatchAfter(0, Prio::Signaling,
                  [ctx, conn, event, error, epoch] { sig_fire(ctx, conn, event, error, epoch); });
}
void send_handshake_locked(Transport& t) {
    SignalKind kind = SignalKind::Offer;
    std::uint64_t nonce = 0;
    switch (t.state) {
    case TransportState::SendingAccept:
        kind = SignalKind::Accept;
        break;
    case TransportState::ConnCheck:
        kind = SignalKind::Check;
        nonce = sig_now_us();
        break;
    case TransportState::Established:
        return;
    case TransportState::WaitOffer:
    case TransportState::Inactive:
        t.state = TransportState::SendingOffer;
        [[fallthrough]];
    default:
        kind = SignalKind::Offer;
        break;
    }
    send_control_locked(t, kind, SignalReason::Deactivate, nonce);
}
void signal_step(const std::string& online, std::uint64_t epoch);
void start_stepping_locked(Transport& t) {
    if (t.stepping)
        return;
    t.stepping = true;
    const std::string online = t.online_id;
    const std::uint64_t epoch = t.epoch;
    DispatchAfter(kSignalStepMs, Prio::Signaling, [online, epoch] { signal_step(online, epoch); });
}
void matching2_up_later(const std::string& online, std::uint64_t epoch) {
    DispatchAfter(kM2EstablishDelayMs, Prio::Signaling,
                  [online, epoch] { Matching2TransportUp(online, epoch); });
}
void establish_locked(Transport& t, bool peer_activated_hint) {
    if (peer_activated_hint)
        t.peer_activated = true;
    if (!t.established_fired) {
        t.state = TransportState::Established;
        t.established_fired = true;
        send_control_locked(t, SignalKind::Established);
        set_transport_peer_status_locked(t.online_id, 2);
        if (t.matching2_active)
            matching2_up_later(t.online_id, t.epoch);
    }
    for (auto& [id, c] : g_conn) {
        if (c.dead || c.online_id != t.online_id)
            continue;
        if (c.peer_activated && !c.locally_activated && !c.peer_activated_fired) {
            c.peer_activated_fired = true;
            queue_sig_event(c.ctx, id, kEvPeerActivated, 0, c.epoch);
        }
        if (c.locally_activated && !c.established_fired) {
            c.established_fired = true;
            queue_sig_event(c.ctx, id, kEvEstablished, 0, c.epoch);
        }
        if (c.locally_activated && c.peer_activated && !c.active_fired) {
            c.active_fired = true;
            queue_sig_event(c.ctx, id, kEvActive, 0, c.epoch);
        }
    }
}
bool has_live_connections_locked(const std::string& online) {
    for (const auto& [id, c] : g_conn)
        if (!c.dead && c.online_id == online)
            return true;
    return false;
}
void close_transport_locked(const std::string& online, int error, bool send_close,
                            bool notify_matching2) {
    auto ti = g_transports.find(online);
    if (ti == g_transports.end())
        return;
    Transport& t = ti->second;
    const bool was_up = t.state == TransportState::Established;
    if (send_close && was_up)
        send_control_locked(t, SignalKind::Close, SignalReason::Deactivate);
    t.state = TransportState::Inactive;
    ++t.epoch;
    g_transport_epoch_history[online] = t.epoch;
    const std::uint64_t closing_epoch = t.epoch;
    for (auto& [id, c] : g_conn) {
        if (c.dead || c.online_id != online)
            continue;
        c.dead = true;
        ++c.epoch;
        if (c.member_id)
            PeersSetConn(c.member_id, id, 0);
        queue_sig_event(c.ctx, id, kEvDead, error, c.epoch);
    }
    const bool notify = notify_matching2 && t.matching2_active;
    g_transports.erase(ti);
    if (notify)
        DispatchAfter(0, Prio::Signaling, [online, error, closing_epoch] {
            Matching2TransportDead(online,
                                   error == kSigErrTimeout              ? kM2ErrTimeout
                                   : error == kSigErrTerminatedByMyself ? kM2ErrTerminatedByMyself
                                                                        : kM2ErrTerminatedByPeer,
                                   closing_epoch);
        });
}
void signal_step(const std::string& online, std::uint64_t epoch) {
    bool timeout = false;
    {
        std::lock_guard lk(g_sig_mu);
        auto* t = find_transport_locked(online);
        if (!t || t->epoch != epoch)
            return;
        if (t->state == TransportState::Established || t->state == TransportState::Inactive) {
            t->stepping = false;
            return;
        }
        if (t->waited_ms >= kSignalTimeoutMs) {
            timeout = true;
            close_transport_locked(online, kSigErrTimeout, false, true);
        } else {
            send_handshake_locked(*t);
            t->waited_ms += kSignalStepMs;
            DispatchAfter(kSignalStepMs, Prio::Signaling,
                          [online, epoch] { signal_step(online, epoch); });
        }
    }
    if (timeout)
        Log("np: signaling transport to %s timed out", online.c_str());
}
void activation(unsigned conn_id, std::uint64_t conn_epoch) {
    std::string peer;
    bool need_resolve = false;
    {
        std::lock_guard lk(g_sig_mu);
        auto ci = g_conn.find(conn_id);
        if (ci == g_conn.end() || ci->second.dead || ci->second.epoch != conn_epoch)
            return;
        peer = ci->second.online_id;
        auto* t = find_transport_locked(peer);
        if (!t)
            return;
        refresh_transport_locked(*t);
        need_resolve = !t->addr || !t->port;
    }
    if (need_resolve) {
        std::uint32_t addr = 0;
        std::uint16_t port = 0;
        std::string error;
        const bool resolved = ServerSignalingResolve(peer, &addr, &port, error);
        bool retry = false;
        {
            std::lock_guard lk(g_sig_mu);
            auto ci = g_conn.find(conn_id);
            auto* t = find_transport_locked(peer);
            if (ci == g_conn.end() || ci->second.dead || ci->second.epoch != conn_epoch || !t)
                return;
            if (resolved && addr && port) {
                Peer p = PeersProvisional(peer, addr, port);
                t->member_id = p.member_id;
                t->addr = addr;
                t->port = port;
                ci->second.member_id = p.member_id;
            } else {
                ci->second.resolve_waited_ms += kSignalStepMs;
                if (ci->second.resolve_waited_ms >= kSignalTimeoutMs) {
                    close_transport_locked(peer, kSigErrTimeout, false, true);
                    Log("np: signaling address for %s not resolved (%s)", peer.c_str(),
                        error.c_str());
                } else {
                    retry = true;
                }
            }
        }
        if (retry) {
            DispatchAfter(kSignalStepMs, Prio::Signaling,
                          [conn_id, conn_epoch] { activation(conn_id, conn_epoch); });
            return;
        }
        if (!resolved)
            return;
    }
    {
        std::lock_guard lk(g_sig_mu);
        auto ci = g_conn.find(conn_id);
        auto* t = find_transport_locked(peer);
        if (ci == g_conn.end() || ci->second.dead || ci->second.epoch != conn_epoch || !t)
            return;
        refresh_transport_locked(*t);
        if (!t->addr || !t->port)
            return;
        if (ci->second.member_id)
            PeersSetConn(ci->second.member_id, conn_id, transport_status(*t));
        send_control_locked(*t, SignalKind::ActivationRequest);
        if (ci->second.start_handshake) {
            ci->second.start_handshake = false;
            if (t->state == TransportState::Inactive || t->state == TransportState::WaitOffer)
                t->state = TransportState::SendingOffer;
            send_handshake_locked(*t);
            start_stepping_locked(*t);
        } else if (t->state == TransportState::Established) {
            establish_locked(*t, false);
        }
    }
}

s32 PS4_SYSV_ABI sig_init(u64, int, int, u64) {
    Log("sceNpSignalingInitialize");
    return 0;
}
s32 PS4_SYSV_ABI sig_term() {
    std::vector<std::string> peers;
    {
        std::lock_guard lk(g_sig_mu);
        for (auto& [online, t] : g_transports) {
            if (t.state == TransportState::Established)
                send_control_locked(t, SignalKind::Close, SignalReason::Deactivate);
        }
        for (const auto& [id, c] : g_conn)
            peers.push_back(c.online_id);
        g_sig_ctx.clear();
        g_conn.clear();
        g_transports.clear();
    }
    std::sort(peers.begin(), peers.end());
    peers.erase(std::unique(peers.begin(), peers.end()), peers.end());
    for (const std::string& peer : peers)
        DispatchAfter(0, Prio::Signaling, [peer] { Matching2PeerClosed(peer); });
    return 0;
}
s32 PS4_SYSV_ABI sig_create_ctx(const void*, void* cb, void* arg, unsigned* ctx) {
    if (!ctx)
        return kSigErrInvalidArg;
    std::lock_guard lk(g_sig_mu);
    const unsigned id = g_next_sig_ctx++;
    g_sig_ctx[id] = SigCtx{cb, arg};
    *ctx = id;
    return 0;
}
s32 PS4_SYSV_ABI sig_delete_ctx(unsigned ctx) {
    std::vector<std::string> candidates;
    std::vector<std::string> closed_peers;
    {
        std::lock_guard lk(g_sig_mu);
        g_sig_ctx.erase(ctx);
        for (auto it = g_conn.begin(); it != g_conn.end();) {
            if (it->second.ctx == ctx) {
                candidates.push_back(it->second.online_id);
                it = g_conn.erase(it);
            } else {
                ++it;
            }
        }
        std::sort(candidates.begin(), candidates.end());
        candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
        for (const std::string& online : candidates) {
            if (has_live_connections_locked(online))
                continue;
            closed_peers.push_back(online);
            auto ti = g_transports.find(online);
            if (ti != g_transports.end() && !ti->second.matching2_active) {
                if (ti->second.state == TransportState::Established)
                    send_control_locked(ti->second, SignalKind::Close, SignalReason::Deactivate);
                g_transports.erase(ti);
            }
        }
    }
    for (const std::string& online : closed_peers)
        DispatchAfter(0, Prio::Signaling, [online] { Matching2PeerClosed(online); });
    return 0;
}
s32 PS4_SYSV_ABI sig_activate(unsigned ctx, const void* npid, unsigned* conn_out) {
    if (!conn_out || !npid)
        return kSigErrInvalidArg;
    const std::string peer = NpIdText(npid);
    if (peer.empty())
        return kSigErrInvalidArg;
    unsigned id = 0;
    std::uint64_t epoch = 1;
    bool queue_activation = false;
    {
        std::lock_guard lk(g_sig_mu);
        if (!g_sig_ctx.count(ctx))
            return kSigErrInvalidArg;
        id = find_conn_locked(peer, ctx);
        Transport& t = ensure_transport_locked(peer);
        if (!id) {
            id = g_next_conn++;
            Conn c;
            c.ctx = ctx;
            c.online_id = peer;
            c.member_id = t.member_id;
            c.locally_activated = true;
            c.start_handshake = t.state != TransportState::Established;
            g_conn[id] = c;
            queue_activation = true;
        } else {
            Conn& c = g_conn[id];
            const bool was_locally_activated = c.locally_activated;
            c.locally_activated = true;
            if (!was_locally_activated) {
                c.start_handshake = t.state != TransportState::Established;
                c.established_fired = false;
                c.active_fired = false;
                ++c.epoch;
                queue_activation = true;
            }
        }
        epoch = g_conn[id].epoch;
        if (t.state == TransportState::Established)
            establish_locked(t, false);
    }
    *conn_out = id;
    Log("sceNpSignalingActivateConnection %s -> conn %u", peer.c_str(), id);
    if (queue_activation)
        DispatchAfter(0, Prio::Signaling, [id, epoch] { activation(id, epoch); });
    return 0;
}
s32 PS4_SYSV_ABI sig_deactivate(unsigned ctx, unsigned conn) {
    std::string peer;
    std::uint64_t epoch = 0;
    bool last_connection = false;
    {
        std::lock_guard lk(g_sig_mu);
        auto ci = g_conn.find(conn);
        if (ci == g_conn.end() || ci->second.ctx != ctx || ci->second.dead)
            return kSigErrConnNotFound;
        peer = ci->second.online_id;
        ci->second.dead = true;
        ci->second.locally_activated = false;
        epoch = ++ci->second.epoch;
        if (ci->second.member_id)
            PeersSetConn(ci->second.member_id, conn, 0);
        last_connection = !has_live_connections_locked(peer);
        Transport* t = find_transport_locked(peer);
        if (t && !t->matching2_active && last_connection)
            close_transport_locked(peer, kSigErrTerminatedByMyself, true, false);
    }
    queue_sig_event(ctx, conn, kEvDead, kSigErrTerminatedByMyself, epoch);
    if (last_connection)
        DispatchAfter(0, Prio::Signaling, [peer] { Matching2PeerClosed(peer); });
    return 0;
}
s32 PS4_SYSV_ABI sig_status(unsigned ctx, unsigned conn, int* st, std::uint32_t* addr,
                            std::uint16_t* port) {
    int status = 0;
    std::uint32_t a = 0;
    std::uint16_t p = 0;
    {
        std::lock_guard lk(g_sig_mu);
        const auto ci = g_conn.find(conn);
        if (ci != g_conn.end() && ci->second.ctx == ctx && !ci->second.dead) {
            if (const auto* t = find_transport_locked(ci->second.online_id)) {
                status = transport_status(*t);
                if (status == 2) {
                    a = t->addr;
                    p = static_cast<std::uint16_t>((t->port << 8) | (t->port >> 8));
                }
            }
        }
    }
    if (st)
        *st = status;
    if (addr)
        *addr = a;
    if (port)
        *port = p;
    return 0;
}

// ---- NP manager: signed in as the account, no PSN behind it
// -----------------------------------------

constexpr int kNpErrInvalidArg = static_cast<int>(0x80550003);
std::atomic<int> g_np_req{1};

s32 PS4_SYSV_ABI np_ok() {
    return 0;
}
s32 PS4_SYSV_ABI np_register_cb(void*, void*) {
    return 0;
}
s32 PS4_SYSV_ABI np_get_state(int, int* state) {
    if (!state)
        return kNpErrInvalidArg;
    // Signed out without an account: the game plays offline rather than under a made-up name.
    *state = SignedIn() ? 2 : 1;
    return 0;
}
s32 PS4_SYSV_ABI np_online_id(int, void* id) {
    if (!id || !SignedIn())
        return kNpErrInvalidArg;
    const std::string cur = OnlineId();
    std::memset(id, 0, 20);
    std::memcpy(id, cur.c_str(), std::min<std::size_t>(cur.size(), 16));
    return 0;
}
// The same handle as the online id: the session service matches peers by it.
s32 PS4_SYSV_ABI np_get_npid(int, void* id) {
    if (!id || !SignedIn())
        return kNpErrInvalidArg;
    FillNpId(id, OnlineId().c_str());
    return 0;
}
s32 PS4_SYSV_ABI np_presence_status(int, int* st) {
    if (st)
        *st = SignedIn() ? 1 : 0;
    return 0;
}
s32 PS4_SYSV_ABI np_cmp_online(const void* a, const void* b) {
    if (!a || !b)
        return kNpErrInvalidArg;
    return std::memcmp(a, b, 16);
}
s32 PS4_SYSV_ABI np_cmp_npid(const void* a, const void* b) {
    if (!a || !b)
        return kNpErrInvalidArg;
    return std::memcmp(a, b, 36);
}
s32 PS4_SYSV_ABI np_create_request(const void*) {
    return g_np_req.fetch_add(1);
}
s32 PS4_SYSV_ABI np_request_done(int) {
    return 0;
}
s32 PS4_SYSV_ABI np_poll_async(int, int* result) {
    if (result)
        *result = 0;
    return 0; // finished
}
s32 PS4_SYSV_ABI np_check_availability(int, const void*, void*) {
    return SignedIn() ? 0 : kNpErrInvalidArg;
}
s32 PS4_SYSV_ABI np_parental(int, const void*, std::int8_t*, std::uint8_t*) {
    // THD does not provide PSN parental-control records. Do not fabricate an age or policy.
    return kNpErrInvalidArg;
}
s32 PS4_SYSV_ABI np_check_plus(int, const void*, std::uint8_t* result) {
    // THD authentication is independent of PS Plus; the account is not a PS Plus entitlement.
    if (!result)
        return kNpErrInvalidArg;
    result[0] = 0;
    return 0;
}
s32 PS4_SYSV_ABI np_plus_notify(int, u64) {
    return kNpErrInvalidArg;
}
// The game server binds the session to the account by X-BB-Token, not by this code.
s32 PS4_SYSV_ABI npauth_get_code(int, const void*, char* code, int* issuer) {
    // THD credentials are supplied by the launcher. There is no PSN device-code flow here.
    if (code)
        std::memset(code, 0, 128);
    if (issuer)
        *issuer = 0;
    return kNpErrInvalidArg;
}

// ---- lookup
// ---------------------------------------------------------------------------------------------

std::atomic<int> g_lookup_id{1};
s32 PS4_SYSV_ABI lookup_title_ctx(const void*) {
    return g_lookup_id.fetch_add(1);
}
s32 PS4_SYSV_ABI lookup_async(int, const void*) {
    return g_lookup_id.fetch_add(1);
}
s32 PS4_SYSV_ABI lookup_npid(int, const void* online, void* npid, void*) {
    if (!online || !npid)
        return kNpErrInvalidArg;
    char name[17]{};
    std::memcpy(name, online, 16);
    FillNpId(npid, name);
    return 0;
}

// ---- score: no leaderboard server
// ------------------------------------------------------------------

constexpr int kScoreErrOffline = static_cast<int>(0x80550605u);
std::atomic<int> g_score_id{1};
s32 PS4_SYSV_ABI score_title_ctx(const void*, int) {
    return g_score_id.fetch_add(1);
}
s32 PS4_SYSV_ABI score_create_request(int) {
    return g_score_id.fetch_add(1);
}
s32 PS4_SYSV_ABI score_set_pc_id(int, int) {
    return 0;
}
s32 PS4_SYSV_ABI score_offline() {
    return kScoreErrOffline;
}
s32 PS4_SYSV_ABI score_comment_ok(int, const char*) {
    return kScoreErrOffline;
}

// ---- WebAPI: answered here, never sent anywhere
// -------------------------------------------------------

constexpr int kWebApiInvalid = static_cast<int>(0x80552902);
constexpr int kWebApiNoReq = static_cast<int>(0x80552906);
constexpr char kWebApiJsonType[] = "application/json; charset=utf-8";

struct WebApiReq {
    int status = 200;
    std::string body;
    std::size_t read_off = 0;
};
std::mutex g_web_mu;
std::atomic<int> g_web_id{1};
std::int64_t g_web_req = 1;
std::unordered_map<std::int64_t, WebApiReq> g_web_reqs;

std::string webapi_body_for_path(const char* path) {
    if (path && std::strstr(path, "friendList"))
        return "{\"totalResults\":0,\"friendList\":[]}";
    if (path && std::strstr(path, "blockList"))
        return "{\"totalResults\":0,\"blockList\":[]}";
    return "{\"totalResults\":0}";
}
s32 PS4_SYSV_ABI webapi_init(int, u64) {
    return g_web_id.fetch_add(1);
}
s32 PS4_SYSV_ABI webapi_create_ctx(int, const void*) {
    return g_web_id.fetch_add(1);
}
s32 PS4_SYSV_ABI webapi_create_filter(int, const void*, u64) {
    return g_web_id.fetch_add(1);
}
s32 PS4_SYSV_ABI webapi_reg_push(int, int, void*, void*) {
    return g_web_id.fetch_add(1);
}
s32 PS4_SYSV_ABI webapi_create_req(int, const char*, const char* path, int, const void*,
                                   std::int64_t* req_id) {
    if (!path || !req_id)
        return kWebApiInvalid;
    std::lock_guard lk(g_web_mu);
    const std::int64_t id = g_web_req++;
    g_web_reqs[id] = WebApiReq{200, webapi_body_for_path(path), 0};
    *req_id = id;
    return 0;
}
s32 PS4_SYSV_ABI webapi_delete_req(std::int64_t req) {
    std::lock_guard lk(g_web_mu);
    g_web_reqs.erase(req);
    return 0;
}
s32 PS4_SYSV_ABI webapi_send(std::int64_t req, const void*, u64) {
    std::lock_guard lk(g_web_mu);
    return g_web_reqs.count(req) ? 0 : kWebApiNoReq;
}
s32 PS4_SYSV_ABI webapi_status(std::int64_t req, int* code) {
    if (!code)
        return kWebApiInvalid;
    std::lock_guard lk(g_web_mu);
    const auto it = g_web_reqs.find(req);
    if (it == g_web_reqs.end())
        return kWebApiNoReq;
    *code = it->second.status;
    return 0;
}
s32 PS4_SYSV_ABI webapi_read(std::int64_t req, void* data, u64 size) {
    std::lock_guard lk(g_web_mu);
    const auto it = g_web_reqs.find(req);
    if (it == g_web_reqs.end())
        return kWebApiNoReq;
    WebApiReq& r = it->second;
    if (!data || size == 0 || r.read_off >= r.body.size())
        return 0;
    const std::size_t n =
        std::min<std::size_t>(static_cast<std::size_t>(size), r.body.size() - r.read_off);
    std::memcpy(data, r.body.data() + r.read_off, n);
    r.read_off += n;
    return static_cast<int>(n);
}
bool is_content_type(const char* name) {
    return std::strcmp(name, "Content-Type") == 0 || std::strcmp(name, "content-type") == 0;
}
s32 PS4_SYSV_ABI webapi_hdr_len(std::int64_t req, const char* name, u64* len) {
    if (!name || !len)
        return kWebApiInvalid;
    std::lock_guard lk(g_web_mu);
    if (!g_web_reqs.count(req))
        return kWebApiNoReq;
    if (!is_content_type(name))
        return kWebApiInvalid;
    *len = sizeof(kWebApiJsonType);
    return 0;
}
s32 PS4_SYSV_ABI webapi_hdr_val(std::int64_t req, const char* name, char* buf, u64 n) {
    if (!name || !buf || n == 0)
        return kWebApiInvalid;
    std::lock_guard lk(g_web_mu);
    if (!g_web_reqs.count(req))
        return kWebApiNoReq;
    if (!is_content_type(name))
        return kWebApiInvalid;
    std::snprintf(buf, static_cast<std::size_t>(n), "%s", kWebApiJsonType);
    return 0;
}
s32 PS4_SYSV_ABI webapi_parse_npid(const char* json, void* npid) {
    if (!json || !npid)
        return kWebApiInvalid;
    const char* s = json;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')
        ++s;
    char online[17]{};
    auto take_quoted = [&](const char* p) {
        const char* q = std::strchr(p, '"');
        if (!q)
            return false;
        ++q;
        const char* e = std::strchr(q, '"');
        if (!e)
            return false;
        const std::size_t n = static_cast<std::size_t>(e - q);
        if (n == 0 || n >= sizeof(online))
            return false;
        std::memcpy(online, q, n);
        return true;
    };
    if (*s == '{') {
        const char* key = std::strstr(s, "onlineId");
        if (!key)
            key = std::strstr(s, "\"data\"");
        // The value after the key's colon.
        const char* colon = key ? std::strchr(key, ':') : nullptr;
        if (!colon || !take_quoted(colon))
            return kWebApiInvalid;
    } else if (*s == '"') {
        if (!take_quoted(s))
            return kWebApiInvalid;
    } else {
        std::snprintf(online, sizeof(online), "%s", s);
    }
    FillNpId(npid, online);
    return 0;
}

} // namespace

int SignalingTransportStatus(const std::string& online_id) {
    std::lock_guard lk(g_sig_mu);
    const auto* t = find_transport_locked(online_id);
    return t ? transport_status(*t) : 0;
}

std::uint64_t SignalingTransportEpoch(const std::string& online_id) {
    std::lock_guard lk(g_sig_mu);
    const auto it = g_transport_epoch_history.find(online_id);
    return it == g_transport_epoch_history.end() ? 0 : it->second;
}

void SignalingMatching2Connect(const std::string& online_id) {
    if (online_id.empty())
        return;
    std::lock_guard lk(g_sig_mu);
    Transport& t = ensure_transport_locked(online_id);
    t.matching2_active = true;
    if (t.state == TransportState::Established) {
        matching2_up_later(online_id, t.epoch);
        return;
    }
    if (t.state == TransportState::Inactive || t.state == TransportState::WaitOffer)
        t.state = TransportState::SendingOffer;
    send_handshake_locked(t);
    start_stepping_locked(t);
}

bool SignalingMatching2Stop(const std::string& online_id) {
    std::lock_guard lk(g_sig_mu);
    auto it = g_transports.find(online_id);
    if (it == g_transports.end())
        return false;
    it->second.matching2_active = false;
    const bool has_live = has_live_connections_locked(online_id);
    if (!has_live) {
        if (it->second.state == TransportState::Established)
            send_control_locked(it->second, SignalKind::Close, SignalReason::Deactivate);
        g_transports.erase(it);
    }
    return has_live;
}

void SignalingControl(const std::uint8_t* data, std::size_t len, std::uint32_t addr,
                      std::uint16_t port) {
    if (!data || len < kBbhostSignalPacketLen ||
        std::memcmp(data, kBbhostSignalMagic, sizeof(kBbhostSignalMagic)) != 0)
        return;
    char from_buf[kSignalIdLen + 1]{};
    char to_buf[kSignalIdLen + 1]{};
    std::memcpy(from_buf, data + kSignalFromAt, kSignalIdLen);
    std::memcpy(to_buf, data + kSignalToAt, kSignalIdLen);
    const std::string from(from_buf);
    const std::string to(to_buf);
    if (from.empty() || (!to.empty() && to != OnlineId()))
        return;
    const auto kind = static_cast<SignalKind>(data[4]);
    const auto reason = static_cast<SignalReason>(data[5]);
    std::uint64_t nonce = 0;
    std::memcpy(&nonce, data + kSignalNonceAt, sizeof(nonce));
    std::vector<std::tuple<unsigned, unsigned, std::uint16_t, int, std::uint64_t>> events;
    {
        std::lock_guard lk(g_sig_mu);
        Transport* t = find_transport_locked(from);
        switch (kind) {
        case SignalKind::ActivationRequest: {
            if (!t)
                t = &ensure_transport_locked(from, addr, port);
            t->addr = addr;
            t->port = port;
            t->peer_activated = true;
            if (t->state == TransportState::Inactive)
                t->state = TransportState::WaitOffer;
            unsigned cid = find_conn_locked(from);
            if (!cid && !g_sig_ctx.empty()) {
                cid = g_next_conn++;
                Conn c;
                c.ctx = g_sig_ctx.begin()->first;
                c.online_id = from;
                c.member_id = t->member_id;
                c.peer_activated = true;
                g_conn[cid] = c;
            }
            if (cid) {
                Conn& c = g_conn[cid];
                c.peer_activated = true;
                if (c.member_id == 0)
                    c.member_id = t->member_id;
            }
            if (t->state == TransportState::Established)
                establish_locked(*t, false);
            else
                start_stepping_locked(*t);
            send_control_locked(*t, SignalKind::ActivationAck);
            break;
        }
        case SignalKind::Offer:
            if (!t)
                break;
            t->addr = addr;
            t->port = port;
            t->peer_activated = true;
            if (t->state != TransportState::Established)
                t->state = TransportState::SendingAccept;
            send_control_locked(*t, SignalKind::Accept);
            break;
        case SignalKind::Accept:
            if (!t)
                break;
            t->addr = addr;
            t->port = port;
            t->peer_activated = true;
            if (t->state == TransportState::SendingOffer ||
                t->state == TransportState::WaitAccept ||
                t->state == TransportState::SendingAccept ||
                t->state == TransportState::WaitOffer) {
                t->state = TransportState::ConnCheck;
                send_control_locked(*t, SignalKind::Check, SignalReason::Deactivate, sig_now_us());
            }
            break;
        case SignalKind::Check:
            if (!t)
                break;
            t->addr = addr;
            t->port = port;
            send_control_locked(*t, SignalKind::CheckAck, SignalReason::Deactivate, nonce);
            if (t->state == TransportState::SendingAccept || t->state == TransportState::WaitOffer)
                t->state = TransportState::ConnCheck;
            break;
        case SignalKind::CheckAck:
            if (!t)
                break;
            establish_locked(*t, true);
            break;
        case SignalKind::ActivationAck:
            if (t)
                t->peer_activated = true;
            break;
        case SignalKind::Established:
            if (t) {
                t->peer_established = true;
                if (t->state == TransportState::Established)
                    establish_locked(*t, false);
            }
            break;
        case SignalKind::Close:
            if (!t)
                break;
            if (reason == SignalReason::Deactivate && t->state == TransportState::Established) {
                const unsigned cid = find_conn_locked(from);
                if (cid) {
                    const Conn& c = g_conn[cid];
                    events.emplace_back(c.ctx, cid, kEvPeerDeactivated, 0, c.epoch);
                }
            } else {
                close_transport_locked(from, kSigErrTerminatedByPeer, false, true);
            }
            break;
        default:
            break;
        }
    }
    for (const auto& [ctx, conn, event, error, epoch] : events)
        queue_sig_event(ctx, conn, event, error, epoch);
}

void SignalingPeerKnown(std::uint16_t member_id) {
    Peer p;
    if (!PeersGet(member_id, &p))
        return;
    std::vector<std::pair<unsigned, std::uint64_t>> waiting;
    {
        std::lock_guard lk(g_sig_mu);
        auto* t = find_transport_locked(p.online_id);
        if (t && t->state != TransportState::Inactive) {
            t->member_id = member_id;
            if (p.addr && p.port) {
                t->addr = p.addr;
                t->port = p.port;
            }
        }
        for (auto& [id, c] : g_conn) {
            if (c.dead || c.online_id != p.online_id)
                continue;
            c.member_id = member_id;
            if (c.locally_activated)
                waiting.emplace_back(id, c.epoch);
        }
    }
    for (const auto& [id, epoch] : waiting)
        DispatchAfter(0, Prio::Signaling, [id, epoch] { activation(id, epoch); });
}

void SignalingPeerDead(const std::string& online_id) {
    Peer peer;
    const bool known = PeersFindOnline(online_id, &peer);
    {
        std::lock_guard lk(g_sig_mu);
        close_transport_locked(online_id, kSigErrTerminatedByPeer, false, false);
    }
    if (known) {
        const std::uint16_t member = peer.member_id;
        DispatchAfter(0, Prio::Signaling,
                      [member] { Matching2TransportDeadMember(member, kM2ErrTerminatedByPeer); });
    }
    DispatchAfter(0, Prio::Signaling, [online_id] { Matching2PeerClosed(online_id); });
}

void SignalingReset() {
    std::lock_guard lk(g_sig_mu);
    for (auto it = g_transports.begin(); it != g_transports.end();) {
        Transport& t = it->second;
        t.matching2_active = false;
        if (has_live_connections_locked(it->first)) {
            ++it;
            continue; // a live SceNpSignaling connection owns this transport until deactivate
        }
        if (t.state == TransportState::Established)
            send_control_locked(t, SignalKind::Close, SignalReason::Deactivate);
        it = g_transports.erase(it);
    }
}

void RegisterNpSignaling(Libraries::HleModuleDefinition& module) {
    module.AddLibrary("libSceNpSignaling", 1, "libSceNpSignaling").Export<&sig_init>("3KOuC4RmZZU");
    module.AddLibrary("libSceNpSignaling", 1, "libSceNpSignaling").Export<&sig_term>("NPhw0UXaNrk");
    module.AddLibrary("libSceNpSignaling", 1, "libSceNpSignaling")
        .Export<&sig_create_ctx>("5yYjEdd4t8Y");
    module.AddLibrary("libSceNpSignaling", 1, "libSceNpSignaling")
        .Export<&sig_delete_ctx>("hx+LIg-1koI");
    module.AddLibrary("libSceNpSignaling", 1, "libSceNpSignaling")
        .Export<&sig_activate>("0UvTFeomAUM");
    module.AddLibrary("libSceNpSignaling", 1, "libSceNpSignaling")
        .Export<&sig_deactivate>("6UEembipgrM");
    module.AddLibrary("libSceNpSignaling", 1, "libSceNpSignaling")
        .Export<&sig_status>("bD-JizUb3JM");
}

void RegisterNpManager(Libraries::HleModuleDefinition& module) {
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&np_register_cb>("VfRSmPmj8Q8");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager").Export<&np_ok>("mjjTXh+NHWY");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&np_register_cb>("uFJpaKNBAj4");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&np_register_cb>("GImICnh+boA");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager").Export<&np_ok>("xViqJdDgKl0");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager").Export<&np_ok>("3Zl8BePTh9Y");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager").Export<&np_ok>("Ec63y59l9tw");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager").Export<&np_ok>("A2CQ3kgSopQ");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&np_plus_notify>("Gaxrp3EWY-M");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager").Export<&np_get_state>("eQH7nWPcAgc");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager").Export<&np_online_id>("XDncXQIJUSk");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager").Export<&np_get_npid>("p-o74CnoNzY");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&np_presence_status>("IPb1hd1wAGc");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&np_create_request>("eiqMCt9UshI");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&np_request_done>("S7QTn72PrDw");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&np_request_done>("OzKvTvg3ZYU");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&np_poll_async>("uqcPJLWL08M");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&np_check_availability>("2rsFmlGWleQ");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager").Export<&np_parental>("ilwLM4zOmu4");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&np_check_plus>("r6MyYJkryz8");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&lookup_title_ctx>("8533Q+LU7EQ");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&np_request_done>("mtqDK9zkoIE");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager").Export<&lookup_async>("JA4+sS39GMs");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&np_request_done>("wLaxchvEEnk");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&np_request_done>("eYz4v5Uek9U");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager")
        .Export<&np_poll_async>("V4EVrruHuy8");
    module.AddLibrary("libSceNpManager", 1, "libSceNpManager").Export<&lookup_npid>("T6tnM1Uti4g");
}

void RegisterNpCommon(Libraries::HleModuleDefinition& module) {
    module.AddLibrary("libSceNpCommon", 1, "libSceNpCommon").Export<&np_cmp_npid>("i8UmXTSq7N4");
    module.AddLibrary("libSceNpCommon", 1, "libSceNpCommon").Export<&np_cmp_online>("dj+O5aD2a0Q");
}

void RegisterNpAuth(Libraries::HleModuleDefinition& module) {
    module.AddLibrary("libSceNpAuth", 1, "libSceNpAuth").Export<&np_create_request>("N+mr7GjTvr8");
    module.AddLibrary("libSceNpAuth", 1, "libSceNpAuth").Export<&np_request_done>("H8wG9Bk-nPc");
    module.AddLibrary("libSceNpAuth", 1, "libSceNpAuth").Export<&np_poll_async>("gjSyfzSsDcE");
    module.AddLibrary("libSceNpAuth", 1, "libSceNpAuth").Export<&npauth_get_code>("KxGkOrQJTqY");
}

void RegisterNpScore(Libraries::HleModuleDefinition& module) {
    module.AddLibrary("libSceNpScore", 1, "libSceNpScore").Export<&score_title_ctx>("KnNA1TEgtBI");
    module.AddLibrary("libSceNpScore", 1, "libSceNpScore").Export<&np_request_done>("G0pE+RNCwfk");
    module.AddLibrary("libSceNpScore", 1, "libSceNpScore")
        .Export<&score_create_request>("gW8qyjYrUbk");
    module.AddLibrary("libSceNpScore", 1, "libSceNpScore").Export<&np_request_done>("dK8-SgYf6r4");
    module.AddLibrary("libSceNpScore", 1, "libSceNpScore").Export<&np_request_done>("1i7kmKbX6hk");
    module.AddLibrary("libSceNpScore", 1, "libSceNpScore").Export<&score_set_pc_id>("bygbKdHmjn4");
    module.AddLibrary("libSceNpScore", 1, "libSceNpScore").Export<&score_offline>("ETS-uM-vH9Q");
    module.AddLibrary("libSceNpScore", 1, "libSceNpScore").Export<&score_offline>("KBHxDjyk-jA");
    module.AddLibrary("libSceNpScore", 1, "libSceNpScore").Export<&score_offline>("zKoVok6FFEI");
    module.AddLibrary("libSceNpScore", 1, "libSceNpScore").Export<&score_offline>("zT0XBtgtOSI");
    module.AddLibrary("libSceNpScore", 1, "libSceNpScore").Export<&score_offline>("LoVMVrijVOk");
    module.AddLibrary("libSceNpScore", 1, "libSceNpScore").Export<&score_offline>("bcoVwcBjQ9E");
    module.AddLibrary("libSceNpScore", 1, "libSceNpScore").Export<&score_comment_ok>("2b3TI0mDYiI");
    module.AddLibrary("libSceNpScore", 1, "libSceNpScore").Export<&score_comment_ok>("r4oAo9in0TA");
}

void RegisterNpWebApi(Libraries::HleModuleDefinition& module) {
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi").Export<&webapi_init>("G3AnLNdRBjE");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi")
        .Export<&np_request_done>("asz3TtIqGF8");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi")
        .Export<&webapi_create_ctx>("x1Y7yiYSk7c");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi")
        .Export<&np_request_done>("XUjdsSTTZ3U");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi")
        .Export<&webapi_create_filter>("y5Ta5JCzQHY");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi").Export<&np_ok>("zE+R6Rcx3W0");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi")
        .Export<&webapi_reg_push>("PfSTDCgNMgc");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi").Export<&np_ok>("qK4o2656W4w");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi")
        .Export<&webapi_create_req>("rdgs5Z1MyFw");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi")
        .Export<&webapi_delete_req>("noQgleu+KLE");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi")
        .Export<&webapi_delete_req>("JzhYTP2fG18");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi").Export<&webapi_send>("kVbL4hL3K7w");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi").Export<&webapi_status>("k210oKgP80Y");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi").Export<&webapi_read>("CQtPRSF6Ds8");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi").Export<&webapi_hdr_len>("743ZzEBzlV8");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi").Export<&webapi_hdr_val>("VwJ5L0Higg0");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi")
        .Export<&webapi_parse_npid>("or0e885BlXo");
}

} // namespace BbThd
