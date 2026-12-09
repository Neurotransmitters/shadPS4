// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "core/libraries/np/thd/thd_internal.h"

namespace BbThd::Test {
struct Scheduled {
    int delay_ms{};
    Prio priority{};
    std::function<void()> fn;
};
void Reset();
void RunImmediate();
void SetResolveEndpoint(std::uint32_t addr, std::uint16_t port);
std::vector<Scheduled> Pending();
} // namespace BbThd::Test
