// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// online_mode_flip.h -- native Online Battle mode, phase B1 (JSTARS_NETPLAY_NATIVE_ONLINE=1, default off).
//
// At the battle's mode factory (eboot 0x9fb10) a Free Battle battle (G+4 == 1) is turned into an Online battle
// (G+4 = 2): the game's own room records R and the battle players' net slots / member ids are written the way the
// game's online builder 0x1d96d0 writes them, so the mode factory builds the ONLINE mode object (vptr 0x7b8070) and the
// battle shows one view (this PC's own fighter, `me`) with the solo HUD. The online mode's pad take (vtable slot 4) is
// replaced: it fills the per-slot records from the local pads (B1 stub, see below) and never waits for the game's
// share pad; the game's net error reports are dropped while a flipped battle is up.
//
// B1 is one instance: member id k+1 = the k-th human in placement order (team 0 first), `me` = the battle player of
// member JSTARS_NETPLAY_NATIVE_ME (default 1). TEMPORARY STUB: the pad take converts the local pad of port k (the
// last ScePad state this PC read for it) into the game's 12-byte command sample; the core lane's input sink
// (branch native-online-core) replaces it with the netcore inputs.
// Addresses: online_mode_addr.h. Every hook checks the bytes it replaces and stays off (logged) on a mismatch.
#pragma once

#include <cstdint>

namespace Libraries::Pad {
struct OrbisPadData;
}

namespace JStars::Net::OnlineModeFlip {

// JSTARS_NETPLAY_NATIVE_ONLINE == "1".
bool On();

// Every scePadRead (main pad path, after scripts / netplay injection): installs the hooks once the eboot is loaded,
// keeps the newest pad state per port for the B1 stub, and logs the scene keys and the fighter controllers.
void OnPadRead(int pad_index, bool boundary, const Libraries::Pad::OrbisPadData* data, int count);

} // namespace JStars::Net::OnlineModeFlip
