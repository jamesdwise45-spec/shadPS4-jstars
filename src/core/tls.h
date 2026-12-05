// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstring>
#include <type_traits>
#include "common/scope_exit.h"
#include "common/types.h"
#ifdef _WIN32
#include <malloc.h>
#endif

namespace Xbyak {
class CodeGenerator;
}

namespace Libraries::Fiber {
struct OrbisFiberContext;
}

namespace Core {

union DtvEntry {
    std::size_t counter;
    u8* pointer;
};

struct Tcb {
    Tcb* tcb_self;
    DtvEntry* tcb_dtv;
    void* tcb_thread;
    void* tcb_spare[2];
    u64 tcb_canary;
    ::Libraries::Fiber::OrbisFiberContext* tcb_fiber;
};

#ifdef _WIN32
/// Gets the thread local storage key for the TCB block.
u32 GetTcbKey();
#endif

/// Sets the data pointer to the TCB block.
void SetTcbBase(void* image_address);

/// Retrieves Tcb structure for the calling thread.
Tcb* GetTcbBase();

/// Makes sure TLS is initialized for the thread before entering guest.
void InitializeTLS();

/// Return address of the most recent guest call into an HLE function on this thread.
inline thread_local VAddr g_guest_caller_address{};

/// J-Stars HLE call trace (JSTARS_HLE_TRACE=<lib prefix>[,<prefix>...], off by default): every call of an HLE
/// function of a listed library is logged with its arguments, return value, guest caller and the game's scene.
struct HleTraceSlot {
    const char* name = nullptr;
    const char* lib = nullptr;
    bool on = false;
};
template <auto f>
inline HleTraceSlot g_hle_trace_slot{};
bool HleTraceWanted(const char* lib);
void HleTraceLog(const HleTraceSlot& slot, VAddr caller, const u64* args, int nargs, bool has_ret, u64 ret);

template <auto f>
inline int HleTraceArm(const char* name, const char* lib) {
    if (HleTraceWanted(lib)) {
        g_hle_trace_slot<f> = {name, lib, true};
    }
    return 0;
}

template <class T>
inline u64 HleTraceBits(const T& v) {
    if constexpr (std::is_pointer_v<T>) {
        return reinterpret_cast<u64>(v);
    } else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
        return static_cast<u64>(v);
    } else {
        return 0;
    }
}

template <auto f>
struct HostCallWrapperImpl;

template <class ReturnType, class... Args, PS4_SYSV_ABI ReturnType (*func)(Args...)>
struct HostCallWrapperImpl<func> {
    static ReturnType PS4_SYSV_ABI wrap(Args... args) {
        const VAddr previous_caller = g_guest_caller_address;
        g_guest_caller_address = reinterpret_cast<VAddr>(__builtin_return_address(0));
        SCOPE_EXIT {
            g_guest_caller_address = previous_caller;
        };
        if (g_hle_trace_slot<func>.on) [[unlikely]] {
            const u64 a[sizeof...(Args) + 1] = {HleTraceBits(args)..., 0};
            if constexpr (std::is_void_v<ReturnType>) {
                func(args...);
                HleTraceLog(g_hle_trace_slot<func>, g_guest_caller_address, a,
                            static_cast<int>(sizeof...(Args)), false, 0);
                return;
            } else {
                ReturnType r = func(args...);
                HleTraceLog(g_hle_trace_slot<func>, g_guest_caller_address, a,
                            static_cast<int>(sizeof...(Args)), true, HleTraceBits(r));
                return r;
            }
        }
        return func(args...);
    }
};

#define HOST_CALL(func) (Core::HostCallWrapperImpl<func>::wrap)

} // namespace Core
