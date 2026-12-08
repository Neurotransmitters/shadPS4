// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// shadPS4 host adapters required by the Bloodborne The Hunter's Dream backend.
#include "thd_internal.h"

#include <cstring>
#include <limits>
#include <memory>
#include <new>

#include "core/libraries/error_codes.h"
#include "core/libraries/kernel/threads.h"
#include "core/memory/kernel.h"

namespace BbEngine {
namespace {
bool CheckGuestRange(const void* address, std::size_t size, std::uint32_t required) {
    if (!address || size == 0)
        return false;
    const auto begin = reinterpret_cast<Core::VAddr>(address);
    if (begin > std::numeric_limits<Core::VAddr>::max() - size)
        return false;
    Core::VAddr map_begin{};
    Core::VAddr map_end{};
    u32 protection{};
    if (Core::Memory::Instance()->QueryProtection(begin, &map_begin, &map_end, &protection) !=
        ORBIS_OK)
        return false;
    return begin >= map_begin && begin + size <= map_end && (protection & required) == required;
}
} // namespace

bool host_read_safe(const void* p, void* out, std::size_t n) {
    if (!out || !CheckGuestRange(p, n, static_cast<u32>(Core::MemoryProt::CpuRead)))
        return false;
    std::memcpy(out, p, n);
    return true;
}
bool host_write_safe(void* p, const void* in, std::size_t n) {
    if (!in || !CheckGuestRange(p, n, static_cast<u32>(Core::MemoryProt::CpuWrite)))
        return false;
    std::memcpy(p, in, n);
    return true;
}
} // namespace BbEngine

extern "C" int32_t runtime_thread_spawn(void** out, void* PS4_SYSV_ABI (*entry)(void*),
                                        void* argument, uint64_t stack, const char* name) {
    using namespace Libraries::Kernel;
    if (!entry)
        return -1;
    auto thread = std::unique_ptr<PthreadT>(new (std::nothrow) PthreadT{});
    if (!thread)
        return -1;
    PthreadAttrT attr{};
    int result = posix_pthread_attr_init(&attr);
    if (result != 0)
        return result;
    if (stack != 0)
        result = posix_pthread_attr_setstacksize(&attr, static_cast<size_t>(stack));
    if (result == 0) {
        result = posix_pthread_create_name_np(thread.get(), &attr,
                                              reinterpret_cast<PthreadEntryFunc>(entry), argument,
                                              name ? name : "THD");
    }
    const int destroy_result = posix_pthread_attr_destroy(&attr);
    if (result != 0)
        return result;
    if (destroy_result != 0)
        return destroy_result;
    const PthreadT guest_thread = *thread;
    result = posix_pthread_detach(guest_thread);
    if (result != 0)
        return result;
    if (out)
        *out = reinterpret_cast<void*>(guest_thread);
    return 0;
}
