// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// mode_test.cpp -- the mode store (environment, launcher.json, default), the feature table (every
// feature tagged, the owner's Base list exact), Allows, and the handshake digest.

#include <cinttypes>
#include <cstdio>
#include <set>
#include <string>

#include "jstars/mode/mode.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Mode;

int main(int argc, char** argv) {
    Check::Init(argc, argv);

    { // names
        CHECK(Parse("base") == Mode::Base, "base");
        CHECK(Parse(" Enhanced\n") == Mode::Enhanced, "Enhanced with spaces");
        CHECK(Parse("ENHANCED") == Mode::Enhanced, "upper case");
        CHECK(!Parse(""), "empty");
        CHECK(!Parse("enhance"), "prefix");
        CHECK(!Parse("1"), "number");
        CHECK(std::string(Key(Mode::Base)) == "base" && std::string(Key(Mode::Enhanced)) == "enhanced",
              "keys");
        CHECK(Parse(Key(Mode::Base)) == Mode::Base && Parse(Key(Mode::Enhanced)) == Mode::Enhanced,
              "key round trip");
        CHECK(std::string(Name(Mode::Enhanced)) == "Enhanced", "name");
    }

    { // the table: complete, in order, unique keys, every feature has a tier and a line
        const auto t = Table();
        CHECK(static_cast<int>(t.size()) == kFeatureCount, "size %zu", t.size());
        std::set<std::string> keys;
        int base = 0, enhanced = 0;
        for (int i = 0; i < static_cast<int>(t.size()); ++i) {
            const auto& f = t[static_cast<size_t>(i)];
            CHECK(static_cast<int>(f.feature) == i, "order at %d", i);
            CHECK(f.key != nullptr && *f.key != '\0', "key at %d", i);
            CHECK(f.what != nullptr && *f.what != '\0', "what at %d", i);
            CHECK(keys.insert(f.key).second, "duplicate key %s", f.key);
            CHECK(&Info(f.feature) == &f, "Info(%s)", f.key);
            (f.tier == Mode::Base ? base : enhanced)++;
        }
        CHECK(base > 0 && enhanced > 0, "both tiers used: %d base, %d enhanced", base, enhanced);
        RESULT("features_base", "%d", base);
        RESULT("features_enhanced", "%d", enhanced);
    }

    { // the owner's ruling: these are Base ...
        for (const Feature f : {Feature::Netplay, Feature::NetplayScreens, Feature::NetplayPicks,
                                Feature::Resim, Feature::Synctest, Feature::FrameClock,
                                Feature::Telemetry, Feature::AmdMathFix, Feature::OfflineSafety,
                                Feature::EmulatorFixes, Feature::SupportBundle, Feature::Launcher}) {
            CHECK(Info(f).tier == Mode::Base, "%s must be Base", Info(f).key);
            CHECK(Allows(Mode::Base, f) && Allows(Mode::Enhanced, f), "%s allowed in both", Info(f).key);
        }
        // ... and these are Enhanced
        for (const Feature f : {Feature::HubProfiles, Feature::HubRanked, Feature::HubRooms,
                                Feature::GhostCpu, Feature::HdTextures, Feature::NewFighter,
                                Feature::VisualUpgrades, Feature::GameplayChanges,
                                Feature::RunAhead}) {
            CHECK(Info(f).tier == Mode::Enhanced, "%s must be Enhanced", Info(f).key);
            CHECK(!Allows(Mode::Base, f), "%s blocked in Base", Info(f).key);
            CHECK(Allows(Mode::Enhanced, f), "%s allowed in Enhanced", Info(f).key);
        }
        CHECK(!Allows(Mode::Enhanced, Feature::Count), "Count is not a feature");
        CHECK(!Allows(Mode::Base, static_cast<Feature>(200)), "out of range");
    }

    { // the store: JSTARS_MODE, then launcher.json, then Base
        const std::string file_enh = R"({"schema":1,"game_dir":"D:\\g","mode":"enhanced"})";
        const std::string file_base = R"({"mode":"base","online":true})";
        const std::string file_none = R"({"schema":1,"online":false})";

        auto r = Resolve(nullptr, std::nullopt);
        CHECK(r.mode == Mode::Base && r.source == Source::Default && r.note.empty(), "no file: Base");
        r = Resolve(nullptr, file_none);
        CHECK(r.mode == Mode::Base && r.source == Source::Default && r.note.empty(), "no key: Base");
        r = Resolve(nullptr, file_enh);
        CHECK(r.mode == Mode::Enhanced && r.source == Source::LauncherFile, "file enhanced");
        r = Resolve("", file_enh);
        CHECK(r.mode == Mode::Enhanced && r.source == Source::LauncherFile, "empty env ignored");
        r = Resolve("base", file_enh);
        CHECK(r.mode == Mode::Base && r.source == Source::Env, "env wins over file");
        r = Resolve("enhanced", file_base);
        CHECK(r.mode == Mode::Enhanced && r.source == Source::Env, "env enhanced");
        r = Resolve("turbo", file_enh);
        CHECK(r.mode == Mode::Enhanced && r.source == Source::LauncherFile && !r.note.empty(),
              "bad env falls to file with a note: %s", r.note.c_str());
        r = Resolve(nullptr, std::string("{not json"));
        CHECK(r.mode == Mode::Base && r.source == Source::Default && !r.note.empty(), "bad file");
        r = Resolve(nullptr, std::string(R"({"mode":"ultra"})"));
        CHECK(r.mode == Mode::Base && !r.note.empty(), "unknown mode: %s", r.note.c_str());
        r = Resolve(nullptr, std::string(R"({"mode":1})"));
        CHECK(r.mode == Mode::Base && !r.note.empty(), "number mode");
        r = Resolve(nullptr, std::string(R"({"mode":null})"));
        CHECK(r.mode == Mode::Base && r.note.empty(), "null mode");
        r = Resolve(nullptr, std::string("\xEF\xBB\xBF") + file_enh);
        CHECK(r.mode == Mode::Enhanced, "UTF-8 BOM");
        r = Resolve(nullptr, std::string("[1,2]"));
        CHECK(r.mode == Mode::Base && !r.note.empty(), "array file");
        CHECK(std::string(SourceName(Source::Env)) == "JSTARS_MODE", "source name");
    }

    { // handshake digest: differs by mode, stable, folds with the other settings
        const uint64_t b = HandshakeDigest(Mode::Base), e = HandshakeDigest(Mode::Enhanced);
        CHECK(b != e, "modes differ");
        CHECK(b == HandshakeDigest(Mode::Base), "stable");
        CHECK(b != 0 && e != 0, "non-zero");
        const uint64_t fb = FoldConfigDigest(0, Mode::Base), fe = FoldConfigDigest(0, Mode::Enhanced);
        CHECK(fb != fe, "fold differs by mode");
        CHECK(FoldConfigDigest(1, Mode::Base) != fb, "fold keeps the other settings");
        CHECK(FoldConfigDigest(0x1234, Mode::Base) == FoldConfigDigest(0x1234, Mode::Base), "fold stable");
        RESULT("digest_base", "0x%016" PRIX64, b);
        RESULT("digest_enhanced", "0x%016" PRIX64, e);
        RESULT("config_digest_fold0_base", "0x%016" PRIX64, fb);
        RESULT("config_digest_fold0_enhanced", "0x%016" PRIX64, fe);
    }

    return Check::Finish("mode_test");
}
