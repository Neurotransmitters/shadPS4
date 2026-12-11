// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include <httplib.h>

namespace BbThd::WindowsTrust {

inline std::string HostOf(const std::string& url) {
    std::string host = url;
    if (const auto scheme = host.find("://"); scheme != std::string::npos)
        host.erase(0, scheme + 3);
    if (const auto end = host.find_first_of("/?#"); end != std::string::npos)
        host.erase(end);
    if (const auto at = host.rfind('@'); at != std::string::npos)
        host.erase(0, at + 1);
    if (!host.empty() && host.front() == '[') {
        if (const auto close = host.find(']'); close != std::string::npos)
            return host.substr(1, close - 1);
    }
    if (const auto colon = host.rfind(':'); colon != std::string::npos)
        host.erase(colon);
    return host;
}

inline void Apply(httplib::Client& client, const std::string& url) {
#if defined(_WIN32) && defined(CPPHTTPLIB_OPENSSL_SUPPORT)
    static const bool enabled = [] {
        const char* env = std::getenv("BB_WINDOWS_TRUST");
        return !(env && env[0] == '0');
    }();
    if (!enabled)
        return;

    client.set_session_verifier([host = HostOf(url)](httplib::tls::session_t session) {
        if (httplib::tls::get_verify_result(session) == 0)
            return httplib::SSLVerifierResponse::NoDecisionMade;

        auto cert = httplib::tls::get_peer_cert(session);
        if (!cert)
            return httplib::SSLVerifierResponse::NoDecisionMade;

        std::vector<unsigned char> der;
        const bool have_der = httplib::tls::get_cert_der(cert, der);
        httplib::tls::free_cert(cert);
        uint64_t error = 0;
        if (have_der &&
            httplib::detail::verify_cert_with_windows_schannel(der, host, true, error)) {
            return httplib::SSLVerifierResponse::CertificateAccepted;
        }
        return httplib::SSLVerifierResponse::CertificateRejected;
    });
#else
    (void)client;
    (void)url;
#endif
}

} // namespace BbThd::WindowsTrust
