// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// cpu_math_det_emit.h -- the guest code that replaces one RCPPS / RSQRTPS (or VEX form), shared by cpu_patches.cpp
// and the host benchmark so both run the same bytes. Paths: see cpu_math_det.h.
//
// Layout of a patch: EmitRecipSave, (the caller loads a memory source into regs.src), EmitRecipCore, EmitRecipRestore.
// Save/restore skip the guest red zone, keep RFLAGS, RAX, RCX and the full YMM width of every scratch register.
#pragma once

#include <cstdint>
#include <xbyak/xbyak.h>

namespace Core::CpuMathDet {

struct RecipRegs {
    Xbyak::Xmm dst;         // destination (XMM or YMM kind)
    Xbyak::Xmm src;         // register source (or src_storage once a memory source is loaded)
    Xbyak::Xmm s1, s2, s3;  // scratch
    Xbyak::Xmm nan_mask;    // scratch
    Xbyak::Xmm src_storage; // scratch for a memory source
    bool src_is_mem = false;
};

enum class EmitPath : std::uint8_t { XorFix, Table };

struct RecipEmitTables {
    const void* index_table = nullptr; // XorFix: u8 per key (+3 readable bytes)
    const std::int32_t* xor_values = nullptr;
    const std::uint32_t* result_table = nullptr; // Table: u32 per key
};

/// Bytes the save step moves rsp down by before pushing RFLAGS, RAX and RCX (3 x 8 bytes more).
inline int RecipRspDisp(bool src_is_mem) {
    return 128 + (src_is_mem ? 32 * 5 : 32 * 4);
}

inline void EmitRecipSave(Xbyak::CodeGenerator& c, const RecipRegs& r) {
    using namespace Xbyak::util;
    c.lea(rsp, ptr[rsp - RecipRspDisp(r.src_is_mem)]);
    c.vmovups(ptr[rsp], r.s1.cvt256());
    c.vmovups(ptr[rsp + 32], r.s2.cvt256());
    c.vmovups(ptr[rsp + 64], r.s3.cvt256());
    c.vmovups(ptr[rsp + 96], r.nan_mask.cvt256());
    if (r.src_is_mem) {
        c.vmovups(ptr[rsp + 128], r.src_storage.cvt256());
    }
    c.pushfq();
    c.push(rax);
    c.push(rcx);
}

inline void EmitRecipRestore(Xbyak::CodeGenerator& c, const RecipRegs& r) {
    using namespace Xbyak::util;
    c.pop(rcx);
    c.pop(rax);
    c.popfq();
    if (r.src_is_mem) {
        c.vmovups(r.src_storage.cvt256(), ptr[rsp + 128]);
    }
    c.vmovups(r.nan_mask.cvt256(), ptr[rsp + 96]);
    c.vmovups(r.s3.cvt256(), ptr[rsp + 64]);
    c.vmovups(r.s2.cvt256(), ptr[rsp + 32]);
    c.vmovups(r.s1.cvt256(), ptr[rsp]);
    c.lea(rsp, ptr[rsp + RecipRspDisp(r.src_is_mem)]);
}

/// The computation. `quiet_nan`: NaN lanes return the input with the quiet bit set (what AMD and Intel hardware do);
/// false keeps the input unchanged (the stock XOR patch). The Table path always quiets.
inline void EmitRecipCore(Xbyak::CodeGenerator& c, RecipRegs r, EmitPath path, bool rsqrt, bool vex, bool quiet_nan,
                          const RecipEmitTables& t) {
    using namespace Xbyak::util;
    const auto make_quiet = [&](const Xbyak::Xmm& out, const Xbyak::Xmm& from) {
        c.vpcmpeqd(out, out, out);
        c.vpsrld(out, out, 31);
        c.vpslld(out, out, 22); // 0x00400000 per lane
        c.vpor(out, out, from);
    };
    if (path == EmitPath::Table) {
        c.mov(rax, reinterpret_cast<std::uint64_t>(t.result_table));
        c.vpsrld(r.s1, r.src, 11);
        c.vpcmpeqd(r.s2, r.s2, r.s2);
        c.vgatherdps(r.s3, ptr[rax + r.s1 * 4], r.s2);
        c.vcmpunordps(r.nan_mask, r.src, r.src);
        make_quiet(r.s2, r.src);
        c.vblendvps(r.s3, r.s3, r.s2, r.nan_mask);
        if (vex) {
            c.vmovaps(r.dst, r.s3); // VEX: upper bits of the destination are zeroed, as by the instruction
        } else {
            c.movaps(r.dst, r.s3); // legacy SSE: upper bits kept
        }
        return;
    }
    c.mov(rax, reinterpret_cast<std::uint64_t>(t.index_table));
    c.mov(rcx, reinterpret_cast<std::uint64_t>(t.xor_values));
    // Find NaNs in source. In non-VEX forms this zeroes the top elements, so the final vblendvps keeps dst's top bits.
    c.vcmpunordps(r.nan_mask, r.src, r.src);
    c.vpcmpeqd(r.s2, r.s2, r.s2);
    c.vpsrld(r.s3, r.src, 11);
    c.vgatherdps(r.s1, ptr[rax + r.s3], r.s2);
    c.vpslld(r.s1, r.s1, 24);
    c.vpsrld(r.s1, r.s1, 24);
    c.vpcmpeqd(r.s2, r.s2, r.s2); // vgather clears the mask
    c.vgatherdps(r.s3, ptr[rcx + r.s1 * 4], r.s2);
    if (r.dst == r.src) {
        // The instruction overwrites the source, which the NaN merge still needs.
        c.vmovaps(r.s1, r.src);
        r.src = r.s1;
    }
    if (vex) {
        if (rsqrt) {
            c.vrsqrtps(r.dst, r.src);
        } else {
            c.vrcpps(r.dst, r.src);
        }
        c.vxorps(r.dst, r.dst, r.s3);
    } else {
        if (rsqrt) {
            c.rsqrtps(r.dst, r.src);
        } else {
            c.rcpps(r.dst, r.src);
        }
        c.xorps(r.dst, r.s3);
    }
    Xbyak::Xmm nan_source = r.src;
    if (quiet_nan) {
        make_quiet(r.s2, r.src);
        nan_source = r.s2;
    }
    c.vblendvps(r.dst.cvt256(), r.dst.cvt256(), nan_source.cvt256(), r.nan_mask);
}

} // namespace Core::CpuMathDet
