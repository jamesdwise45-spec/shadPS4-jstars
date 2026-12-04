// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "common/types.h"

// ============================================================================
// Windows static guest red-zone protection
// ============================================================================

enum class WindowsGuestRedZoneProtectionMode : u32 {
    Disabled,
    StaticPatching,
};

namespace Core::WindowsGuestRedZoneProtection {

void SetActiveMode(WindowsGuestRedZoneProtectionMode mode) noexcept;
WindowsGuestRedZoneProtectionMode GetActiveMode() noexcept;
bool IsStaticPatchingEnabled() noexcept;

} // namespace Core::WindowsGuestRedZoneProtection

// ============================================================================
// End Windows static guest red-zone protection
// ============================================================================

namespace Core {

// Windows static guest red-zone protection
struct RedZonePatchResult {
    u64 function_count{};
    u64 instruction_count{};
    u64 red_zone_function_count{};
    u64 memory_instruction_count{};
    u64 short_memory_instruction_count{};
    u64 patched_memory_instruction_count{};
    u64 stack_dependent_memory_instruction_count{};
    u64 control_flow_memory_instruction_count{};
    u64 unrelocatable_memory_instruction_count{};
    u64 indirect_red_zone_function_count{};
    u64 cpu_patch_instruction_count{};
    u64 patched_cpu_patch_instruction_count{};
    u64 unsupported_cpu_patch_instruction_count{};
    u64 inplace_cpu_patch_instruction_count{};
    u64 uncovered_inplace_cpu_patch_instruction_count{};
    u64 uncovered_unsupported_cpu_patch_instruction_count{};
    // RCPPS/RSQRTPS (and VEX forms) rewritten to AMD results on Intel hosts.
    u64 reciprocal_site_count{};
    u64 reciprocal_patched_count{};
    u64 reciprocal_unsupported_count{};
    u64 reciprocal_trapped_count{};
    // Of those, sites the control-flow decode missed and a linear sweep found (JSTARS_CPU_MATH_DET only).
    u64 reciprocal_missed_count{};
    // Bytes the sweep saw decode as a reciprocal estimate but no switch-table entry reaches as code (left untouched).
    u64 reciprocal_sweep_rejected_count{};

    RedZonePatchResult& operator+=(const RedZonePatchResult& other) {
        function_count += other.function_count;
        instruction_count += other.instruction_count;
        red_zone_function_count += other.red_zone_function_count;
        memory_instruction_count += other.memory_instruction_count;
        short_memory_instruction_count += other.short_memory_instruction_count;
        patched_memory_instruction_count += other.patched_memory_instruction_count;
        stack_dependent_memory_instruction_count += other.stack_dependent_memory_instruction_count;
        control_flow_memory_instruction_count += other.control_flow_memory_instruction_count;
        unrelocatable_memory_instruction_count += other.unrelocatable_memory_instruction_count;
        indirect_red_zone_function_count += other.indirect_red_zone_function_count;
        cpu_patch_instruction_count += other.cpu_patch_instruction_count;
        patched_cpu_patch_instruction_count += other.patched_cpu_patch_instruction_count;
        unsupported_cpu_patch_instruction_count += other.unsupported_cpu_patch_instruction_count;
        inplace_cpu_patch_instruction_count += other.inplace_cpu_patch_instruction_count;
        uncovered_inplace_cpu_patch_instruction_count +=
            other.uncovered_inplace_cpu_patch_instruction_count;
        uncovered_unsupported_cpu_patch_instruction_count +=
            other.uncovered_unsupported_cpu_patch_instruction_count;
        reciprocal_site_count += other.reciprocal_site_count;
        reciprocal_patched_count += other.reciprocal_patched_count;
        reciprocal_unsupported_count += other.reciprocal_unsupported_count;
        reciprocal_trapped_count += other.reciprocal_trapped_count;
        reciprocal_missed_count += other.reciprocal_missed_count;
        reciprocal_sweep_rejected_count += other.reciprocal_sweep_rejected_count;
        return *this;
    }
};

/// Registers a module for patching, providing an area to generate trampoline code.
void RegisterPatchModule(void* module_ptr, u64 module_size, void* trampoline_area_ptr,
                         u64 trampoline_area_size);

struct GuestTscScale {
    u64 frac_multiplier;
    u64 integer_part;
};

/// Updates the guest TSC scaling factor when CPU/TSC frequency changes.
void UpdateGuestTscMultiplier();
GuestTscScale GetGuestTscScale();
u64 ScaleHostTsc(u64 host_tsc);

/// Applies CPU patches that need to be done before beginning executions.
void PrePatchInstructions(u64 segment_addr, u64 segment_size);

/// Patches RDTSC/RDTSCP instructions in an executable segment when full static CPU patching is not
/// enabled, using EH function boundaries when available. On Intel hosts it also rewrites the
/// reciprocal estimates (RCPPS/RSQRTPS and their VEX forms) to give AMD's results, as on the PS4,
/// unless JSTARS_AMD_RECIPROCAL=0. Intel runs these natively without a fault, so nothing else
/// would patch them.
RedZonePatchResult PatchGuestRdtsc(u64 segment_addr, u64 segment_size,
                     std::span<const uintptr_t> function_starts);

// Windows static guest red-zone protection
/// Keeps Windows exception dispatch outside live guest red zones at faultable memory accesses.
RedZonePatchResult PatchRedZoneMemoryInstructions(u64 segment_addr, u64 segment_size,
                                                  std::span<const uintptr_t> function_starts);

/// Applies CPU patches ahead of time to the functions listed in the EH frame search table. A patch
/// site too short for a jump is relocated together with its neighboring instructions. Between
/// those functions, only the SSE4a instructions long enough for a jump are patched.
RedZonePatchResult PatchCpuInstructionsStatically(u64 segment_addr, u64 segment_size,
                                                  std::span<const uintptr_t> function_starts);

/// Host-side copy of the guest reciprocal estimates (RCPPS/RSQRTPS on four floats) exactly as
/// patched guest code computes them on this PC. Used for the netplay CPU maths check.
void AmdReciprocalEstimate(const float in[4], float rcp_out[4], float rsqrt_out[4]);

/// How this PC computes the guest's reciprocal estimates (JSTARS_CPU_MATH_DET, cpu_math_det.h) and how many patch
/// sites stayed native although the plan patches them (all modules loaded so far).
struct ReciprocalStatus {
    bool canonical{};             // JSTARS_CPU_MATH_DET on: results checked against the canonical AMD definition
    u8 path{};                    // CpuMathDet::Path: 0 native, 1 XOR fix, 2 software table
    const char* path_name{};
    u64 sites_left_native{};      // unsupported sites (they compute this CPU's native bits)
    u64 sites_missed_patched{};   // sites the control-flow decode missed, patched through a trap
    u64 sweep_rejected{};         // look-alike bytes the sweep left alone (not reached as code; if one were real
                                  // code it would keep this CPU's bits, so the handshake counts them too)
};
ReciprocalStatus GetReciprocalStatus();

} // namespace Core
