// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// hle_trace.cpp -- TRACE ONLY (JSTARS_HLE_TRACE=<lib prefix>[,<prefix>...], off by default): logs the calls the game
// makes into the HLE functions of the listed libraries (core/tls.h HostCallWrapperImpl), with the arguments (pointers
// also show the u32 they point at after the call), the return value, the guest caller (as an eboot offset when it is in
// the eboot) and the game's scene (menu probe: scene manager [eboot+0x7e7060] +0x214 scene id, +0x218 scene vtable,
// main menu cursor +0x64). A call repeated with the same caller and return value is logged at its 1st, 2nd, 4th, 8th...
// time, so per-frame polls do not flood the log. Example: JSTARS_HLE_TRACE=libSceNp,libSceNet,libSceUserService,
// libSceMsgDialog,libSceErrorDialog,libSceCommonDialog,libSceSystemService,libSceSsl,libSceHttp

#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include <fmt/format.h>

#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/linker.h"
#include "core/tls.h"
#include "jstars/m0/m0.h"
#include "jstars/m0/m0_internal.h"

namespace Core {

namespace {

const std::vector<std::string>& Prefixes() {
    static const std::vector<std::string> list = [] {
        std::vector<std::string> out;
        const char* v = std::getenv("JSTARS_HLE_TRACE");
        if (v == nullptr || *v == '\0') {
            return out;
        }
        std::string cur;
        for (const char* p = v;; ++p) {
            if (*p == ',' || *p == '\0') {
                if (!cur.empty()) {
                    out.push_back(cur);
                }
                cur.clear();
                if (*p == '\0') {
                    break;
                }
            } else if (*p != ' ') {
                cur += *p;
            }
        }
        return out;
    }();
    return list;
}

std::string Scene() {
    double id = -1, vt = -1, cur = -1;
    const bool has_id = JStars::M0::ReadWatchValue("eboot+0x7e7060->0x214", "u32", &id);
    const bool has_vt = JStars::M0::ReadWatchValue("eboot+0x7e7060->0x218->0x0", "eoff", &vt);
    const bool has_cur = has_vt && static_cast<u64>(vt) == 0x7c1490 &&
                         JStars::M0::ReadWatchValue("eboot+0x7e7060->0x218->0x64", "u32", &cur);
    std::string s = has_id ? fmt::format("scene {}", static_cast<u64>(id)) : std::string("scene ?");
    if (has_vt) {
        s += fmt::format(" vt eboot+{:#x}", static_cast<u64>(vt));
    }
    if (has_cur) {
        s += fmt::format(" item {}", static_cast<u64>(cur));
    }
    return s;
}

std::string Caller(VAddr caller) {
    // module + offset (run-independent although the bases move)
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    for (s32 i = 0;; ++i) {
        Core::Module* m = linker->GetModule(i);
        if (m == nullptr) {
            break;
        }
        const VAddr base = m->GetBaseAddress();
        if (caller >= base && caller - base < m->aligned_base_size) {
            return fmt::format("{}+{:#x}", m->name, caller - base);
        }
    }
    return fmt::format("{:#x}", caller);
}

} // namespace

bool HleTraceWanted(const char* lib) {
    if (lib == nullptr) {
        return false;
    }
    const std::string l(lib);
    for (const auto& p : Prefixes()) {
        if (l.compare(0, p.size(), p) == 0) {
            return true;
        }
    }
    return false;
}

void HleTraceLog(const HleTraceSlot& slot, VAddr caller, const u64* args, int nargs, bool has_ret, u64 ret) {
    static std::mutex mutex;
    static std::map<std::tuple<const char*, VAddr, u64>, u64> seen;
    {
        std::scoped_lock lk(mutex);
        const u64 n = ++seen[{slot.name, caller, has_ret ? ret : 0}];
        if ((n & (n - 1)) != 0) {
            return;
        }
    }
    std::string a;
    for (int i = 0; i < nargs && i < 8; ++i) {
        if (i > 0) {
            a += ", ";
        }
        const u64 v = args[i];
        a += fmt::format("{:#x}", v);
        // a guest pointer: what it points at after the call (out values: state, flags, ids)
        if (v >= 0x10000 && v < 0x0000800000000000ull) {
            u32 at = 0;
            JStars::M0::ReadGuest(v, reinterpret_cast<u8*>(&at), sizeof(at)); // never faults (zeros outside)
            a += fmt::format("->{:#x}", at);
        }
    }
    u64 n_now = 0;
    {
        std::scoped_lock lk(mutex);
        n_now = seen[{slot.name, caller, has_ret ? ret : 0}];
    }
    LOG_WARNING(Lib_NpManager, "jstars hle: {} [{}] ({}){} from {} | {} | x{}", slot.name, slot.lib, a,
                has_ret ? fmt::format(" = {:#x}", ret) : std::string(), Caller(caller), Scene(), n_now);
}

} // namespace Core
