// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// session_save.cpp -- files and zlib for session_save.h (the shared save of a linked lobby session).
#include "jstars/online/session_save.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <system_error>

#include <zlib.h>

namespace JStars::Online::SessionSave {
namespace fs = std::filesystem;

namespace {

std::string U8(const fs::path& p) {
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

fs::path FromU8(const std::string& s) {
    return fs::path(std::u8string(s.begin(), s.end()));
}

bool ReadFile(const fs::path& p, size_t max, std::string* out) {
    std::error_code ec;
    const auto size = fs::file_size(p, ec);
    if (ec || size > max)
        return false;
    std::ifstream f(p, std::ios::binary);
    if (!f)
        return false;
    out->assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return f.good() || f.eof();
}

bool WriteFile(const fs::path& p, const std::string& bytes) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f)
        return false;
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return f.good();
}

// Every file under base/<top> that travels, paths relative to base ('/' separated), sorted.
std::string CollectFiles(const fs::path& base, const std::string& top, std::vector<File>* out) {
    out->clear();
    std::error_code ec;
    const fs::path dir = base / FromU8(top);
    if (!fs::is_directory(dir, ec))
        return "no save folder";
    size_t total = 0;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        std::error_code e2;
        if (!it->is_regular_file(e2))
            continue;
        std::string rel = U8(fs::relative(it->path(), base, e2));
        if (e2)
            return "cannot read the save folder";
        std::replace(rel.begin(), rel.end(), '\\', '/');
        if (!Travels(rel) || !ExpectedFile(rel, 0))
            continue; // only the game's own save files travel
        File f;
        f.path = rel;
        if (!ReadFile(it->path(), kMaxRawBytes, &f.bytes))
            return "cannot read " + rel;
        if (!ExpectedFile(rel, f.bytes.size()))
            return "save too large";
        total += f.bytes.size();
        if (total > kMaxRawBytes || out->size() >= kMaxFiles)
            return "save too large";
        out->push_back(std::move(f));
    }
    if (ec)
        return "cannot read the save folder";
    if (out->empty())
        return "no save files";
    std::sort(out->begin(), out->end(), [](const File& a, const File& b) { return a.path < b.path; });
    return {};
}

bool Deflate(const std::string& in, std::string* out) {
    uLongf n = compressBound(static_cast<uLong>(in.size()));
    out->resize(n);
    if (compress2(reinterpret_cast<Bytef*>(out->data()), &n, reinterpret_cast<const Bytef*>(in.data()),
                  static_cast<uLong>(in.size()), 9) != Z_OK)
        return false;
    out->resize(n);
    return true;
}

// Bounded inflate: refuses anything that unpacks past kMaxRawBytes + the archive's own headers.
bool Inflate(const std::string& in, std::string* out) {
    const size_t cap = kMaxRawBytes + kMaxFiles * (8 + kMaxPath) + 8;
    z_stream z{};
    if (inflateInit(&z) != Z_OK)
        return false;
    out->clear();
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    z.avail_in = static_cast<uInt>(in.size());
    char buf[16384];
    int r = Z_OK;
    while (r == Z_OK) {
        z.next_out = reinterpret_cast<Bytef*>(buf);
        z.avail_out = sizeof(buf);
        r = inflate(&z, Z_NO_FLUSH);
        if (r != Z_OK && r != Z_STREAM_END)
            break;
        out->append(buf, sizeof(buf) - z.avail_out);
        if (out->size() > cap) {
            r = Z_MEM_ERROR;
            break;
        }
        if (r == Z_OK && z.avail_in == 0 && z.avail_out != 0) {
            r = Z_DATA_ERROR; // input ended before the stream did
            break;
        }
    }
    inflateEnd(&z);
    return r == Z_STREAM_END;
}

std::string WriteFiles(const std::vector<File>& files, const fs::path& root) {
    std::error_code ec;
    fs::remove_all(root, ec);
    for (const File& f : files) {
        const fs::path p = root / FromU8(f.path);
        fs::create_directories(p.parent_path(), ec);
        if (ec || !WriteFile(p, f.bytes))
            return "cannot write " + f.path;
    }
    return {};
}

} // namespace

std::string MakeBlob(const fs::path& savedata_dir, const std::string& serial, std::string* why) {
    std::string w;
    std::string blob;
    std::vector<File> files;
    std::string z;
    if (!SafeRelPath(serial) || serial.find('/') != std::string::npos) {
        w = "bad serial";
    } else if (w = CollectFiles(savedata_dir, serial, &files); w.empty()) {
        if (!Deflate(Pack(files), &z)) {
            w = "compression failed";
        } else {
            blob = Base64Encode(z);
            if (blob.size() > kMaxBlobChars) {
                w = "save too large to send (" + std::to_string(blob.size()) + " characters)";
                blob.clear();
            }
        }
    }
    if (why)
        *why = w;
    return blob;
}

bool IsSid(const std::string& sid) {
    return sid.size() == 32 && sid.find_first_not_of("0123456789abcdef") == std::string::npos;
}

bool StashBlob(const fs::path& session_dir, const std::string& sid, const std::string& blob) {
    if (blob.empty() || blob.size() > kMaxBlobChars || !IsSid(sid))
        return false;
    std::error_code ec;
    fs::create_directories(session_dir, ec);
    const fs::path tmp = session_dir / (std::string(kStashFile) + ".tmp");
    if (!WriteFile(tmp, sid + "\n" + blob))
        return false;
    fs::rename(tmp, session_dir / kStashFile, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

std::string WriteRoot(const std::string& blob, const fs::path& root) {
    std::string z, raw;
    std::vector<File> files;
    if (blob.size() > kMaxBlobChars || !Base64Decode(blob, &z))
        return "not base64";
    if (!Inflate(z, &raw))
        return "not zlib";
    if (std::string why = Unpack(raw, &files); !why.empty())
        return why;
    return WriteFiles(files, root);
}

void DropStash(const fs::path& session_dir) {
    std::error_code ec;
    if (session_dir.empty())
        return;
    fs::remove(session_dir / kStashFile, ec);
    fs::remove(session_dir / (std::string(kStashFile) + ".tmp"), ec);
}

fs::path PrepareRoot(const fs::path& prev_session_dir, const std::string& sid, const fs::path& work,
                     const fs::path& minimal, bool linked, std::string* note, std::string* save_id,
                     bool* host_save_unusable) {
    std::error_code ec;
    std::string id;
    bool unusable = false;
    const fs::path root = work / "root";
    std::string text, blob;
    const fs::path stash = prev_session_dir.empty() ? fs::path() : prev_session_dir / kStashFile;
    // only a linked start of the session the stash names takes it: an offline start, or another session after a refused
    // hand-off, never runs on it
    bool have_stash = false;
    bool other_session = false;
    if (!stash.empty() && ReadFile(stash, kMaxBlobChars + 64, &text)) {
        const size_t nl = text.find('\n');
        if (nl != std::string::npos && IsSid(sid) && text.compare(0, nl, sid) == 0) {
            blob = text.substr(nl + 1);
            have_stash = linked;
        } else {
            other_session = true;
        }
    }
    DropStash(prev_session_dir); // used once
    std::string n = other_session ? "a stale shared save (another session) was dropped" : "";
    fs::path out;
    if (have_stash) {
        if (std::string why = WriteRoot(blob, root); why.empty()) {
            n = "the host's save for this session";
            out = root;
            id = SaveId("host", blob);
        } else {
            // no fallback: the other PC starts from the host's save (PRERELEASE follow-up: different saves never start)
            n = "the host's save could not be used (" + why + "): the match is not started";
            unusable = true;
        }
    }
    if (out.empty() && linked && !unusable && !minimal.empty()) {
        // join-by-code, or a refused blob: the release's minimal save when one is shipped
        std::vector<File> files;
        std::vector<File> all;
        for (auto it = fs::directory_iterator(minimal, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            std::error_code e2;
            if (!it->is_directory(e2))
                continue;
            if (CollectFiles(minimal, U8(it->path().filename()), &files).empty())
                all.insert(all.end(), files.begin(), files.end());
        }
        if (!all.empty() && all.size() <= kMaxFiles && WriteFiles(all, root).empty()) {
            n += std::string(n.empty() ? "" : "; ") + "the minimal save";
            out = root;
            std::sort(all.begin(), all.end(), [](const File& a, const File& b) { return a.path < b.path; });
            id = SaveId("minimal", Pack(all));
        }
    }
    if (out.empty() && linked && !unusable) {
        // no host save: an EMPTY session save folder (the game makes a fresh save there); never the players' own saves
        fs::remove_all(root, ec);
        fs::create_directories(root, ec);
        if (!ec && fs::is_directory(root, ec)) {
            n += std::string(n.empty() ? "" : "; ") + "an empty session save (the game makes a fresh one)";
            out = root;
            id = "none";
        } else {
            n += std::string(n.empty() ? "" : "; ") + "the session save folder could not be made";
        }
    }
    if (out.empty()) {
        fs::remove_all(work, ec);
        if (n.empty())
            n = "no session save";
    }
    if (note)
        *note = n;
    if (save_id)
        *save_id = out.empty() ? std::string() : id;
    if (host_save_unusable)
        *host_save_unusable = unusable;
    return out;
}

void CleanUp(const fs::path& work, const fs::path& sessions_dir) {
    std::error_code ec;
    fs::remove_all(work, ec);
    for (auto it = fs::directory_iterator(sessions_dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::error_code e2;
        fs::remove(it->path() / kStashFile, e2);
        fs::remove(it->path() / (std::string(kStashFile) + ".tmp"), e2);
    }
}

} // namespace JStars::Online::SessionSave
