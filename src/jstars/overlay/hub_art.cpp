// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <nlohmann/json.hpp>
#include <stb_image.h>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "imgui/imgui_texture.h"
#include "jstars/assets/hub_art_job.h"
#include "jstars/overlay/hub_art.h"

namespace JStars::Overlay::Art {

namespace {

namespace fs = std::filesystem;

struct SpriteDef {
    std::string file;
    std::optional<std::array<float, 4>> rect; // x, y, w, h in image pixels
    std::array<float, 4> nine{};              // left, top, right, bottom
};

// A texture from the emulator's texture manager, or from the ImageLoader when one is set.
struct Tex {
    ImGui::RefCountedTexture rc;
    Image own;
    ImGui::RefCountedTexture::Image GetTexture() const {
        if (own.id != nullptr) {
            return {own.id, own.width, own.height};
        }
        return rc.GetTexture();
    }
    explicit operator bool() const {
        return own.id != nullptr || static_cast<bool>(rc);
    }
};

ImageLoader g_loader = nullptr;
PixelUploader g_uploader = nullptr;
bool g_launcher = false;

// PNGs decoded on a worker thread for the PixelUploader; Pump() hands them over on the caller's
// thread. A generation number drops results of a folder that was read again meanwhile.
class Decoder {
public:
    struct Done {
        unsigned gen;
        std::string file;
        int w = 0, h = 0;
        std::vector<unsigned char> rgba; // empty: unreadable
    };

    void Queue(unsigned gen, std::string file, fs::path path) {
        {
            std::lock_guard lock(mu_);
            jobs_.push_back({gen, std::move(file), std::move(path)});
            ++pending_;
            if (!worker_.joinable()) {
                worker_ = std::jthread([this](std::stop_token st) { Run(st); });
            }
        }
        cv_.notify_one();
    }

    std::vector<Done> Take(std::size_t max) {
        std::lock_guard lock(mu_);
        std::vector<Done> out;
        while (!done_.empty() && out.size() < max) {
            out.push_back(std::move(done_.front()));
            done_.pop_front();
            --pending_;
        }
        return out;
    }

    int Pending() {
        std::lock_guard lock(mu_);
        return pending_;
    }

private:
    struct Job {
        unsigned gen;
        std::string file;
        fs::path path;
    };

    void Run(std::stop_token st) {
        while (true) {
            Job job;
            {
                std::unique_lock lock(mu_);
                if (!cv_.wait(lock, st, [&] { return !jobs_.empty(); })) {
                    return;
                }
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
            Done d{job.gen, std::move(job.file)};
            std::ifstream in(job.path, std::ios::binary);
            const std::vector<unsigned char> data((std::istreambuf_iterator<char>(in)),
                                                  std::istreambuf_iterator<char>());
            if (!data.empty()) {
                int n = 0;
                if (unsigned char* px = stbi_load_from_memory(data.data(), static_cast<int>(data.size()),
                                                              &d.w, &d.h, &n, 4)) {
                    d.rgba.assign(px, px + static_cast<std::size_t>(d.w) * d.h * 4);
                    stbi_image_free(px);
                }
            }
            std::lock_guard lock(mu_);
            done_.push_back(std::move(d));
        }
    }

    std::mutex mu_;
    std::condition_variable_any cv_;
    std::deque<Job> jobs_;
    std::deque<Done> done_;
    int pending_ = 0;
    std::jthread worker_; // last: stopped and joined before the rest goes
};

Decoder& GetDecoder() {
    static Decoder d;
    return d;
}

unsigned g_gen = 0;

// With a PixelUploader the image comes later (Pump); `file` names it in the art folder.
Tex LoadTex(const fs::path& png, const std::string& file) {
    Tex t;
    if (g_uploader != nullptr) {
        GetDecoder().Queue(g_gen, file, png);
    } else if (g_loader != nullptr) {
        t.own = g_loader(png);
    } else {
        t.rc = ImGui::RefCountedTexture::DecodePngFile(png);
    }
    return t;
}

struct Glyph {
    float x, y, w, h;      // atlas rect
    float left, top, adv;  // bearing, offset from the line top, advance
};

struct Font {
    bool loaded = false;
    float size = 44.0f, line = 46.0f, ascent = 37.0f;
    std::unordered_map<char32_t, Glyph> glyphs;
    Tex atlas;
    std::string atlas_file;
    std::unordered_set<char32_t> missing_logged;
};

struct State {
    bool tried = false;
    bool loaded = false;
    std::string missing;
    fs::path root;
    std::unordered_map<std::string, SpriteDef> sprites;
    std::unordered_map<std::string, Tex> images; // by file
    Font font;
};

State& Get() {
    static State s;
    return s;
}

bool ArtRootFromEnv() {
    const char* v = std::getenv("JSTARS_ART_DIR");
    return v != nullptr && *v != '\0';
}

fs::path ArtRoot() {
    if (ArtRootFromEnv()) {
        return fs::path(std::getenv("JSTARS_ART_DIR"));
    }
    return Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "jstars" / "art";
}

struct Resolved {
    ImTextureID id{};
    ImVec2 uv0, uv1;
    ImVec2 size; // sprite size in image pixels
    const SpriteDef* def = nullptr;
};

std::optional<Resolved> Resolve(const std::string& name) {
    auto& s = Get();
    const auto it = s.sprites.find(name);
    if (it == s.sprites.end()) {
        return std::nullopt;
    }
    const auto img_it = s.images.find(it->second.file);
    if (img_it == s.images.end() || !img_it->second) {
        return std::nullopt;
    }
    const auto img = img_it->second.GetTexture();
    if (img.width == 0 || img.height == 0) {
        return std::nullopt;
    }
    const auto& def = it->second;
    const float iw = static_cast<float>(img.width), ih = static_cast<float>(img.height);
    const auto r = def.rect.value_or(std::array<float, 4>{0, 0, iw, ih});
    return Resolved{img.im_id, ImVec2(r[0] / iw, r[1] / ih),
                    ImVec2((r[0] + r[2]) / iw, (r[1] + r[3]) / ih), ImVec2(r[2], r[3]), &def};
}

void LoadFont(State& s, const nlohmann::json& f) {
    const fs::path metrics = s.root / f.at("metrics").get<std::string>();
    std::ifstream in(metrics);
    if (!in) {
        LOG_WARNING(Lib_Pad, "jstars hub: no font metrics at {}", metrics.string());
        return;
    }
    const auto m = nlohmann::json::parse(in);
    Font& font = s.font;
    font.size = m.at("size").get<float>();
    font.line = m.at("line_height").get<float>();
    font.ascent = m.at("ascent").get<float>();
    for (const auto& [key, g] : m.at("glyphs").items()) {
        const auto cp = static_cast<char32_t>(std::stoul(key, nullptr, 16));
        font.glyphs.emplace(cp, Glyph{g.at("x").get<float>(), g.at("y").get<float>(),
                                      g.at("w").get<float>(), g.at("h").get<float>(),
                                      g.at("left").get<float>(), g.at("top").get<float>(),
                                      g.at("advance").get<float>()});
    }
    font.atlas_file = f.at("atlas").get<std::string>();
    font.atlas = LoadTex(s.root / font.atlas_file, font.atlas_file);
    font.loaded = font.size > 0.0f && !font.glyphs.empty();
    LOG_INFO(Lib_Pad, "jstars hub: game font, {} glyphs, size {}", font.glyphs.size(), font.size);
}

// One UTF-8 code point from s at i (advances i). Bad bytes come back as U+FFFD.
char32_t NextCodePoint(std::string_view s, size_t& i) {
    const auto c = static_cast<unsigned char>(s[i++]);
    if (c < 0x80) {
        return c;
    }
    int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : -1;
    if (extra < 0) {
        return 0xFFFD;
    }
    char32_t cp = c & (0x3F >> extra);
    while (extra-- > 0) {
        if (i >= s.size() || (static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) {
            return 0xFFFD;
        }
        cp = (cp << 6) | (static_cast<unsigned char>(s[i++]) & 0x3F);
    }
    return cp;
}

const Glyph* FindGlyph(char32_t cp) {
    auto& font = Get().font;
    const auto it = font.glyphs.find(cp);
    if (it != font.glyphs.end()) {
        return &it->second;
    }
    if (font.missing_logged.insert(cp).second) {
        LOG_WARNING(Lib_Pad, "jstars hub: the game font has no U+{:04X}; drawn as nothing",
                    static_cast<unsigned>(cp));
    }
    return nullptr;
}

ImU32 LerpColour(ImU32 a, ImU32 b, float t, float alpha) {
    const auto ch = [&](int shift) {
        const float x = static_cast<float>((a >> shift) & 0xFF);
        const float y = static_cast<float>((b >> shift) & 0xFF);
        return x + (y - x) * t;
    };
    const float al = ch(IM_COL32_A_SHIFT) * alpha;
    return IM_COL32(static_cast<int>(ch(IM_COL32_R_SHIFT) + 0.5f),
                    static_cast<int>(ch(IM_COL32_G_SHIFT) + 0.5f),
                    static_cast<int>(ch(IM_COL32_B_SHIFT) + 0.5f),
                    static_cast<int>(std::clamp(al, 0.0f, 255.0f) + 0.5f));
}

// A textured quad with a colour per corner (screen space). The caller has pushed the texture.
void Quad(ImDrawList* dl, const ImVec2 (&p)[4], const ImVec2 (&uv)[4], const ImU32 (&c)[4]) {
    dl->PrimReserve(6, 4);
    const auto i = static_cast<ImDrawIdx>(dl->_VtxCurrentIdx);
    dl->PrimWriteIdx(i);
    dl->PrimWriteIdx(static_cast<ImDrawIdx>(i + 1));
    dl->PrimWriteIdx(static_cast<ImDrawIdx>(i + 2));
    dl->PrimWriteIdx(i);
    dl->PrimWriteIdx(static_cast<ImDrawIdx>(i + 2));
    dl->PrimWriteIdx(static_cast<ImDrawIdx>(i + 3));
    for (int k = 0; k < 4; ++k) {
        dl->PrimWriteVtx(p[k], uv[k], c[k]);
    }
}

} // namespace

void SetImageLoader(ImageLoader loader) {
    g_loader = loader;
}

void SetPixelUploader(PixelUploader uploader) {
    g_uploader = uploader;
}

void SetLauncherArt(bool on) {
    g_launcher = on;
}

void Pump(int max_uploads) {
    if (g_uploader == nullptr) {
        return;
    }
    auto& s = Get();
    for (auto& d : GetDecoder().Take(static_cast<std::size_t>(std::max(1, max_uploads)))) {
        if (d.gen != g_gen) {
            continue;
        }
        if (d.rgba.empty()) {
            LOG_WARNING(Lib_Pad, "jstars hub: art image unreadable: {}", d.file);
            continue;
        }
        const Image img = g_uploader(d.rgba.data(), d.w, d.h);
        if (img.id == nullptr) {
            continue;
        }
        if (const auto it = s.images.find(d.file); it != s.images.end()) {
            it->second.own = img;
        }
        if (d.file == s.font.atlas_file) {
            s.font.atlas.own = img;
        }
    }
}

int ImagesPending() {
    return g_uploader != nullptr ? GetDecoder().Pending() : 0;
}

bool AllReady(const std::vector<std::string>& names) {
    return std::all_of(names.begin(), names.end(), [](const std::string& n) { return Ready(n); });
}

void Load() {
    auto& s = Get();
    if (s.tried) {
        // a build of the art folder finished since the last try: read it again
        if (s.loaded || !Assets::HubArtJob::TakeFinished()) {
            return;
        }
        s.missing.clear();
        s.sprites.clear();
        s.images.clear();
        s.font = Font{};
        ++g_gen;
    }
    s.tried = true;
    s.root = ArtRoot();
    // Missing or outdated art is cut from the player's game copy on a worker thread; until it is
    // ready the hub shows its fallback.
    if (Assets::HubArtJob::StartIfNeeded(s.root, ArtRootFromEnv())) {
        s.missing = "The game's menu art is being prepared.";
        return;
    }
    const fs::path manifest = s.root / "manifest.json";
    std::ifstream in(manifest);
    if (!in) {
        s.missing = "The game's menu art has not been prepared yet.";
        LOG_WARNING(Lib_Pad, "jstars hub: no art manifest at {}", manifest.string());
        return;
    }
    try {
        const auto j = nlohmann::json::parse(in);
        const auto add = [&](const nlohmann::json& list) {
            for (const auto& [name, v] : list.items()) {
                SpriteDef d;
                d.file = v.at("file").get<std::string>();
                if (v.contains("rect")) {
                    const auto r = v.at("rect");
                    d.rect = std::array<float, 4>{r[0].get<float>(), r[1].get<float>(),
                                                  r[2].get<float>(), r[3].get<float>()};
                }
                if (v.contains("nine")) {
                    const auto n = v.at("nine");
                    d.nine = {n[0].get<float>(), n[1].get<float>(), n[2].get<float>(),
                              n[3].get<float>()};
                }
                if (!s.images.contains(d.file)) {
                    s.images.emplace(d.file, LoadTex(s.root / d.file, d.file));
                }
                s.sprites.emplace(name, std::move(d));
            }
        };
        add(j.at("sprites"));
        if (g_launcher && j.contains("launcher")) {
            add(j.at("launcher").value("sprites", nlohmann::json::object()));
        }
        s.loaded = true;
        LOG_INFO(Lib_Pad, "jstars hub: art manifest {}: {} sprites, {} images", manifest.string(),
                 s.sprites.size(), s.images.size());
        if (j.contains("font")) {
            try {
                LoadFont(s, j.at("font"));
            } catch (const std::exception& e) {
                s.font = Font{};
                LOG_ERROR(Lib_Pad, "jstars hub: bad font metrics: {}", e.what());
            }
        }
    } catch (const std::exception& e) {
        s.sprites.clear();
        s.images.clear();
        s.missing = "The game's menu art could not be read.";
        LOG_ERROR(Lib_Pad, "jstars hub: bad art manifest {}: {}", manifest.string(), e.what());
    }
}

bool HasManifest() {
    return Get().loaded;
}

const std::string& MissingReason() {
    return Get().missing;
}

const std::filesystem::path& Dir() {
    return Get().root;
}

bool Ready(const std::string& name) {
    return Resolve(name).has_value();
}

ImVec2 Size(const std::string& name) {
    const auto& s = Get();
    const auto it = s.sprites.find(name);
    if (it == s.sprites.end()) {
        return {};
    }
    if (it->second.rect) {
        return ImVec2((*it->second.rect)[2], (*it->second.rect)[3]);
    }
    if (const auto r = Resolve(name)) {
        return r->size;
    }
    return {};
}

float Scale() {
    const auto& io = ImGui::GetIO();
    return std::min(io.DisplaySize.x / 1920.0f, io.DisplaySize.y / 1080.0f);
}

ImVec2 ToScreen(ImVec2 d) {
    const auto& io = ImGui::GetIO();
    const float k = Scale();
    const float ox = (io.DisplaySize.x - 1920.0f * k) * 0.5f;
    const float oy = (io.DisplaySize.y - 1080.0f * k) * 0.5f;
    return ImVec2(ox + d.x * k, oy + d.y * k);
}

void Sprite(ImDrawList* dl, const std::string& name, ImVec2 p0, ImVec2 p1, ImU32 tint) {
    const auto r = Resolve(name);
    if (!r) {
        return;
    }
    dl->AddImage(r->id, ToScreen(p0), ToScreen(p1), r->uv0, r->uv1, tint);
}

void SpriteUV(ImDrawList* dl, const std::string& name, ImVec2 p0, ImVec2 p1, ImVec2 uv0,
              ImVec2 uv1, ImU32 tint) {
    const auto r = Resolve(name);
    if (!r) {
        return;
    }
    const ImVec2 d(r->uv1.x - r->uv0.x, r->uv1.y - r->uv0.y);
    dl->AddImage(r->id, ToScreen(p0), ToScreen(p1),
                 ImVec2(r->uv0.x + uv0.x * d.x, r->uv0.y + uv0.y * d.y),
                 ImVec2(r->uv0.x + uv1.x * d.x, r->uv0.y + uv1.y * d.y), tint);
}

void SpriteRotated(ImDrawList* dl, const std::string& name, ImVec2 c, float size, float angle,
                   ImU32 tint) {
    const auto r = Resolve(name);
    if (!r) {
        return;
    }
    const float h = size * 0.5f, cs = std::cos(angle), sn = std::sin(angle);
    const auto at = [&](float x, float y) {
        return ToScreen(ImVec2(c.x + x * cs - y * sn, c.y + x * sn + y * cs));
    };
    dl->AddImageQuad(r->id, at(-h, -h), at(h, -h), at(h, h), at(-h, h), r->uv0,
                     ImVec2(r->uv1.x, r->uv0.y), r->uv1, ImVec2(r->uv0.x, r->uv1.y), tint);
}

void Nine(ImDrawList* dl, const std::string& name, ImVec2 p0, ImVec2 p1, ImU32 tint,
          float border_scale) {
    const auto r = Resolve(name);
    if (!r) {
        return;
    }
    const auto& n = r->def->nine;
    if (n[0] + n[2] <= 0.0f && n[1] + n[3] <= 0.0f) {
        Sprite(dl, name, p0, p1, tint);
        return;
    }
    // Border sizes in design space, shrunk when they would overlap.
    float bl = n[0] * border_scale, bt = n[1] * border_scale;
    float br = n[2] * border_scale, bb = n[3] * border_scale;
    const float w = p1.x - p0.x, h = p1.y - p0.y;
    if (bl + br > w && bl + br > 0.0f) {
        const float k = w / (bl + br);
        bl *= k, br *= k;
    }
    if (bt + bb > h && bt + bb > 0.0f) {
        const float k = h / (bt + bb);
        bt *= k, bb *= k;
    }
    const float du = (r->uv1.x - r->uv0.x) / r->size.x, dv = (r->uv1.y - r->uv0.y) / r->size.y;
    const float xs[4] = {p0.x, p0.x + bl, p1.x - br, p1.x};
    const float ys[4] = {p0.y, p0.y + bt, p1.y - bb, p1.y};
    const float us[4] = {r->uv0.x, r->uv0.x + n[0] * du, r->uv1.x - n[2] * du, r->uv1.x};
    const float vs[4] = {r->uv0.y, r->uv0.y + n[1] * dv, r->uv1.y - n[3] * dv, r->uv1.y};
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 3; ++x) {
            if (xs[x + 1] - xs[x] < 0.01f || ys[y + 1] - ys[y] < 0.01f || us[x + 1] <= us[x] ||
                vs[y + 1] <= vs[y]) {
                continue;
            }
            dl->AddImage(r->id, ToScreen(ImVec2(xs[x], ys[y])),
                         ToScreen(ImVec2(xs[x + 1], ys[y + 1])), ImVec2(us[x], vs[y]),
                         ImVec2(us[x + 1], vs[y + 1]), tint);
        }
    }
}

void HNine(ImDrawList* dl, const std::string& name, ImVec2 p0, ImVec2 p1, ImU32 tint) {
    const ImVec2 sz = Size(name);
    if (sz.y <= 0.0f) {
        return;
    }
    Nine(dl, name, p0, p1, tint, (p1.y - p0.y) / sz.y);
}

void Three(ImDrawList* dl, const std::string& left, const std::string& mid,
           const std::string& right, ImVec2 p0, ImVec2 p1, ImU32 tint, float vertical_scale) {
    const ImVec2 ls = Size(left), ms = Size(mid), rs = Size(right);
    if (ls.y <= 0.0f || ms.y <= 0.0f || rs.y <= 0.0f) {
        return;
    }
    const float h = p1.y - p0.y;
    const bool vnine = vertical_scale > 0.0f;
    const float cl = ls.x * (vnine ? vertical_scale : h / ls.y);
    const float cr = rs.x * (vnine ? vertical_scale : h / rs.y);
    const auto piece = [&](const std::string& n, float x0, float x1) {
        if (vnine) {
            Nine(dl, n, ImVec2(x0, p0.y), ImVec2(x1, p1.y), tint, vertical_scale);
        } else {
            Sprite(dl, n, ImVec2(x0, p0.y), ImVec2(x1, p1.y), tint);
        }
    };
    piece(left, p0.x, p0.x + cl);
    piece(mid, p0.x + cl, p1.x - cr);
    piece(right, p1.x - cr, p1.x);
}

// ---- the game font -----------------------------------------------------------------------------

bool FontReady() {
    const auto& f = Get().font;
    if (!f.loaded || !f.atlas) {
        return false;
    }
    const auto img = f.atlas.GetTexture();
    return img.width != 0 && img.height != 0;
}

float TextWidth(std::string_view s, const TextStyle& st) {
    const auto& f = Get().font;
    if (!f.loaded || s.empty()) {
        return 0.0f;
    }
    const float k = st.size / f.size;
    float adv = 0.0f;
    bool any = false;
    for (size_t i = 0; i < s.size();) {
        if (const Glyph* g = FindGlyph(NextCodePoint(s, i))) {
            adv += g->adv;
            any = true;
        }
    }
    return any ? adv * k + st.bold : 0.0f;
}

void Text(ImDrawList* dl, std::string_view s, ImVec2 at, const TextStyle& style, float align,
          float max_w, float alpha) {
    if (s.empty() || !FontReady()) {
        return;
    }
    auto& f = Get().font;
    TextStyle st = style;
    float w = TextWidth(s, st);
    if (w <= 0.0f) {
        return;
    }
    if (max_w > 0.0f && w > max_w) {
        st.size *= max_w / w;
        w = TextWidth(s, st);
    }
    const float k = st.size / f.size;
    const float x0 = at.x - w * align;
    const float top = at.y - kCapMiddle * st.size;
    const float base = top + f.ascent * k;
    const auto img = f.atlas.GetTexture();
    const float aw = static_cast<float>(img.width), ah = static_cast<float>(img.height);

    // One pass draws every glyph once, offset by (dx, dy), in `colour` (or the fill gradient).
    const auto pass = [&](float dx, float dy, ImU32 colour, bool gradient) {
        float pen = x0;
        for (size_t i = 0; i < s.size();) {
            const Glyph* g = FindGlyph(NextCodePoint(s, i));
            if (g == nullptr) {
                continue;
            }
            if (g->w > 0.0f && g->h > 0.0f) {
                const float gx0 = pen + g->left * k + dx, gx1 = gx0 + g->w * k;
                const float gy0 = top + g->top * k + dy, gy1 = gy0 + g->h * k;
                const float s0 = st.italic * (base - gy0), s1 = st.italic * (base - gy1);
                const ImVec2 p[4] = {ToScreen(ImVec2(gx0 + s0, gy0)), ToScreen(ImVec2(gx1 + s0, gy0)),
                                     ToScreen(ImVec2(gx1 + s1, gy1)), ToScreen(ImVec2(gx0 + s1, gy1))};
                const ImVec2 uv[4] = {ImVec2(g->x / aw, g->y / ah), ImVec2((g->x + g->w) / aw, g->y / ah),
                                      ImVec2((g->x + g->w) / aw, (g->y + g->h) / ah),
                                      ImVec2(g->x / aw, (g->y + g->h) / ah)};
                ImU32 c[4];
                if (gradient) {
                    const float span = std::max(1.0f, f.ascent * k);
                    const ImU32 ct = LerpColour(st.fill, st.fill2,
                                                std::clamp((gy0 - dy - top) / span, 0.0f, 1.0f), alpha);
                    const ImU32 cb = LerpColour(st.fill, st.fill2,
                                                std::clamp((gy1 - dy - top) / span, 0.0f, 1.0f), alpha);
                    c[0] = c[1] = ct;
                    c[2] = c[3] = cb;
                } else {
                    c[0] = c[1] = c[2] = c[3] = LerpColour(colour, colour, 0.0f, alpha);
                }
                Quad(dl, p, uv, c);
            }
            pen += g->adv * k;
        }
    };
    // The bold fill is the glyph at 0 and at +bold; the outline rings that shape.
    const auto shape = [&](float ox, float oy, float ring, ImU32 colour) {
        const int copies = st.bold > 0.0f ? 2 : 1;
        for (int b = 0; b < copies; ++b) {
            const float bx = b == 0 ? 0.0f : st.bold;
            if (ring <= 0.0f) {
                pass(ox + bx, oy, colour, false);
                continue;
            }
            for (int a = 0; a < 8; ++a) {
                const float ang = static_cast<float>(a) * 0.785398163f;
                pass(ox + bx + std::cos(ang) * ring, oy + std::sin(ang) * ring, colour, false);
            }
        }
    };
    const bool has_outline = st.outline_px > 0.0f && ((st.outline >> IM_COL32_A_SHIFT) & 0xFF) != 0;
    dl->PushTexture(img.im_id);
    if (((st.shadow >> IM_COL32_A_SHIFT) & 0xFF) != 0) {
        shape(st.shadow_off.x, st.shadow_off.y, has_outline ? st.outline_px : 0.0f, st.shadow);
    }
    if (has_outline) {
        shape(0.0f, 0.0f, st.outline_px, st.outline);
    }
    pass(0.0f, 0.0f, 0, true);
    if (st.bold > 0.0f) {
        pass(st.bold, 0.0f, 0, true);
    }
    dl->PopTexture();
}

std::vector<std::string> Wrap(std::string_view s, const TextStyle& st, float max_w) {
    std::vector<std::string> lines;
    std::string cur;
    size_t i = 0;
    while (i <= s.size()) {
        const size_t sp = s.find(' ', i);
        const std::string_view word = s.substr(i, sp == std::string_view::npos ? s.size() - i : sp - i);
        const std::string cand = cur.empty() ? std::string(word) : cur + " " + std::string(word);
        if (!cur.empty() && TextWidth(cand, st) > max_w) {
            lines.push_back(cur);
            cur = std::string(word);
        } else {
            cur = cand;
        }
        if (sp == std::string_view::npos) {
            break;
        }
        i = sp + 1;
    }
    if (!cur.empty()) {
        lines.push_back(cur);
    }
    return lines;
}

} // namespace JStars::Overlay::Art
