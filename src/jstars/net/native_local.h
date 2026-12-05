// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// native_local.h -- per-PC state in a native Online Battle (native_online.h): guest memory ranges that legitimately
// differ between the two PCs (`me`, per-view camera / matrix caches, per-PC HUD, the game's share pad state). They
// are never hashed or compared across PCs, and a rewind gives this PC back its OWN value:
//   Keep       never saved or restored: the live value stays (the snapshot engine excludes the range; use it for
//              state that must not go back in time, e.g. the game's network layer).
//   SaveLocal  saved with every frame and restored on rewind, from this PC's own copy (Store below), but still
//              excluded from the engine's hashed / compared bytes.
// Where they are left out: the snapshot region set (RegionSet::ExcludeRange, resim_link Configure), the fight-state
// item hashes (Mask, rewind_common FightHashes), the delay-based sync check and seeds (MaskedRead / PreservingWrite in
// game_link), so the cross-PC desync check never sees them. The match-settings digest never contains per-PC values
// (native_online.h ConfigWord: only the table version).
// Pure, host-tested (tests/native_local_test.cpp, resim/tests/native_local_snapshot_test.cpp).
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace JStars::Net::NativeLocal {

enum class Mode : uint8_t { Keep, SaveLocal };
const char* ToString(Mode m);

struct Range {
    std::string name;
    uint64_t addr = 0;
    uint64_t size = 0;
    Mode mode = Mode::Keep;
};

class RangeSet {
public:
    /// False (and *err) for size 0 or an address range that wraps.
    bool Add(Range r, std::string* err = nullptr);
    /// Sorts; merges touching / overlapping ranges of the same mode; refuses an overlap of different modes.
    bool Finalize(std::string* err = nullptr);
    const std::vector<Range>& Ranges() const {
        return ranges_;
    }
    bool Empty() const {
        return ranges_.empty();
    }
    /// Zeroes every byte of buf (= guest [addr, addr + n)) that lies in a range; returns how many.
    uint64_t Mask(uint64_t addr, uint8_t* buf, uint64_t n) const;
    /// True when [addr, addr + n) touches a range.
    bool Overlaps(uint64_t addr, uint64_t n) const;
    uint64_t Bytes(Mode m) const;
    /// "me@0x1234+4 (save-local), sp@...": for logs (addresses are per-PC, never part of a digest).
    std::string Describe() const;

private:
    std::vector<Range> ranges_;
};

using ReadFn = std::function<bool(uint64_t addr, void* dst, size_t n)>;
using WriteFn = std::function<bool(uint64_t addr, const void* src, size_t n)>;

/// A read of [addr, addr + n) with the local bytes zeroed (what the cross-PC checks hash).
bool MaskedRead(const RangeSet& set, const ReadFn& read, uint64_t addr, void* dst, size_t n);
/// A write of [addr, addr + n) that keeps this PC's local bytes (the delay-based start-state seeds come from the
/// other PC): local bytes of src are replaced by the live ones before the write.
bool PreservingWrite(const RangeSet& set, const ReadFn& read, const WriteFn& write, uint64_t addr, const void* src,
                     size_t n);

/// SaveLocal ranges per saved frame. Frames are the snapshot engine's (resim_link OnSave / OnLoad).
class Store {
public:
    /// Copies every SaveLocal range at `frame` (drops frames >= frame first). False: a range was not readable (the
    /// frame is then not saved: Restore refuses it).
    bool Save(int32_t frame, const RangeSet& set, const ReadFn& read);
    /// Writes `frame`'s copies back. False: not saved (nothing written) or a write failed.
    bool Restore(int32_t frame, const RangeSet& set, const WriteFn& write) const;
    bool Has(int32_t frame) const;
    void DiscardBefore(int32_t frame);
    void DropAfter(int32_t frame);
    void Clear() {
        frames_.clear();
    }
    size_t Frames() const {
        return frames_.size();
    }

private:
    struct Saved {
        int32_t frame = -1;
        std::vector<uint8_t> bytes; // the SaveLocal ranges in set order
    };
    std::deque<Saved> frames_;
};

// ---- the process-wide set (glue: resolved at the online battle's start; empty otherwise) ----------------------------

/// The current set (never null; empty when native online is off or nothing is resolved).
std::shared_ptr<const RangeSet> Current();
void SetCurrent(std::shared_ptr<const RangeSet> set);
/// Mask() with Current(): rewind_common FightHashes and the sync check call it.
uint64_t MaskCurrent(uint64_t addr, uint8_t* buf, uint64_t n);

} // namespace JStars::Net::NativeLocal
