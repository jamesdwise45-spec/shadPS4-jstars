// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of src/jstars/online/session_save.h: the shared save of a linked lobby session. Path rules, the archive,
// base64 (strict), refusals of hostile archives. Built with -DSESSION_SAVE_IO (plus session_save.cpp and zlib; the
// online host-test script builds only the pure part) it also round-trips files: host save -> blob -> stash -> PrepareRoot,
// the minimal-save fallback, the offline start that must not take a stash, CleanUp. No game.
#include "../session_save.h"

#include <cstdio>
#include <string>
#include <vector>
#ifdef SESSION_SAVE_IO
#include <fstream>
#include <iterator>
#endif

static int fails = 0, checks = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(c)) {                                                                                                    \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);                                                           \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

using namespace JStars::Online::SessionSave;

#ifdef SESSION_SAVE_IO
namespace fs = std::filesystem;
static void Put(const fs::path& p, const std::string& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}
static std::string Get(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
#endif

int main(int argc, char** argv) {
    // paths
    CHECK(SafeRelPath("CUSA01593/SYSTEM-DATA/SAVE-DATA.DAT"));
    CHECK(SafeRelPath("a") && SafeRelPath("a.b/c_d-e"));
    CHECK(!SafeRelPath("") && !SafeRelPath("/a") && !SafeRelPath("a/") && !SafeRelPath("a//b"));
    CHECK(!SafeRelPath("../a") && !SafeRelPath("a/../b") && !SafeRelPath("a/./b") && !SafeRelPath(".."));
    CHECK(!SafeRelPath("C:/a") && !SafeRelPath("a\\b") && !SafeRelPath("a b") && !SafeRelPath("a\nb"));
    CHECK(!SafeRelPath(std::string(kMaxPath + 1, 'a')) && SafeRelPath(std::string(kMaxPath, 'a')));
    // Windows device names: any case, with or without an extension, trailing dots / spaces; any part of the path
    for (const char* d : {"CON", "PRN", "AUX", "NUL", "con", "Nul", "aUx", "COM1", "com9", "LPT1", "lpt9", "CON.txt",
                          "nul.tar.gz", "Com3.DAT", "AUX.", "NUL..", "PRN. ", "CON .", "LPT5 ", "a/NUL", "NUL/a",
                          "CUSA01593/SAVEDATA/com1.bin", "a/b/lpt2.x.y"})
        CHECK(!SafeRelPath(d));
    for (const char* d : {"CONX", "CONSOLE", "NULL", "AUXX", "COM0", "LPT0", "COM10", "LPT", "COM", "xCON", "CON_a",
                          "a.CON", "PRNa.txt", "com1x.bin", "CUSA01593/SAVEDATA/CON1.DAT"})
        CHECK(SafeRelPath(d));
    CHECK(WindowsDeviceName("cOm7.anything") && !WindowsDeviceName("COM") && !WindowsDeviceName("comA"));
    // trailing dots / spaces: Windows strips them, so "a." would alias "a"
    CHECK(!SafeRelPath("a.") && !SafeRelPath("a..") && !SafeRelPath("dir./a") && !SafeRelPath("a/b.") &&
          !SafeRelPath("a ") && SafeRelPath("a.b") && SafeRelPath(".a"));
    CHECK(Travels("CUSA01593/SYSTEM-DATA/sce_sys/param.sfo"));
    CHECK(!Travels("CUSA01593/SYSTEM-DATA/sce_sys/icon0.png") && !Travels("X/icon0.PNG"));
    CHECK(!Travels("CUSA01593/SYSTEM-DATA/sce_sys/corrupted"));

    // base64 against known values, strictness
    CHECK(Base64Encode("") == "" && Base64Encode("f") == "Zg==" && Base64Encode("fo") == "Zm8=" &&
          Base64Encode("foo") == "Zm9v" && Base64Encode("foobar") == "Zm9vYmFy");
    {
        std::string all;
        for (int i = 0; i < 256; ++i)
            all.push_back(static_cast<char>(i));
        for (size_t n = 0; n <= all.size(); n += 37) {
            std::string back;
            const std::string part = all.substr(0, n);
            CHECK(n == 0 || (Base64Decode(Base64Encode(part), &back) && back == part));
        }
        std::string back;
        CHECK(!Base64Decode("", &back) && !Base64Decode("Zg=", &back) && !Base64Decode("Z===", &back));
        CHECK(!Base64Decode("Zg==Zg==", &back) && !Base64Decode("Zm9v\n", &back) && !Base64Decode("Zm-v", &back));
        CHECK(!Base64Decode("Zg=a", &back));
        CHECK(Base64Decode("Zg==", &back) && back == "f");
    }

    // archive round trip and refusals
    {
        std::vector<File> in = {{"CUSA01593/SYSTEM-DATA/SAVE-DATA.DAT", std::string(2000, '\0') + "x"},
                                {"CUSA01593/SYSTEM-DATA/sce_sys/param.sfo", "PSF\x01"}};
        const std::string a = Pack(in);
        std::vector<File> out;
        CHECK(Unpack(a, &out).empty() && out.size() == 2 && out[0].path == in[0].path &&
              out[0].bytes == in[0].bytes && out[1].bytes == in[1].bytes);
        CHECK(!Unpack(a.substr(0, a.size() - 1), &out).empty()); // cut short
        CHECK(!Unpack(a + "z", &out).empty());                   // trailing bytes
        CHECK(!Unpack("JSS2" + a.substr(4), &out).empty());      // magic
        CHECK(!Unpack(Pack({}), &out).empty());                  // no files
        CHECK(!Unpack(Pack({{"../evil", "x"}}), &out).empty());  // traversal
        CHECK(!Unpack(Pack({{"C:/evil", "x"}}), &out).empty());
        CHECK(!Unpack(Pack({{"CUSA01593/NUL", "x"}}), &out).empty());     // device names
        CHECK(!Unpack(Pack({{"CUSA01593/com1.dat", "x"}}), &out).empty());
        CHECK(!Unpack(Pack({{"Lpt9. /a", "x"}}), &out).empty());
        CHECK(!Unpack(Pack({{"a", "1"}, {"aux.bin", "2"}}), &out).empty());
        CHECK(!Unpack(Pack({{"save.", "x"}}), &out).empty());           // trailing dot
        CHECK(!Unpack(Pack({{"a/icon0.png", "x"}}), &out).empty());
        CHECK(!Unpack(Pack({{"a", "1"}, {"a", "2"}}), &out).empty()); // same path twice
        CHECK(!Unpack(Pack({{"a", "1"}, {"A", "2"}}), &out).empty()); // same file on Windows
        CHECK(!Unpack(Pack({{"CUSA01593/SaveData/x.DAT", "1"}, {"cusa01593/savedata/X.dat", "2"}}), &out).empty());
        // only the game's own two save files, at sane sizes (PRERELEASE S5)
        const std::string dat = "CUSA01593/SYSTEM-DATA/SAVE-DATA.DAT", sfo = "CUSA01593/SYSTEM-DATA/sce_sys/param.sfo";
        CHECK(Unpack(Pack({{dat, "1"}}), &out).empty() && out.size() == 1);
        CHECK(Unpack(Pack({{"cusa01593/system-data/save-data.dat", "1"}}), &out).empty());   // Windows names
        CHECK(!Unpack(Pack({{"a", "1"}, {"ab", "2"}, {"b", "3"}}), &out).empty());
        CHECK(!Unpack(Pack({{dat, "1"}, {"CUSA01593/SYSTEM-DATA/evil.exe", "2"}}), &out).empty());
        CHECK(!Unpack(Pack({{"CUSA01593/SYSTEM-DATA/sce_sys/keystone", "1"}}), &out).empty());
        CHECK(!Unpack(Pack({{"OTHER0001/SYSTEM-DATA/SAVE-DATA.DAT", "1"}}), &out).empty());
        CHECK(Unpack(Pack({{dat, std::string(kMaxSaveDat, 'a')}, {sfo, std::string(kMaxParamSfo, 'b')}}), &out).empty());
        CHECK(!Unpack(Pack({{dat, std::string(kMaxSaveDat + 1, 'a')}}), &out).empty());
        CHECK(!Unpack(Pack({{sfo, std::string(kMaxParamSfo + 1, 'b')}}), &out).empty());
        CHECK(ExpectedFile(dat, 0) && ExpectedFile(sfo, 10) && !ExpectedFile("CUSA01593/SYSTEM-DATA/x", 1));
        std::vector<File> many(kMaxFiles + 1);
        for (size_t i = 0; i < many.size(); ++i)
            many[i].path = "f" + std::to_string(i);
        CHECK(!Unpack(Pack(many), &out).empty());
        CHECK(!Unpack(Pack({{"big", std::string(kMaxRawBytes + 1, 'a')}}), &out).empty());
        CHECK(!Unpack(Pack({{"big", std::string(kMaxRawBytes, 'a')}}), &out).empty());   // not a save file
        // a size field that claims more than is there
        std::string lie = Pack({{dat, "xyz"}});
        lie[4 + 4 + 4 + dat.size() + 3] = static_cast<char>(0x7F);
        CHECK(!Unpack(lie, &out).empty());
    }

#ifdef SESSION_SAVE_IO
    {
        const fs::path t = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() / "session_save_test";
        fs::remove_all(t);
        const fs::path host_savedata = t / "host" / "1000" / "savedata";
        const std::string dat = std::string(199990, '\0') + "progress!!";
        Put(host_savedata / "CUSA01593" / "SYSTEM-DATA" / "SAVE-DATA.DAT", dat);
        Put(host_savedata / "CUSA01593" / "SYSTEM-DATA" / "sce_sys" / "param.sfo", std::string(1596, '\x07'));
        Put(host_savedata / "CUSA01593" / "SYSTEM-DATA" / "sce_sys" / "icon0.png", std::string(32214, '\x55'));
        Put(host_savedata / "CUSA01593" / "SYSTEM-DATA" / "notes.txt", "not a save file");
        Put(host_savedata / "OTHER0001" / "X" / "a.dat", "other game");
        std::string why;
        const std::string blob = MakeBlob(host_savedata, "CUSA01593", &why);
        std::printf("  blob %zu characters (%s)\n", blob.size(), why.c_str());
        CHECK(!blob.empty() && why.empty() && blob.size() <= kMaxBlobChars);
        CHECK(MakeBlob(host_savedata, "NOPE00000", &why).empty() && !why.empty());
        CHECK(MakeBlob(host_savedata, "../host", &why).empty());

        // lobby game stashes, launcher prepares a linked start
        const fs::path sessions = t / "user" / "jstars" / "sessions";
        const fs::path prev = sessions / "s1", work = t / "user" / "jstars" / "session_save";
        const std::string sid = "0123456789abcdef0123456789abcdef", sid2 = "fedcba9876543210fedcba9876543210";
        CHECK(!StashBlob(prev, "not-a-sid", blob) && !fs::exists(prev / kStashFile));
        CHECK(StashBlob(prev, sid, blob) && fs::exists(prev / kStashFile));
        std::string note;
        fs::path root = PrepareRoot(prev, sid, work, t / "none", true, &note);
        CHECK(root == work / "root" && !fs::exists(prev / kStashFile));
        CHECK(Get(root / "CUSA01593" / "SYSTEM-DATA" / "SAVE-DATA.DAT") == dat);
        CHECK(fs::file_size(root / "CUSA01593" / "SYSTEM-DATA" / "sce_sys" / "param.sfo") == 1596);
        CHECK(!fs::exists(root / "CUSA01593" / "SYSTEM-DATA" / "sce_sys" / "icon0.png"));
        CHECK(!fs::exists(root / "OTHER0001"));
        CHECK(!fs::exists(root / "CUSA01593" / "SYSTEM-DATA" / "notes.txt"));   // only the expected files travel
        // the host's own save is untouched
        CHECK(Get(host_savedata / "CUSA01593" / "SYSTEM-DATA" / "SAVE-DATA.DAT") == dat);

        // return relaunch (offline, no stash): the copy goes, no redirect
        root = PrepareRoot(sessions / "s2", "", work, t / "none", false, &note);
        CHECK(root.empty() && !fs::exists(work));
        // an offline start never takes a stash left by a refused hand-off
        CHECK(StashBlob(prev, sid, blob));
        root = PrepareRoot(prev, "", work, t / "none", false, &note);
        CHECK(root.empty() && !fs::exists(prev / kStashFile) && !fs::exists(work));
        // another session's linked start never takes it either (PRERELEASE S3): an empty session save, not the stash
        CHECK(StashBlob(prev, sid, blob));
        root = PrepareRoot(prev, sid2, work, t / "none", true, &note);
        CHECK(root == work / "root" && fs::is_empty(root) && !fs::exists(prev / kStashFile));
        CHECK(note.find("stale") != std::string::npos);
        // DropStash: a refused hand-off
        CHECK(StashBlob(prev, sid, blob));
        DropStash(prev);
        CHECK(!fs::exists(prev / kStashFile));
        // a refused blob: an empty session save (never the real one)
        Put(prev / kStashFile, sid + "\nnot base64!");
        root = PrepareRoot(prev, sid, work, t / "none", true, &note);
        CHECK(root == work / "root" && fs::is_empty(root) && note.find("refused") != std::string::npos);
        // join-by-code with a minimal save shipped
        const fs::path minimal = t / "exe" / "user" / "minimal_save";
        Put(minimal / "CUSA01593" / "SYSTEM-DATA" / "SAVE-DATA.DAT", "minimal");
        root = PrepareRoot(sessions / "s3", "", work, minimal, true, &note);
        CHECK(root == work / "root" && Get(root / "CUSA01593" / "SYSTEM-DATA" / "SAVE-DATA.DAT") == "minimal");
        // join-by-code without one: an EMPTY session save folder (the game makes a fresh save), never the real save
        root = PrepareRoot(sessions / "s3", "", work, t / "none", true, &note);
        CHECK(root == work / "root" && fs::is_directory(root) && fs::is_empty(root) &&
              note.find("empty") != std::string::npos);
        // garbage that decodes but is not zlib
        CHECK(!WriteRoot("AAAA", work / "x").empty() && !fs::exists(work / "x"));
        // CleanUp: the copy and every stash
        CHECK(StashBlob(sessions / "s4", sid, blob));
        PrepareRoot(sessions / "s3", "", work, minimal, true, &note);
        CleanUp(work, sessions);
        CHECK(!fs::exists(work) && !fs::exists(sessions / "s4" / kStashFile) && !fs::exists(prev / kStashFile));
        fs::remove_all(t);
    }
#else
    (void)argc;
    (void)argv;
#endif

    std::printf("session_save_test: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
