// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <netfw.h>
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#else
#include <arpa/inet.h>
#include <dlfcn.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <SDL3/SDL.h>
#include <httplib.h>
#include <imgui.h>
#include <nlohmann/json.hpp>
#include <stb_image.h>
#include <vulkan/vulkan.h>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "imgui/big_picture/imgui_impl_sdl3_big_picture.h"
#include "imgui/big_picture/imgui_impl_sdlrenderer3.h"
#include "imgui/renderer/font_stack.h"
#include "jstars/assets/hub_art_builder.h"
#include "jstars/assets/hub_art_job.h"
#include "jstars/online/lobby_autopilot.h"
#include "jstars/online/lobby_handoff.h"
#include "jstars/launcher/firewall.h"
#include "jstars/launcher/firewall_prime.h"
#include "jstars/launcher/game_check.h"
#include "jstars/launcher/join_check.h"
#include "jstars/launcher/launcher.h"
#include "jstars/launcher/launcher_model.h"
#include "jstars/launcher/launcher_session.h"
#include "jstars/launcher/launcher_settings.h"
#include "jstars/net/netplay_profile.h"
#include "jstars/net/traversal/signal.h"
#include "jstars/online/session_save.h"
#include "jstars/mode/mode.h"
#include "jstars/overlay/hub_art.h"
#include "jstars/overlay/hub_controller.h"
#include "jstars/overlay/hub_painter.h"
#include "jstars/overlay/launcher_painter.h"
#include "jstars/overlay/list_fit.h"
#include "sdl_window.h"

namespace JStars::Launcher {

namespace {

namespace fs = std::filesystem;
namespace Art = Overlay::Art;
namespace HubPainter = Overlay::HubPainter;
namespace LauncherPainter = Overlay::LauncherPainter;

std::string Utf8(const fs::path& p) {
    return Common::FS::PathToUTF8String(p);
}

fs::path FromUtf8(const std::string& s) {
    return fs::path(std::u8string(s.begin(), s.end()));
}

bool Exists(const fs::path& p) {
    std::error_code ec;
    return fs::exists(p, ec);
}

std::optional<std::string> ReadText(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool WriteTextAtomic(const fs::path& p, const std::string& text) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = p.parent_path() / (p.filename().u8string() + u8".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            return false;
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!out) {
            return false;
        }
    }
    fs::rename(tmp, p, ec);
    return !ec;
}

void SetProcessEnv(const char* key, const std::string& value) {
#ifdef _WIN32
    _putenv_s(key, value.c_str());
#else
    setenv(key, value.c_str(), 1);
#endif
}

std::string RandomId() {
    std::random_device rd;
    std::mt19937_64 gen((static_cast<std::uint64_t>(rd()) << 32) ^ rd());
    static constexpr char kHex[] = "0123456789abcdef";
    std::string s;
    std::uint64_t v = gen();
    for (int i = 0; i < 16; ++i) {
        s.push_back(kHex[(v >> (4 * i)) & 15]);
    }
    return s;
}

double Now() {
    return static_cast<double>(SDL_GetTicks()) / 1000.0;
}

// ---- online 1v1: this PC's addresses, the PC checks -----------------------------------------------

#ifdef _WIN32
std::string WideToUtf8(const wchar_t* w) {
    if (w == nullptr || *w == 0) {
        return {};
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(std::max(n, 1)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    s.resize(std::strlen(s.c_str()));
    return s;
}
#endif

/// The IPv4 addresses of the adapters that are up (never logged: addresses stay on this PC).
std::vector<Session::AdapterAddress> ListAdapters() {
    std::vector<Session::AdapterAddress> out;
#ifdef _WIN32
    ULONG size = 16 * 1024;
    std::vector<unsigned char> buf;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int tries = 0; tries < 3 && rc == ERROR_BUFFER_OVERFLOW; ++tries) {
        buf.resize(size);
        rc = GetAdaptersAddresses(AF_INET,
                                  GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                      GAA_FLAG_SKIP_DNS_SERVER,
                                  nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
    }
    if (rc != NO_ERROR) {
        LOG_WARNING(Frontend, "jstars launcher: could not list the network adapters ({})", rc);
        return out;
    }
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a != nullptr; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) {
            continue;
        }
        const std::string name = WideToUtf8(a->FriendlyName) + " " + WideToUtf8(a->Description);
        for (auto* u = a->FirstUnicastAddress; u != nullptr; u = u->Next) {
            if (u->Address.lpSockaddr == nullptr || u->Address.lpSockaddr->sa_family != AF_INET) {
                continue;
            }
            char text[INET_ADDRSTRLEN] = {};
            const auto* sin = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
            if (inet_ntop(AF_INET, &sin->sin_addr, text, sizeof(text)) != nullptr) {
                out.push_back(Session::AdapterAddress{name, text});
            }
        }
    }
#else
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
        for (ifaddrs* i = list; i != nullptr; i = i->ifa_next) {
            if (i->ifa_addr == nullptr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP)) {
                continue;
            }
            char text[INET_ADDRSTRLEN] = {};
            const auto* sin = reinterpret_cast<const sockaddr_in*>(i->ifa_addr);
            if (inet_ntop(AF_INET, &sin->sin_addr, text, sizeof(text)) != nullptr) {
                out.push_back(Session::AdapterAddress{i->ifa_name != nullptr ? i->ifa_name : "", text});
            }
        }
        freeifaddrs(list);
    }
#endif
    return out;
}

/// Vulkan: the loader, an instance, the GPUs and their Vulkan version (the game needs 1.3).
DoctorLine CheckVulkan() {
    DoctorLine d;
#ifdef _WIN32
    HMODULE lib = LoadLibraryW(L"vulkan-1.dll");
    const auto gipa = lib != nullptr ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                                           reinterpret_cast<void*>(GetProcAddress(lib, "vkGetInstanceProcAddr")))
                                     : nullptr;
#else
    void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    const auto gipa = lib != nullptr ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                                           dlsym(lib, "vkGetInstanceProcAddr"))
                                     : nullptr;
#endif
    if (gipa == nullptr) {
        d.text = "No Vulkan driver found. Install the latest driver for your graphics card.";
    } else {
        const auto create =
            reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "J-Stars launcher check";
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ci.pApplicationInfo = &app;
        VkInstance inst = VK_NULL_HANDLE;
        if (create == nullptr || create(&ci, nullptr, &inst) != VK_SUCCESS) {
            d.text = "The Vulkan driver did not start. Update the driver for your graphics card.";
        } else {
            const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
                gipa(inst, "vkEnumeratePhysicalDevices"));
            const auto props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
                gipa(inst, "vkGetPhysicalDeviceProperties"));
            const auto destroy =
                reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
            uint32_t n = 0;
            std::vector<VkPhysicalDevice> gpus;
            if (enumerate != nullptr && enumerate(inst, &n, nullptr) == VK_SUCCESS && n > 0) {
                gpus.resize(n);
                enumerate(inst, &n, gpus.data());
                gpus.resize(n);
            }
            std::string best;
            uint32_t best_api = 0;
            for (VkPhysicalDevice g : gpus) {
                VkPhysicalDeviceProperties p{};
                if (props != nullptr) {
                    props(g, &p);
                }
                const bool discrete = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
                if (best.empty() || discrete || p.apiVersion > best_api) {
                    best = p.deviceName;
                    best_api = p.apiVersion;
                }
            }
            if (destroy != nullptr) {
                destroy(inst, nullptr);
            }
            if (best.empty()) {
                d.text = "Vulkan found no graphics card. Update the graphics driver.";
            } else {
                const std::string ver = std::to_string(VK_API_VERSION_MAJOR(best_api)) + "." +
                                        std::to_string(VK_API_VERSION_MINOR(best_api));
                d.ok = best_api >= VK_API_VERSION_1_3;
                d.text = d.ok ? best + " (Vulkan " + ver + ")"
                              : best + " supports Vulkan " + ver +
                                    "; the game needs 1.3. Update the graphics driver.";
            }
        }
    }
#ifdef _WIN32
    if (lib != nullptr) {
        FreeLibrary(lib);
    }
#else
    if (lib != nullptr) {
        dlclose(lib);
    }
#endif
    return d;
}

/// Opens the netplay UDP port for a moment: on all interfaces when online is on, else on this PC
/// only (nothing is sent).
DoctorLine CheckUdp(bool online) {
    DoctorLine d;
    const std::string port = std::to_string(Session::kNetplayPort);
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        d.text = "Windows networking did not start.";
        return d;
    }
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        WSACleanup();
        d.text = "The game could not open a network socket.";
        return d;
    }
    BOOL excl = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
#else
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        d.text = "The game could not open a network socket.";
        return d;
    }
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(Session::kNetplayPort);
    a.sin_addr.s_addr = htonl(online ? INADDR_ANY : INADDR_LOOPBACK);
    const bool ok = ::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
#ifdef _WIN32
    closesocket(s);
    WSACleanup();
#else
    close(s);
#endif
    d.ok = ok;
    d.text = ok ? "UDP port " + port + " can be opened" +
                      (online ? "." : " (checked on this PC only).")
                : "UDP port " + port + " is in use by another program or another copy of the game. "
                  "A match then takes the next free port; a port forward must match.";
    return d;
}

DoctorLine CheckGameFiles(const std::string& dir_utf8) {
    DoctorLine d;
    if (dir_utf8.empty()) {
        d.text = "No game folder chosen yet.";
        return d;
    }
    const GameCheck c = CheckGame(fs::path(std::u8string(dir_utf8.begin(), dir_utf8.end())));
    d.ok = c.ok;
    if (!c.ok) {
        std::string t;
        for (const auto& p : c.problems) {
            t += (t.empty() ? "" : " ") + p;
        }
        d.text = t.empty() ? "The game folder can't be used." : t;
    } else {
        d.text = c.title_id + " version " + c.app_ver + ".";
        for (const auto& w : c.warnings) {
            d.text += " " + w;
        }
    }
    return d;
}

/// Reads what the game appended to its log since the last call (the log is shared for reading).
// ---- the firewall prompt before a linked relaunch (firewall_prime.h, LOBBY_REVIEW F10) -----------------------------

#ifdef _WIN32
/// Opens the match's UDP port on every interface (the next free one if it is taken) and starts a receive, which is
/// what makes Windows ask. Returns INVALID_SOCKET when it could not.
[[maybe_unused]] SOCKET OpenPrimeSocket() { // no caller since the question moved into the game (12-04)
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return INVALID_SOCKET;
    }
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        WSACleanup();
        return INVALID_SOCKET;
    }
    BOOL excl = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(Session::kNetplayPort);
    if (::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        a.sin_port = 0;
        if (::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
            closesocket(s);
            WSACleanup();
            return INVALID_SOCKET;
        }
    }
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    char b[16];
    recv(s, b, sizeof(b), 0); // nothing arrives; the call is what counts
    return s;
}

void ClosePrimeSocket(SOCKET s) {
    if (s != INVALID_SOCKET) {
        closesocket(s);
        WSACleanup();
    }
}
#endif

struct LogTail {
    fs::path path;
    std::uintmax_t offset = 0;
    std::string partial;
    std::string Read() {
        std::error_code ec;
        const auto size = fs::file_size(path, ec);
        if (ec) {
            return {};
        }
        if (size < offset) {
            offset = 0; // the game started a fresh log
            partial.clear();
        }
        if (size == offset) {
            return {};
        }
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            return {};
        }
        in.seekg(static_cast<std::streamoff>(offset));
        std::string chunk(static_cast<size_t>(std::min<std::uintmax_t>(size - offset, 8u << 20)), '\0');
        in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        chunk.resize(static_cast<size_t>(in.gcount()));
        offset += chunk.size();
        std::string text = partial + chunk;
        const size_t nl = text.rfind('\n');
        if (nl == std::string::npos) {
            partial = std::move(text);
            return {};
        }
        partial = text.substr(nl + 1);
        text.resize(nl + 1);
        return text;
    }
};

void MergeLog(Session::NetplayLog& into, const Session::NetplayLog& add) {
    into.hosting = into.hosting || add.hosting;
    into.waiting = into.waiting || add.waiting;
    into.linked = into.linked || add.linked;
    if (!add.ended.empty()) {
        into.ended = add.ended;
    }
    if (into.error.empty()) {
        into.error = add.error;
    }
}

// ---- the art's images as SDL textures (this window has no Vulkan renderer) ---------------------

SDL_Renderer* g_renderer = nullptr;
std::vector<SDL_Texture*> g_textures;

Art::Image LoadSdlImage(const fs::path& png) {
    std::ifstream in(png, std::ios::binary);
    if (!in || g_renderer == nullptr) {
        LOG_WARNING(Frontend, "jstars launcher: art image missing: {}", Utf8(png.filename()));
        return {};
    }
    const std::vector<unsigned char> data((std::istreambuf_iterator<char>(in)),
                                          std::istreambuf_iterator<char>());
    int w = 0, h = 0;
    unsigned char* px = stbi_load_from_memory(data.data(), static_cast<int>(data.size()), &w, &h,
                                              nullptr, 4);
    if (px == nullptr) {
        LOG_WARNING(Frontend, "jstars launcher: art image unreadable: {}", Utf8(png.filename()));
        return {};
    }
    SDL_Texture* t =
        SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, w, h);
    if (t != nullptr) {
        SDL_UpdateTexture(t, nullptr, px, w * 4);
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
        g_textures.push_back(t);
    }
    stbi_image_free(px);
    if (t == nullptr) {
        return {};
    }
    return Art::Image{reinterpret_cast<ImTextureID>(t), static_cast<unsigned>(w),
                      static_cast<unsigned>(h)};
}

// The launcher's way: PNGs decode on hub_art's worker, the texture is made here on the drawing
// thread (Art::Pump), so a first start with a fresh art folder never stalls the window.
Art::Image UploadSdlImage(const unsigned char* rgba, int w, int h) {
    if (g_renderer == nullptr || rgba == nullptr || w <= 0 || h <= 0) {
        return {};
    }
    SDL_Texture* t = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, w, h);
    if (t == nullptr) {
        LOG_WARNING(Frontend, "jstars launcher: no texture for a {}x{} art image: {}", w, h, SDL_GetError());
        return {};
    }
    SDL_UpdateTexture(t, nullptr, rgba, w * 4);
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
    g_textures.push_back(t);
    return Art::Image{reinterpret_cast<ImTextureID>(t), static_cast<unsigned>(w), static_cast<unsigned>(h)};
}

// The main page's rows and their art (LauncherLayout::kRowArt).
const char* RowArtKey(RowId id) {
    switch (id) {
    case RowId::Play:
        return "play";
    case RowId::Enhanced:
        return "mode";
    case RowId::GameFolder:
        return "folder";
    case RowId::OpenSettings:
        return "settings";
    case RowId::Bundle:
        return "bundle";
    case RowId::Quit:
        return "quit";
    default:
        return "";
    }
}

// ---- the plain look (before the game's art and font exist) --------------------------------------

constexpr ImU32 kBg = IM_COL32(10, 10, 14, 255);
constexpr ImU32 kText = IM_COL32(240, 240, 240, 255);
constexpr ImU32 kDim = IM_COL32(150, 150, 160, 255);
constexpr ImU32 kGold = IM_COL32(255, 204, 0, 255);

class Plain {
public:
    Plain() : dl_(ImGui::GetForegroundDrawList()), font_(ImGui::GetFont()), k_(Art::Scale()) {
        dl_->AddRectFilled(ImVec2(0, 0), ImGui::GetIO().DisplaySize, kBg);
    }
    // Text at design (x, y) top; returns its height in design pixels.
    float Text(const std::string& t, float x, float y, float size, ImU32 col, float align = 0.0f,
               float wrap = 0.0f) {
        if (t.empty()) {
            return 0.0f;
        }
        const float sz = std::max(size * k_, 1.0f), ww = wrap * k_; // never a 0 font size
        const ImVec2 ts = font_->CalcTextSizeA(sz, FLT_MAX, ww, t.c_str());
        ImVec2 p = Art::ToScreen(ImVec2(x, y));
        p.x -= ts.x * align;
        dl_->AddText(font_, sz, p, col, t.c_str(), nullptr, ww);
        return ts.y / k_;
    }
    void Box(float x0, float y0, float x1, float y1, ImU32 col) {
        dl_->AddRectFilled(Art::ToScreen(ImVec2(x0, y0)), Art::ToScreen(ImVec2(x1, y1)), col);
    }
    void Frame(float x0, float y0, float x1, float y1, ImU32 col, float px) {
        dl_->AddRect(Art::ToScreen(ImVec2(x0, y0)), Art::ToScreen(ImVec2(x1, y1)), col, 0.0f, 0,
                     px * k_);
    }
    std::array<float, 4> Screen(float x0, float y0, float x1, float y1) const {
        const ImVec2 a = Art::ToScreen(ImVec2(x0, y0)), b = Art::ToScreen(ImVec2(x1, y1));
        return {a.x, a.y, b.x, b.y};
    }
    void Clip(float x0, float y0, float x1, float y1) {
        dl_->PushClipRect(Art::ToScreen(ImVec2(x0, y0)), Art::ToScreen(ImVec2(x1, y1)), true);
    }
    void Unclip() {
        dl_->PopClipRect();
    }
    // An indeterminate progress bar.
    void Bar(float x, float y, float w, double t) {
        Box(x, y, x + w, y + 10, IM_COL32(50, 50, 60, 255));
        const float seg = w * 0.2f;
        const float pos = static_cast<float>(std::fmod(t * 0.5, 1.0)) * (w + seg) - seg;
        Box(x + std::max(0.0f, pos), y, x + std::min(w, pos + seg), y + 10, kGold);
    }

private:
    ImDrawList* dl_;
    ImFont* font_;
    float k_;
};

std::string KeyName(const std::string& icon) {
    if (icon == "pad_cross") {
        return "Enter";
    }
    if (icon == "pad_circle") {
        return "Esc";
    }
    if (icon == "pad_left") {
        return "Left";
    }
    if (icon == "pad_right") {
        return "Right";
    }
    return icon;
}

// ---- the app ---------------------------------------------------------------------------------

struct BundleResult {
    std::string path, error;
};

/// Opens Explorer on the file's folder with the file selected (the folder itself elsewhere).
bool ShowInFolder(const fs::path& file) {
    if (file.empty()) {
        return false;
    }
#ifdef _WIN32
    fs::path f = file;
    f.make_preferred(); // Explorer's /select wants backslashes
    std::wstring cmd = L"explorer.exe /select,\"" + f.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
#else
    const std::string url = "file://" + Utf8(file.parent_path());
    return SDL_OpenURL(url.c_str());
#endif
}

class App {
public:
    int Run(const char* argv0, bool lobby);

private:
    void LoadState(const char* argv0);
    void OnEvent(const SDL_Event& e);
    void Press(Input in, bool repeatable);
    void Handle(Action a);
    void PollJobs();
    void EnsureArt();
    void Paint();
    void PaintPlain(const View& v);
    void PaintPreparing();
    void Save();
    void ShowPicker();
    void StartCheck(const std::string& picked_utf8);
    void StartGame(Session::NetplayProfile::Role role = Session::NetplayProfile::Role::Off,
                   const JStars::Online::Lobby::Handoff* lobby = nullptr);
    bool TakeLobbyHandoff(); // after a game exit: lobby_handoff.json -> relaunch (INGAME_LOBBY_DESIGN 1b)
    void WatchHandoff();     // a game that wrote its hand-off but does not end is ended by PID (LOBBY_REVIEW F9)
    void ClearStaleHandoffs();
    void PollFirewallPrime(); // the firewall prompt before a linked relaunch (firewall_prime.h)
    // tells the Worker this side will not come; `reason`: a short key for the other PC (lobby_handoff.h req_bye)
    void SendBye(const JStars::Online::Lobby::Handoff& link, const std::string& reason = {});
    bool ContinueLink(const JStars::Online::Lobby::Handoff& h);
    void FrontForChoice();
    bool pads_up_ = false; // FrontForChoice opened the pads (StartGame lets them go again)
    // --lobby / JSTARS_LAUNCHER_AUTOSTART=lobby: no pages, the game starts unlinked into the lobby
    void StartLobby();
    void StartLobbyFromMenu(); // the main page's "Online lobby" row (Action::LobbyStart)
    bool online_available_ = false; // not tb0: the in-game hub and online play are in this build
    bool lobby_start_ = false;   // the next StartGame is the --lobby game (ApStart::Lobby)
    // TEST ONLY lobby autopilot (online/lobby_autopilot.h): role Off unless JSTARS_LOBBY_AUTOPILOT is set
    JStars::Online::Lobby::ApLauncher ap_;
    bool Autopilot() const { return ap_.cfg.role != JStars::Online::Lobby::ApRole::Off; }
    Session::NetplayProfile NetplayProfileFor(Session::NetplayProfile::Role role) const;
    void WatchGame();
    void PollLink();
    void StartDoctor();
    void WaitForGame();
    void OnGameExit(int code);
    void StartBundle();
    void RebuildArt();
    void SaveDisplay();
    void OpenPads();
    void ClosePads();
    static void SDLCALL OnPicked(void* userdata, const char* const* files, int filter);

    // paths and settings
    fs::path root_, user_, settings_path_, art_dir_, exe_;
    bool art_env_ = false;
    std::string settings_text_;
    std::unique_ptr<Model> model_;
    bool quit_ = false;
    // window
    SDL_Window* window_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
    std::vector<SDL_Gamepad*> pads_;
    // input
    struct Held {
        std::optional<Input> in;
        double next = 0.0;
    } held_;
    int stick_x_ = 0, stick_y_ = 0;
    HubPainter::PageHits hits_;
    // art
    bool art_started_ = false, art_running_ = false;
    double art_t0_ = 0.0;
    // folder picker (its callback may come on another thread)
    std::mutex pick_mutex_;
    bool pick_done_ = false;
    std::optional<std::string> picked_;
    std::future<std::pair<std::string, GameCheck>> check_;
    // bundle
    std::thread bundle_thread_;
    std::atomic<bool> bundle_done_{false};
    BundleResult bundle_result_;
    // the game
    SDL_Process* game_ = nullptr;
#ifdef _WIN32
    // the last game this launcher started, opened for SYNCHRONIZE right after the start (so never another process
    // that reuses its PID): the next start waits for it to be gone (memory_reserve.h, C7)
    HANDLE last_game_ = nullptr;
    int64_t last_game_pid_ = 0;
#endif
    void WaitForLastGame();
    Session::Info session_;
    fs::path session_dir_;
    fs::file_time_type session_since_{};
    // an online session: the launcher stays up (code, Connecting) until the match runs
    bool watching_ = false;
    bool stop_requested_ = false;
    std::string launch_id_;     // JSTARS_LAUNCH_ID of the running game: its hand-off must name it (LOBBY_REVIEW F9)
    double handoff_seen_ = 0.0; // when the running game's hand-off file appeared (0 = not yet)
    // the firewall prompt before a linked relaunch (LOBBY_REVIEW F10)
    Firewall::Prime prime_;
    bool primed_run_ = false;
    bool link_blocked_ = false; // the running linked game started while a block rule existed
    std::vector<std::string> rematch_offered_; // sessions whose rematch a return already offered (lobby_handoff.h)
    std::optional<JStars::Online::Lobby::Handoff> prime_handoff_;
    double prime_next_query_ = 0.0;
    std::shared_future<Firewall::Status> prime_query_; // the running rule query (Firewall::QueryAsync)
#ifdef _WIN32
    SOCKET prime_socket_ = INVALID_SOCKET;
#endif
    fs::path code_file_;
    std::vector<LogTail> log_tails_;
    Session::NetplayLog link_;
    double next_poll_ = 0.0;
    bool text_input_ = false;
    // Check this PC
    std::future<DoctorReport> doctor_;
    // the connection ladder: the game's status file, the firewall rule
    fs::path status_file_;
    double net_t0_ = 0.0;
    std::future<bool> firewall_check_; // does the rule exist (startup)
    std::future<bool> firewall_add_;   // the elevated helper ran (after Allow)
};

void SDLCALL App::OnPicked(void* userdata, const char* const* files, int) {
    auto* app = static_cast<App*>(userdata);
    std::scoped_lock lk{app->pick_mutex_};
    if (files != nullptr && files[0] != nullptr) {
        app->picked_ = std::string(files[0]);
    }
    app->pick_done_ = true;
}

void App::LoadState(const char* argv0) {
    user_ = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    settings_path_ = user_ / "jstars" / "launcher.json";
    std::error_code ec;
    fs::create_directories(user_ / "jstars", ec);
    // a linked session's save copy (and any stash) never outlives the launcher that made it (session_save.h)
    JStars::Online::SessionSave::CleanUp(user_ / "jstars" / "session_save", user_ / "jstars" / "sessions");
    if (const char* v = std::getenv("JSTARS_ART_DIR"); v != nullptr && *v != '\0') {
        art_dir_ = fs::path(v);
        art_env_ = true;
    } else {
        art_dir_ = user_ / "jstars" / "art";
    }
    // the exe to start for Play (argv[0] may be relative or lack .exe)
    fs::path name = fs::path(argv0 != nullptr ? argv0 : "shadps4").filename();
#ifdef _WIN32
    if (!name.has_extension()) {
        name += ".exe";
    }
#endif
    const char* base = SDL_GetBasePath();
    exe_ = base != nullptr ? FromUtf8(base) / name : fs::absolute(fs::path(argv0 ? argv0 : ""), ec);
    // the release folder is the exe's, whatever folder the launcher was started from (PRERELEASE S3)
    root_ = exe_.parent_path();

    settings_text_ = ReadText(settings_path_).value_or(std::string());
    std::string note;
    Settings s = ParseSettings(settings_text_, &note);
    if (!note.empty()) {
        LOG_WARNING(Frontend, "jstars launcher: {}", note);
    }
    // the release's lobby server, beside the exe (the packager fills it in; empty in the source tree)
    s.release_signal_url =
        ReleaseSignalUrl(ReadText(exe_.parent_path() / kReleaseDefaultsFile).value_or(std::string()));
    LOG_INFO(Frontend, "jstars launcher: lobby server: {}",
             !s.signal_url.empty() ? "launcher.json" : !s.release_signal_url.empty() ? "release default" : "none");
    bool folder_gone = false;
    if (!s.game_dir.empty() && !Exists(FromUtf8(s.game_dir) / "eboot.bin")) {
        s.game_dir.clear();
        folder_gone = true;
    }
    ModelConfig c;
    c.display = Display::Config{EmulatorSettings.IsFullScreen(), EmulatorSettings.GetFullScreenMode(),
                                EmulatorSettings.GetWindowWidth(), EmulatorSettings.GetWindowHeight()};
    std::string flavor = "dev";
    c.build_label = "dev";
    if (const auto b = ReadText(root_ / "BUILD.json")) {
        const auto j = nlohmann::json::parse(*b, nullptr, false);
        if (j.is_object()) {
            flavor = j.value("flavor", flavor);
            c.build_label = j.value("build_id", c.build_label);
        }
    }
    c.online_available = flavor != "tb0";
    c.check_code = &JoinCheck;
    if (const char* l = std::getenv("JSTARS_NETPLAY_LADDER"); l == nullptr || std::string_view(l) != "0") {
        c.ladder = true;
    }
    model_ = std::make_unique<Model>(s, c);
    online_available_ = c.online_available;
    // test only (screenshots of each main-page state): JSTARS_TEST_LAUNCHER_FOCUS = a row's index
    // (0-5) or art key (play, mode, folder, settings, bundle, quit) focuses that row at start
    if (const char* f = std::getenv("JSTARS_TEST_LAUNCHER_FOCUS"); f != nullptr && *f != '\0') {
        const View v = model_->BuildView();
        int row = -1;
        for (size_t i = 0; i < v.rows.size(); ++i) {
            if (std::string_view(f) == RowArtKey(v.rows[i].id) || std::string_view(f) == std::to_string(i)) {
                row = static_cast<int>(i);
            }
        }
        if (v.page == Page::Main && row >= 0) {
            model_->Point(row);
        }
        LOG_INFO(Frontend, "jstars launcher: test focus '{}' -> row {}", f, row);
    }
    if (c.online_available && c.ladder) {
        firewall_check_ = std::async(std::launch::async, [] { return !Firewall::RuleExists(Firewall::SelfExe()); });
    }
    if (folder_gone) {
        model_->Notice("The game folder chosen before can't be found. Choose it again.");
    }
    LOG_INFO(Frontend, "jstars launcher: started (build {}, mode {}, online {}, game folder {})",
             c.build_label, Mode::Name(s.mode), s.online ? "on" : "off",
             s.game_dir.empty() ? "not set" : "set");
}

void App::OpenPads() {
    int n = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&n)) {
        for (int i = 0; i < n; ++i) {
            if (SDL_Gamepad* g = SDL_OpenGamepad(ids[i])) {
                pads_.push_back(g);
            }
        }
        SDL_free(ids);
    }
}

void App::ClosePads() {
    for (SDL_Gamepad* g : pads_) {
        SDL_CloseGamepad(g);
    }
    pads_.clear();
}

void App::Press(Input in, bool repeatable) {
    // if (LauncherPainter::IntroPlaying()) { LauncherPainter::SkipIntro(); return; }: the press that ends the
    // opening does nothing else (no row, no held repeat)
    const auto a = FeedPastIntro(*model_, in, LauncherPainter::IntroPlaying(), [] { LauncherPainter::SkipIntro(); });
    if (!a) {
        held_.in.reset();
        return;
    }
    Handle(*a);
    held_.in = repeatable ? std::optional<Input>(in) : std::nullopt;
    held_.next = Now() + 0.40;
}

void App::OnEvent(const SDL_Event& e) {
    const bool blocked = art_running_; // the preparing screen takes no input
    switch (e.type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        quit_ = true;
        return;
    case SDL_EVENT_GAMEPAD_ADDED:
        if (SDL_Gamepad* g = SDL_OpenGamepad(e.gdevice.which)) {
            pads_.push_back(g);
        }
        return;
    default:
        break;
    }
    if (blocked) {
        return;
    }
    switch (e.type) {
    case SDL_EVENT_KEY_DOWN:
        switch (e.key.key) {
        case SDLK_UP:
            Handle(model_->Feed(Input::Up));
            break;
        case SDLK_DOWN:
            Handle(model_->Feed(Input::Down));
            break;
        case SDLK_LEFT:
            Handle(model_->Feed(Input::Left));
            break;
        case SDLK_RIGHT:
            Handle(model_->Feed(Input::Right));
            break;
        case SDLK_SPACE:
            if (model_->Typing()) {
                break; // a space in a code is ignored, never a press
            }
            [[fallthrough]];
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
            if (!e.key.repeat) {
                Handle(model_->Feed(Input::Confirm));
            }
            break;
        case SDLK_BACKSPACE:
            if (model_->Typing()) {
                model_->Erase();
                break;
            }
            if (!e.key.repeat) {
                Handle(model_->Feed(Input::Back));
            }
            break;
        case SDLK_ESCAPE:
            if (!e.key.repeat) {
                Handle(model_->Feed(Input::Back));
            }
            break;
        case SDLK_V:
            if ((e.key.mod & SDL_KMOD_CTRL) != 0 && !e.key.repeat) {
                Handle(Action::PasteCode);
            }
            break;
        case SDLK_C:
            if ((e.key.mod & SDL_KMOD_CTRL) != 0 && !e.key.repeat && !model_->HostCode().empty()) {
                Handle(Action::CopyCode);
                model_->Notice("Join code copied. Paste it into a chat with your friend.");
            }
            break;
        default:
            break;
        }
        break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        switch (e.gbutton.button) {
        case SDL_GAMEPAD_BUTTON_DPAD_UP:
            Press(Input::Up, true);
            break;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN:
            Press(Input::Down, true);
            break;
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT:
            Press(Input::Left, true);
            break;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:
            Press(Input::Right, true);
            break;
        case SDL_GAMEPAD_BUTTON_SOUTH:
        case SDL_GAMEPAD_BUTTON_START:
            Press(Input::Confirm, false);
            break;
        case SDL_GAMEPAD_BUTTON_EAST:
            Press(Input::Back, false);
            break;
        default:
            break;
        }
        break;
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
        held_.in.reset();
        break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        const bool y = e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY;
        if (!y && e.gaxis.axis != SDL_GAMEPAD_AXIS_LEFTX) {
            break;
        }
        int& cur = y ? stick_y_ : stick_x_;
        const int v = e.gaxis.value;
        const int d = v < -20000 ? -1 : v > 20000 ? 1 : (v > -10000 && v < 10000) ? 0 : cur;
        if (d != cur) {
            cur = d;
            if (d == 0) {
                held_.in.reset();
            } else {
                Press(y ? (d < 0 ? Input::Up : Input::Down) : (d < 0 ? Input::Left : Input::Right),
                      true);
            }
        }
        break;
    }
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        const float mx = e.type == SDL_EVENT_MOUSE_MOTION ? e.motion.x : e.button.x;
        const float my = e.type == SDL_EVENT_MOUSE_MOTION ? e.motion.y : e.button.y;
        const auto inside = [&](const std::array<float, 4>& r) {
            return mx >= r[0] && mx < r[2] && my >= r[1] && my < r[3];
        };
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button == SDL_BUTTON_RIGHT) {
            Handle(model_->Feed(Input::Back));
            break;
        }
        const bool click =
            e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button == SDL_BUTTON_LEFT;
        for (size_t i = 0; i < hits_.buttons.size(); ++i) {
            if (inside(hits_.buttons[i])) {
                if (click) {
                    Handle(model_->ClickButton(static_cast<int>(i)));
                } else {
                    model_->PointButton(static_cast<int>(i));
                }
                return;
            }
        }
        for (size_t i = 0; i < hits_.rows.size(); ++i) {
            if (inside(hits_.rows[i])) {
                if (click) {
                    Handle(model_->Click(static_cast<int>(i)));
                } else {
                    model_->Point(static_cast<int>(i));
                }
                return;
            }
        }
        break;
    }
    case SDL_EVENT_TEXT_INPUT:
        if (e.text.text != nullptr) {
            model_->TypeText(e.text.text);
        }
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        if (e.wheel.y != 0.0f) {
            Handle(model_->Feed(e.wheel.y > 0.0f ? Input::Up : Input::Down));
        }
        break;
    case SDL_EVENT_DROP_FILE:
        if (e.drop.data != nullptr && !model_->Busy() && model_->GetDialog() == DialogKind::None) {
            StartCheck(e.drop.data);
        }
        break;
    default:
        break;
    }
}

void App::Handle(Action a) {
    switch (a) {
    case Action::None:
        break;
    case Action::Play:
        StartGame();
        break;
    case Action::PickFolder:
        ShowPicker();
        break;
    case Action::SaveSettings:
        Save();
        break;
    case Action::MakeBundle:
        StartBundle();
        break;
    case Action::RebuildArt:
        RebuildArt();
        break;
    case Action::SaveDisplay:
        SaveDisplay();
        break;
    case Action::Quit:
        quit_ = true;
        break;
    case Action::HostStart:
        StartGame(Session::NetplayProfile::Role::Host);
        break;
    case Action::JoinStart:
        StartGame(Session::NetplayProfile::Role::Join);
        break;
    case Action::CopyCode:
        if (!model_->HostCode().empty() && !SDL_SetClipboardText(model_->HostCode().c_str())) {
            model_->Notice("The code could not be copied. Type it into the chat instead.");
        }
        break;
    case Action::PasteCode:
        if (char* text = SDL_GetClipboardText()) {
            if (*text == '\0') {
                model_->Notice("Nothing to paste: copy the code from the chat first.");
            } else {
                model_->PasteText(text);
            }
            SDL_free(text);
        }
        break;
    case Action::ShowGame:
        if (game_ != nullptr) {
            watching_ = false;
            SDL_HideWindow(window_);
        }
        break;
    case Action::StopGame:
        if (game_ != nullptr) {
            stop_requested_ = true;
            SDL_KillProcess(game_, true);
        }
        break;
    case Action::LinkAnyway:
        if (prime_handoff_) {
            const JStars::Online::Lobby::Handoff h = *prime_handoff_;
            prime_handoff_.reset();
            LOG_INFO(Frontend, "jstars launcher: firewall block rule present; linked relaunch anyway");
            link_blocked_ = true;
            using Role = Session::NetplayProfile::Role;
            StartGame(h.host ? Role::Host : Role::Join, &h);
        }
        break;
    case Action::LinkCheck:
        if (prime_handoff_) {
            const JStars::Online::Lobby::Handoff h = *prime_handoff_;
            prime_handoff_.reset();
            ContinueLink(h);
        }
        break;
    case Action::LinkBack:
        if (prime_handoff_) {
            // the other player is told at once (bye), and this player goes back to the in-game lobby
            const JStars::Online::Lobby::Handoff link = *prime_handoff_;
            prime_handoff_.reset();
            LOG_INFO(Frontend, "jstars launcher: firewall block rule present; the player went back");
            SendBye(link);
            const JStars::Online::Lobby::Handoff back =
                JStars::Online::Lobby::back_to_lobby(link, Firewall::BackReason());
            StartGame(Session::NetplayProfile::Role::Off, &back);
        }
        break;
    case Action::RunDoctor:
        StartDoctor();
        break;
    case Action::LobbyStart:
        Save(); // online may just have been turned on
        StartLobbyFromMenu();
        break;
    case Action::ShowBundle:
        if (!ShowInFolder(FromUtf8(model_->BundlePath()))) {
            model_->Notice("The folder could not be opened. The bundle is at " + model_->BundlePath());
        }
        break;
    case Action::AllowFirewall:
        if (!firewall_add_.valid()) {
            model_->SetBusy("Waiting for Windows to confirm...");
            const std::string exe = Utf8(exe_);
            firewall_add_ = std::async(std::launch::async, [exe] { return Firewall::AddRule(exe); });
        }
        break;
    }
    if (model_->WantsAddresses()) {
        model_->SetAddresses(Session::RankAddresses(ListAdapters()));
    }
}

void App::StartDoctor() {
    if (doctor_.valid()) {
        return;
    }
    const std::string dir = model_->GetSettings().game_dir;
    const bool online = model_->GetSettings().online;
    doctor_ = std::async(std::launch::async, [dir, online] {
        DoctorReport r;
        r.game = CheckGameFiles(dir);
        r.vulkan = CheckVulkan();
        r.udp = CheckUdp(online);
        return r;
    });
}

Session::NetplayProfile App::NetplayProfileFor(Session::NetplayProfile::Role role) const {
    // The tester profile (netplay_profile.h): the same match settings on both PCs and the built-in fight-state
    // list. A JSTARS_FIGHTSTATE or JSTARS_NETPLAY_WINDOW the launcher itself was started with still wins
    // (developer runs; the window is in the handshake digest, so both PCs need the same value).
    const JStars::Net::Profile::Settings t = JStars::Net::Profile::Tester();
    Session::NetplayProfile p = Session::TestNetplayDefaults();
    p.role = role;
    p.window = Session::WindowOverride(std::getenv("JSTARS_NETPLAY_WINDOW"), t.window);
    p.det_time = t.det_time;
    p.load_sync = t.load_sync;
    p.epoch_s = t.epoch_s;
    p.fightstate = t.fightstate;
    if (const char* f = std::getenv("JSTARS_FIGHTSTATE"); f != nullptr && *f != '\0') {
        p.fightstate = f;
    }
    if (role == Session::NetplayProfile::Role::Host) {
        p.port = Session::kNetplayPort;
        p.host_ip = model_->HostIp();
        p.code_file = Utf8(code_file_);
    } else if (role == Session::NetplayProfile::Role::Join) {
        p.code = model_->JoinCode();
    }
    if (role != Session::NetplayProfile::Role::Off) {
        p.status_file = Utf8(status_file_);
        p.signal_url = EffectiveSignalUrl(model_->GetSettings()); // launcher.json, else the release default
    }
    return p;
}

void App::Save() {
    const auto& s = model_->GetSettings();
    const std::string text = DumpSettings(s, settings_text_);
    if (WriteTextAtomic(settings_path_, text)) {
        settings_text_ = text;
    } else {
        model_->Notice("The settings could not be saved. Is this folder read-only?");
        LOG_ERROR(Frontend, "jstars launcher: could not write launcher.json");
    }
    // Online is the emulator's own network switch: off keeps every socket on 127.0.0.1.
    if (EmulatorSettings.IsConnectedToNetwork() != s.online) {
        EmulatorSettings.SetConnectedToNetwork(s.online);
        EmulatorSettings.Save();
    }
}

// The emulator's own window settings (the game, a second process, reads them when it starts). Only what changed is
// written; this window follows full screen on / off (always the borderless kind: no resolution switch here).
void App::SaveDisplay() {
    const Display::Config& d = model_->GetDisplay();
    bool changed = false;
    if (EmulatorSettings.IsFullScreen() != d.full_screen) {
        EmulatorSettings.SetFullScreen(d.full_screen);
        changed = true;
    }
    if (EmulatorSettings.GetFullScreenMode() != d.full_screen_mode) {
        EmulatorSettings.SetFullScreenMode(d.full_screen_mode);
        changed = true;
    }
    if (EmulatorSettings.GetWindowWidth() != d.width || EmulatorSettings.GetWindowHeight() != d.height) {
        EmulatorSettings.SetWindowWidth(d.width);
        EmulatorSettings.SetWindowHeight(d.height);
        changed = true;
    }
    if (changed) {
        EmulatorSettings.Save();
    }
    if (window_ != nullptr) {
        SDL_SetWindowFullscreen(window_, d.full_screen);
    }
}

void App::ShowPicker() {
    {
        std::scoped_lock lk{pick_mutex_};
        pick_done_ = false;
        picked_.reset();
    }
    model_->SetBusy("Choose your game folder in the window that opened.");
    const std::string where = model_->GetSettings().game_dir;
    SDL_ShowOpenFolderDialog(OnPicked, this, window_, where.empty() ? nullptr : where.c_str(),
                             false);
}

void App::StartCheck(const std::string& picked) {
    model_->SetBusy("Checking the game folder (reads a few files, copies nothing)...");
    check_ = std::async(std::launch::async, [p = FromUtf8(picked)] {
        const fs::path dir = ResolveGameFolder(p);
        return std::make_pair(Utf8(dir), CheckGame(dir));
    });
}

void App::PollJobs() {
    {
        std::optional<std::string> picked;
        bool done = false;
        {
            std::scoped_lock lk{pick_mutex_};
            if (pick_done_) {
                done = true;
                pick_done_ = false;
                picked = std::move(picked_);
            }
        }
        if (done) {
            if (picked) {
                StartCheck(*picked);
            } else {
                model_->FolderCancelled();
            }
        }
    }
    if (check_.valid() &&
        check_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        const auto [dir, chk] = check_.get();
        LOG_INFO(Frontend, "jstars launcher: game folder check: {} ({} problems, {} warnings, eboot known {})",
                 chk.ok ? "ok" : "refused", chk.problems.size(), chk.warnings.size(), chk.eboot_known);
        Handle(model_->FolderChecked(dir, chk));
    }
    if (bundle_done_.exchange(false)) {
        if (bundle_thread_.joinable()) {
            bundle_thread_.join();
        }
        model_->BundleMade(bundle_result_.path, bundle_result_.error);
    }
    if (firewall_check_.valid() &&
        firewall_check_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        model_->SetFirewallNeeded(firewall_check_.get());
    }
    if (firewall_add_.valid() && firewall_add_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        const bool ok = firewall_add_.get();
        LOG_INFO(Frontend, "jstars launcher: firewall rule {}", ok ? "added" : "not added");
        model_->SetBusy("");
        Handle(model_->FirewallDone(ok));
    }
    if (doctor_.valid() && doctor_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        const DoctorReport r = doctor_.get();
        LOG_INFO(Frontend, "jstars launcher: PC check: game files {}, vulkan {}, udp port {}",
                 r.game.ok ? "ok" : "problem", r.vulkan.ok ? "ok" : "problem", r.udp.ok ? "ok" : "problem");
        model_->DoctorDone(r);
    }
    if (held_.in && Now() >= held_.next) {
        Handle(model_->Feed(*held_.in));
        held_.next = Now() + 0.12;
    }
}

void App::EnsureArt() {
    if (!art_started_) {
        bool have = false;
        try {
            have = Exists(art_dir_ / "manifest.json") &&
                   (art_env_ || !Assets::NeedsBuild(art_dir_));
        } catch (const std::exception&) {
            have = false;
        }
        const auto& s = model_->GetSettings();
        if (!have && s.game_dir.empty()) {
            return; // the art is made from the game folder: wait for it
        }
        if (!s.game_dir.empty()) {
            SetProcessEnv("JSTARS_GAME_DIR", s.game_dir);
        }
        art_started_ = true;
        art_t0_ = Now();
        Art::Load(); // starts the build when the folder is missing or old
        art_running_ = Assets::HubArtJob::StartIfNeeded(art_dir_, art_env_);
        if (art_running_) {
            LOG_INFO(Frontend, "jstars launcher: preparing the menu art from the game copy");
        }
        return;
    }
    if (art_running_) {
        art_running_ = Assets::HubArtJob::StartIfNeeded(art_dir_, art_env_);
        if (art_running_) {
            return;
        }
        Art::Load(); // reads the new folder
        LOG_INFO(Frontend, "jstars launcher: menu art ready after {:.1f} s: {}", Now() - art_t0_,
                 Art::HasManifest() ? "yes" : "no");
        if (Art::HasManifest() && !model_->GetSettings().art_built) {
            model_->SetArtBuilt(true);
            Save();
        }
        return;
    }
    Art::Load();
}

void App::Paint() {
    hits_ = {};
    // Minimised (or started minimised): the window has no area, so the design scale is 0 and every text size with it
    // (ImGui asserts on a 0 font size). Nothing to paint or click; painting resumes when the window is restored.
    if (const ImVec2 ds = ImGui::GetIO().DisplaySize; !(ds.x >= 1.0f && ds.y >= 1.0f)) {
        return;
    }
    if (art_running_) {
        PaintPreparing();
        return;
    }
    const View v = model_->BuildView();
    const bool hub = art_started_ && Art::HasManifest() && HubPainter::Ready() && Art::FontReady();
    // the main page in the main menu's art; any piece missing (an older art folder, a damaged
    // copy): the page below, as before
    if (hub && v.page == Page::Main && LauncherPainter::Ready()) {
        LauncherPainter::View lv;
        for (const auto& r : v.rows) {
            lv.rows.push_back(LauncherPainter::Row{r.label, r.value, RowArtKey(r.id), r.focused,
                                                   r.id == RowId::GameFolder, r.toggle});
            if (r.id == RowId::Enhanced) {
                lv.chip = r.value;
            }
        }
        lv.help = v.help;
        lv.notice = v.notice;
        for (const auto& g : v.guide) {
            lv.guide.push_back(HubPainter::PageGuide{g.icons, g.label});
        }
        LauncherPainter::Paint(lv, ImGui::GetTime(), &hits_);
        if (v.dialog != DialogKind::None || !v.busy.empty()) {
            HubPainter::PageView pv;
            pv.key = v.key;
            pv.overlay_only = true;
            pv.dialog = v.dialog != DialogKind::None;
            pv.dialog_title = v.dialog_title;
            pv.dialog_text = v.dialog_text;
            for (const auto& b : v.buttons) {
                pv.dialog_buttons.push_back(HubPainter::NetplayButton{b.label, b.focused});
            }
            pv.busy = v.busy;
            HubPainter::PaintPage(pv, ImGui::GetTime(), &hits_);
        }
        return;
    }
    if (hub) {
        HubPainter::PageView pv;
        pv.key = v.key;
        pv.title = v.title;
        pv.status = v.status;
        pv.body = v.body;
        for (const auto& r : v.rows) {
            pv.rows.push_back(HubPainter::PageRow{r.label, r.value, r.focused, r.enabled});
        }
        pv.help = v.help;
        pv.notice = v.notice;
        pv.dialog = v.dialog != DialogKind::None;
        pv.dialog_title = v.dialog_title;
        pv.dialog_text = v.dialog_text;
        for (const auto& b : v.buttons) {
            pv.dialog_buttons.push_back(HubPainter::NetplayButton{b.label, b.focused});
        }
        pv.busy = v.busy;
        for (const auto& g : v.guide) {
            pv.guide.push_back(HubPainter::PageGuide{g.icons, g.label});
        }
        HubPainter::PaintPage(pv, ImGui::GetTime(), &hits_);
        return;
    }
    PaintPlain(v);
}

void App::PaintPlain(const View& v) {
    Plain p;
    p.Text(v.title, 120, 60, 64, kText);
    p.Text(v.status, 1800, 80, 30, kDim, 1.0f);
    p.Box(120, 150, 1800, 154, kGold);
    float y = 200;
    if (!v.body.empty()) {
        y += p.Text(v.body, 120, y, 36, kText, 0.0f, 1680) + 50;
    }
    const bool dialog = v.dialog != DialogKind::None;
    // the rows stay above the help line (950) like the art painter's (list_fit.h)
    int focus = -1;
    for (size_t i = 0; i < v.rows.size(); ++i) {
        if (v.rows[i].focused) {
            focus = static_cast<int>(i);
        }
    }
    const Overlay::ListFit::Fit fit =
        Overlay::ListFit::Compute(static_cast<int>(v.rows.size()), focus, y, 940.0f, 70.0f, 12.0f, 50.0f);
    const float rh = fit.row_h;
    for (size_t i = 0; i < v.rows.size(); ++i) {
        const auto& r = v.rows[i];
        if (static_cast<int>(i) < fit.first || static_cast<int>(i) >= fit.first + fit.count) {
            if (!dialog) {
                hits_.rows.push_back(std::array<float, 4>{0, 0, 0, 0}); // scrolled out: no mouse target
            }
            continue;
        }
        if (r.focused) {
            p.Box(160, y, 1760, y + rh, IM_COL32(255, 204, 0, 45));
            p.Box(160, y, 168, y + rh, kGold);
        }
        const float ty = y + (rh - 46.0f) / 2.0f;
        p.Text(r.label, 200, ty, 40, r.enabled ? (r.focused ? kGold : kText) : kDim);
        if (!r.value.empty()) {
            p.Clip(1000, y, 1740, y + rh);
            p.Text(r.value, 1000, ty, 40, r.focused ? kText : kDim);
            p.Unclip();
        }
        if (!dialog) {
            hits_.rows.push_back(p.Screen(160, y, 1760, y + rh));
        }
        y += rh + fit.gap;
    }
    if (!v.help.empty()) {
        p.Text(v.help, 120, 950, 32, v.notice ? kGold : kDim, 0.0f, 1680);
    }
    std::string guide;
    for (const auto& g : v.guide) {
        std::string keys;
        for (const auto& ic : g.icons) {
            keys += (keys.empty() ? "" : "/") + KeyName(ic);
        }
        guide += (guide.empty() ? "" : "     ") + std::string("[") + keys + "] " + g.label;
    }
    p.Text(guide, 1800, 1010, 28, kDim, 1.0f);
    if (dialog) {
        p.Box(0, 0, 1920, 1080, IM_COL32(0, 0, 0, 170));
        p.Box(360, 260, 1560, 820, IM_COL32(24, 24, 30, 255));
        p.Frame(360, 260, 1560, 820, kGold, 3);
        p.Text(v.dialog_title, 960, 300, 46, kGold, 0.5f);
        float ty = 390;
        for (const auto& para : v.dialog_text) {
            ty += p.Text(para, 420, ty, 32, kText, 0.0f, 1080) + 14;
        }
        const float bw = 380, bh = 70, gap = 40;
        const float n = static_cast<float>(v.buttons.size());
        float bx = 960 - (n * bw + (n - 1) * gap) / 2;
        for (const auto& b : v.buttons) {
            p.Box(bx, 710, bx + bw, 710 + bh, b.focused ? IM_COL32(255, 204, 0, 90) : IM_COL32(50, 50, 60, 255));
            if (b.focused) {
                p.Frame(bx, 710, bx + bw, 710 + bh, kGold, 2);
            }
            p.Text(b.label, bx + bw / 2, 724, 34, kText, 0.5f);
            hits_.buttons.push_back(p.Screen(bx, 710, bx + bw, 710 + bh));
            bx += bw + gap;
        }
    }
    if (!v.busy.empty()) {
        p.Box(0, 0, 1920, 1080, IM_COL32(0, 0, 0, 170));
        p.Box(460, 430, 1460, 650, IM_COL32(24, 24, 30, 255));
        p.Text(v.busy, 960, 470, 34, kText, 0.5f);
        p.Bar(560, 590, 800, ImGui::GetTime());
    }
}

void App::PaintPreparing() {
    Plain p;
    p.Text("Preparing the menu art", 120, 60, 64, kText);
    p.Box(120, 150, 1800, 154, kGold);
    p.Text("The menus are drawn with the game's own art, made from your own game copy. This "
           "happens once and takes about a minute. Nothing is copied out of your game folder "
           "and nothing is downloaded.",
           120, 220, 36, kText, 0.0f, 1680);
    const int secs = static_cast<int>(Now() - art_t0_);
    p.Bar(120, 520, 1680, ImGui::GetTime());
    p.Text(std::to_string(secs) + " s", 1800, 550, 32, kDim, 1.0f);
}

void App::StartGame(Session::NetplayProfile::Role role, const JStars::Online::Lobby::Handoff* lobby) {
    using Role = Session::NetplayProfile::Role;
    const bool lobby_link = lobby != nullptr && lobby->kind == JStars::Online::Lobby::HandoffKind::Link;
    const Settings& s = model_->GetSettings();
    const fs::path game_dir = FromUtf8(s.game_dir);
    const fs::path eboot = game_dir / "eboot.bin";
    if (!Exists(eboot)) {
        model_->Notice("eboot.bin is missing from the game folder. Choose the folder again.");
        return;
    }
    if (!Exists(exe_)) {
        model_->Notice("shadps4.exe is missing from this folder. Unzip the whole download again.");
        return;
    }
    // the shared save of a linked session (session_save.h): the lobby game that just ended left the host's save in
    // its session folder; a linked start runs on a copy of it, every other start removes the copy
    // (bound to the lobby session id; join-by-code has none). Every linked start gets a session save root, never the
    // players' own saves: the host's save, else an empty folder where the game makes a fresh save (PRERELEASE S3).
    // A host save this PC cannot use never falls back to another save: the start is refused (both PCs on the same
    // save, or no match). Decided before this start touches the session record, so a refusal leaves no half session.
    namespace SS = JStars::Online::SessionSave;
    std::string save_note, save_id;
    bool host_save_unusable = false;
    const bool linked = role != Role::Off;
    const fs::path save_root =
        SS::PrepareRoot(session_dir_, lobby_link ? lobby->sid : std::string(), user_ / "jstars" / "session_save",
                        root_ / "user" / "minimal_save", linked, &save_note, &save_id, &host_save_unusable);
    LOG_INFO(Frontend, "jstars launcher: save: {}{}", save_note, save_id.empty() ? "" : " (" + save_id + ")");
    if (linked && save_root.empty()) {
        LOG_ERROR(Frontend, "jstars launcher: {}; the online match is not started",
                  host_save_unusable ? "the host's save could not be used" : "no session save folder");
        if (lobby_link) {
            SendBye(*lobby, host_save_unusable ? SS::kByeReasonSave : "");
        } else if (role == Role::Join) {
            // join-by-code: the host waits on the session of the code; tell it this side will not come
            JStars::Net::Traversal::LadderCode code;
            if (JStars::Net::Traversal::DecodeLadderCode(model_->JoinCode(), code) == JStars::Net::JoinCodeError::Ok) {
                JStars::Online::Lobby::Handoff link;
                link.kind = JStars::Online::Lobby::HandoffKind::Link;
                link.host = false;
                link.sid = JStars::Net::Traversal::SessionId(code.nonce);
                char hex[17];
                std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(code.nonce));
                link.nonce = hex;
                SendBye(link);
            }
        }
        model_->NetplayEnded(host_save_unusable ? SS::kHostSaveUnusableText
                                                : "The online match could not start: its save folder could not be made.",
                             false);
        return;
    }
    const auto sessions = user_ / "jstars" / "sessions";
    session_ = {};
    session_.id = RandomId();
    session_.started = Session::Clock::now();
    session_.online = s.online;
    session_.record_perf = s.record_perf;
    session_.mode = Mode::Key(s.mode);
    session_.netplay = role == Role::Host ? "host" : role == Role::Join ? "join" : "";
    session_dir_ = sessions / Session::Stamp(session_.started);
    std::error_code ec;
    fs::create_directories(session_dir_, ec);
    session_since_ = fs::file_time_type::clock::now();
    code_file_ = session_dir_ / "join_code.txt";
    fs::remove(code_file_, ec);
    fs::remove(session_dir_ / JStars::Online::Lobby::kHandoffFile, ec);
    launch_id_ = RandomId();
    handoff_seen_ = 0.0;
    status_file_ = session_dir_ / "net_status.txt";
    fs::remove(status_file_, ec);
    net_t0_ = Now();
    Session::NetplayProfile profile = NetplayProfileFor(role);
    if (lobby_link) {
        // the lobby's room: no address and no join code; the connection ladder meets the other PC through the
        // session id (LOBBY_ROOMS_API "The linked relaunch")
        profile.host_ip.clear();
        profile.code = "lobby";
    }
    if (role != Role::Off && profile.window > 0 && profile.fightstate.empty()) {
        LOG_WARNING(Frontend, "jstars launcher: no fight-state region list for the online match yet");
    }

    SDL_Environment* env = SDL_CreateEnvironment(true);
    SDL_SetEnvironmentVariable(env, "JSTARS_SESSION_DIR", Utf8(session_dir_).c_str(), true);
    SDL_SetEnvironmentVariable(env, JStars::Online::Lobby::kEnvLaunchId, launch_id_.c_str(), true);
    if (s.record_perf) {
        SDL_SetEnvironmentVariable(env, "JSTARS_PERF_FILE", Utf8(session_dir_ / "perf.csv").c_str(),
                                   true);
    } else {
        SDL_UnsetEnvironmentVariable(env, "JSTARS_PERF_FILE");
    }
    // Support-bundle diagnostics of the tester profile (per-thread CPU with the perf file, crash report).
    SDL_UnsetEnvironmentVariable(env, "JSTARS_PERF_THREADS_S");
    for (const auto& [key, value] : JStars::Net::Profile::TesterSessionEnv(s.record_perf)) {
        SDL_SetEnvironmentVariable(env, key.c_str(), value.c_str(), true);
    }
    // the in-game hub (touchpad hold / F2) is always there when this build has online play: with online off it offers
    // to turn it on (online lives only in the game, owner 2026-12-04)
    if (online_available_) {
        SDL_SetEnvironmentVariable(env, "JSTARS_HUB", "1", true);
    } else {
        SDL_UnsetEnvironmentVariable(env, "JSTARS_HUB");
    }
    SDL_SetEnvironmentVariable(env, "JSTARS_MODE", Mode::Key(s.mode), true);
    SDL_SetEnvironmentVariable(env, "JSTARS_GAME_DIR", s.game_dir.c_str(), true);
    SDL_UnsetEnvironmentVariable(env, "JSTARS_LAUNCHER");
    // Release switches on in both modes (A/B 2026-12-04, runs 110258 and 110739): early present (presentation only)
    // and late input (pad sampled at the game's read). A value the launcher itself was started with still wins.
    for (const char* k : {"JSTARS_LOWLAT_EARLY", "JSTARS_LATE_INPUT"}) {
        if (const char* v = std::getenv(k); v == nullptr || *v == '\0') {
            SDL_SetEnvironmentVariable(env, k, "1", true);
        }
    }
    // online 1v1: one place builds the netplay settings (Role::Off clears them all)
    auto netplay_env = Session::NetplayEnv(profile);
    if (profile.role != Session::NetplayProfile::Role::Off) {
        // JSTARS_NETPLAY_PROFILE=tester and the rest of the tester profile's variables NetplayEnv does not set.
        for (auto& [key, value] : JStars::Net::Profile::TesterEnv()) {
            const bool set = std::any_of(netplay_env.begin(), netplay_env.end(),
                                         [&](const auto& kv) { return kv.first == key; });
            if (!set) {
                netplay_env.emplace_back(key, value);
            }
        }
    } else {
        netplay_env.emplace_back(JStars::Net::Profile::kProfileVar, std::string());
    }
    // the meeting Worker for the lobby (rooms) and the connection ladder; the install id when launcher.json has one
    if (const std::string& url = EffectiveSignalUrl(s); !url.empty()) {
        netplay_env.emplace_back(JStars::Online::Lobby::kEnvSignal, url);
    }
    if (!s.install_id.empty()) {
        netplay_env.emplace_back("JSTARS_INSTALL_ID", s.install_id);
    }
    // the connection ladder's events of every online start, beside the session's logs (the support bundle takes it)
    netplay_env.emplace_back("JSTARS_NETPLAY_EVENTS_FILE",
                             role != Role::Off ? Utf8(session_dir_ / Session::kNetEventsFile) : std::string());
    if (lobby != nullptr) {
        // the lobby's own variables last, so they win (role, nonce, sid, autostart, lobby open / reason)
        for (auto& kv : JStars::Online::Lobby::handoff_env(*lobby)) {
            netplay_env.emplace_back(std::move(kv));
        }
    } else {
        for (const char* k : {JStars::Online::Lobby::kEnvNonce, JStars::Online::Lobby::kEnvSid, JStars::Online::Lobby::kEnvKey,
                              JStars::Online::Lobby::kEnvAutostart, JStars::Online::Lobby::kEnvLobbySession,
                              JStars::Online::Lobby::kEnvLobbyRoom, JStars::Online::Lobby::kEnvLobbyOpen,
                              JStars::Online::Lobby::kEnvLobbyReason, JStars::Online::Lobby::kEnvLobbyRematch,
                              JStars::Online::Lobby::kEnvLobbyRematchHost,
                              "JSTARS_LOBBY_PEER"}) {
            netplay_env.emplace_back(k, std::string());
        }
    }
    {
        // TEST ONLY lobby autopilot / test variables the launcher inherited (online/lobby_autopilot.h): a lobby start
        // (the --lobby game, every relaunch) gets only the ones it needs; any other start never gets the autopilot
        namespace LB = JStars::Online::Lobby;
        if (lobby != nullptr) {
            const LB::ApStart kind =
                lobby_link ? LB::ApStart::Link : lobby_start_ ? LB::ApStart::Lobby : LB::ApStart::Return;
            if (kind == LB::ApStart::Link) {
                ap_.last_sid = lobby->sid;
                ap_.last_host = lobby->host;
            } else if (kind == LB::ApStart::Return) {
                ++ap_.returns;
            }
            for (auto& kv : LB::autopilot_env(ap_, kind, lobby_link && lobby->host)) {
                netplay_env.emplace_back(std::move(kv));
            }
            if (Autopilot()) {
                LOG_INFO(Frontend, "jstars lobby autopilot: {} start{}",
                         kind == LB::ApStart::Link ? "linked" : kind == LB::ApStart::Lobby ? "first lobby" : "return",
                         kind == LB::ApStart::Return && ap_.returns == 1 && ap_.cfg.rematch ? " (step 2: rematch)"
                         : kind == LB::ApStart::Return                                      ? " (autopilot done)"
                                                                                            : "");
            }
        } else {
            for (const char* k : LB::autopilot_strip_vars()) {
                if (std::string_view(k).rfind("JSTARS_LOBBY_AUTOPILOT", 0) == 0 || k == LB::kEnvLauncherAutostart) {
                    netplay_env.emplace_back(k, std::string());
                }
            }
        }
        lobby_start_ = false;
    }
    // the linked session's shared save (session_save.h)
    netplay_env.emplace_back(JStars::Online::SessionSave::kEnvSaveRoot, save_root.empty() ? "" : Utf8(save_root));
    // which save that is: a word of the match settings, so two PCs on different saves never link (both refuse with
    // kHostSaveUnusableText)
    netplay_env.emplace_back(JStars::Online::SessionSave::kEnvSaveId, linked ? save_id : std::string());
    for (const auto& [key, value] : netplay_env) {
        if (value.empty()) {
            SDL_UnsetEnvironmentVariable(env, key.c_str());
        } else {
            SDL_SetEnvironmentVariable(env, key.c_str(), value.c_str(), true);
        }
    }

    const std::string exe = Utf8(exe_), eb = Utf8(eboot), cwd = Utf8(root_);
    const char* args[] = {exe.c_str(), "-g", eb.c_str(), nullptr};
    const SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, const_cast<char**>(args));
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ENVIRONMENT_POINTER, env);
    SDL_SetStringProperty(props, SDL_PROP_PROCESS_CREATE_WORKING_DIRECTORY_STRING, cwd.c_str());
    // The game opens the pads itself; the launcher lets go of them while it runs.
    ClosePads();
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    pads_up_ = false;
    WaitForLastGame(); // the previous copy may still hold its memory (a start in the same second crashed, C7)
    game_ = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    SDL_DestroyEnvironment(env);
#ifdef _WIN32
    if (game_ != nullptr) {
        last_game_pid_ = SDL_GetNumberProperty(SDL_GetProcessProperties(game_), SDL_PROP_PROCESS_PID_NUMBER, 0);
        last_game_ = last_game_pid_ > 0 ? OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(last_game_pid_))
                                        : nullptr;
    }
#endif
    if (game_ == nullptr) {
        LOG_ERROR(Frontend, "jstars launcher: the game could not start: {}", SDL_GetError());
        model_->Notice(std::string("The game could not start: ") + SDL_GetError());
        SDL_InitSubSystem(SDL_INIT_GAMEPAD);
        OpenPads();
        return;
    }
#ifdef _WIN32
    // The launcher holds the foreground now. Once it hides, Windows' focus rules keep the game's window (made seconds
    // later) in the background, and an exclusive full screen window without the focus minimizes itself. Hand the
    // foreground right to the game while we still have it (fails harmlessly when the launcher is already hidden).
    if (const auto pid = SDL_GetNumberProperty(SDL_GetProcessProperties(game_), SDL_PROP_PROCESS_PID_NUMBER, 0);
        pid > 0 && !AllowSetForegroundWindow(static_cast<DWORD>(pid))) {
        LOG_INFO(Frontend, "jstars launcher: no foreground hand-off to the game (error {})", GetLastError());
    }
#endif
    LOG_INFO(Frontend, "jstars launcher: game started (session {}, mode {}, online {}, netplay {})",
             session_.id, session_.mode, s.online ? "on" : "off",
             session_.netplay.empty() ? "off" : session_.netplay);
    held_.in.reset();
    stick_x_ = stick_y_ = 0;
    stop_requested_ = false;
    link_ = {};
    log_tails_.clear();
    if (lobby != nullptr) {
        // a lobby relaunch: the game draws its own Connecting cover; the launcher stays out of sight and
        // reads the next hand-off when this game ends
        SDL_HideWindow(window_);
    } else if (role != Role::Off) {
        // stay up: the host copies the code here, the joiner sees Connecting and the reason if
        // the link does not come up
        const fs::path logs = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
        log_tails_.push_back(LogTail{logs / "shad_log.txt"});
        log_tails_.push_back(LogTail{logs / "CUSA01593.log"});
        for (auto& t : log_tails_) {
            std::error_code e2;
            const auto size = fs::file_size(t.path, e2);
            t.offset = e2 ? 0 : size; // only what this game writes
        }
        watching_ = true;
        next_poll_ = 0.0;
        model_->NetplayStarted(true);
    } else {
        SDL_HideWindow(window_);
    }
}

// Before a start: the game this launcher started last must be gone, its memory released (it may still be closing when
// a lobby relaunch or a quick restart comes). Bounded: after kLastGameWaitMs the start goes ahead (the game then
// retries its memory itself, memory_reserve.h).
void App::WaitForLastGame() {
#ifdef _WIN32
    constexpr DWORD kLastGameWaitMs = 15000;
    if (last_game_ == nullptr) {
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const DWORD r = WaitForSingleObject(last_game_, kLastGameWaitMs);
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    if (r == WAIT_OBJECT_0) {
        if (ms >= 50) {
            LOG_INFO(Frontend, "jstars launcher: waited {} ms for the previous game (PID {}) to close", ms,
                     last_game_pid_);
        }
    } else {
        LOG_WARNING(Frontend, "jstars launcher: the previous game (PID {}) is still running after {} ms; starting anyway",
                    last_game_pid_, ms);
    }
    CloseHandle(last_game_);
    last_game_ = nullptr;
    last_game_pid_ = 0;
#endif
}

void App::PollLink() {
    if (Now() < next_poll_) {
        return;
    }
    next_poll_ = Now() + 0.5;
    if (session_.netplay == "host" && model_->HostCode().empty()) {
        if (const auto text = ReadText(code_file_)) {
            const std::string code = Session::CodeFromFile(*text);
            if (!code.empty()) {
                model_->SetHostCode(code);
                SDL_RaiseWindow(window_); // the game window opened on top
            }
        }
    }
    if (!session_.netplay.empty()) {
        if (const auto text = ReadText(status_file_)) {
            model_->SetNetStatus(JStars::Net::Traversal::ParseNetStatus(*text), static_cast<int>(Now() - net_t0_));
        }
    }
    for (auto& t : log_tails_) {
        const std::string text = t.Read();
        if (!text.empty()) {
            MergeLog(link_, Session::ScanNetplayLog(text));
        }
    }
    model_->SetLink(link_);
    if (link_.linked && watching_ && Session::NetplayEndText(link_, "").empty()) {
        LOG_INFO(Frontend, "jstars launcher: the online match is running; launcher hidden");
        watching_ = false;
        SDL_HideWindow(window_);
    }
}

void App::WatchGame() {
    int code = 0;
    if (SDL_WaitProcess(game_, false, &code)) {
        SDL_DestroyProcess(game_);
        game_ = nullptr;
        watching_ = false;
        OnGameExit(code);
        return;
    }
    WatchHandoff();
    PollLink();
}

void App::WaitForGame() {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        // the window is hidden; nothing to do until the game ends
    }
    int code = 0;
    if (!SDL_WaitProcess(game_, false, &code)) {
        WatchHandoff();
        SDL_Delay(100);
        return;
    }
    SDL_DestroyProcess(game_);
    game_ = nullptr;
    OnGameExit(code);
}

void App::WatchHandoff() {
    namespace LB = JStars::Online::Lobby;
    if (game_ == nullptr || stop_requested_) {
        return;
    }
    if (handoff_seen_ == 0.0) {
        std::error_code ec;
        if (fs::exists(session_dir_ / LB::kHandoffFile, ec)) {
            handoff_seen_ = Now();
            LOG_INFO(Frontend, "jstars launcher: lobby hand-off written; waiting for the game to end");
        }
        return;
    }
    if (Now() - handoff_seen_ >= static_cast<double>(LB::kQuitGraceMs) / 1000.0) {
        // shutdown hangs must not strand the player (the other side waits): end it by PID. The save write was
        // already finished before the game wrote the file.
        LOG_WARNING(Frontend, "jstars launcher: the game did not end {} s after its lobby hand-off; ending it",
                    LB::kQuitGraceMs / 1000);
        SDL_KillProcess(game_, true);
        handoff_seen_ = Now() + 3600.0; // once
    }
}

// Hand-off files left by a launcher that died between write and read: never read, removed at start (LOBBY_REVIEW F9).
void App::ClearStaleHandoffs() {
    std::error_code ec;
    const fs::path sessions = user_ / "jstars" / "sessions";
    for (auto it = fs::directory_iterator(sessions, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::error_code e2;
        fs::remove(it->path() / JStars::Online::Lobby::kHandoffFile, e2);
    }
}

int64_t SteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool App::TakeLobbyHandoff() {
    namespace LB = JStars::Online::Lobby;
    const fs::path file = session_dir_ / LB::kHandoffFile;
    const auto text = ReadText(file);
    if (!text) {
        return false;
    }
    std::error_code ec;
    fs::remove(file, ec); // used once
    LB::Handoff h;
    if (const std::string why = LB::parse_handoff(*text, launch_id_, SteadyMs(), &h); !why.empty()) {
        LOG_ERROR(Frontend, "jstars launcher: lobby hand-off refused: {}", why);
        JStars::Online::SessionSave::DropStash(session_dir_); // never reused by a later start
        return false;
    }
    const LB::Mode mine = model_->GetSettings().mode == Mode::Mode::Enhanced ? LB::Mode::Enhanced : LB::Mode::Base;
    // The game is this same exe, so its build always matches; only the mode can differ.
    if (const std::string why = LB::handoff_refusal(h, mine); !why.empty()) {
        LOG_ERROR(Frontend, "jstars launcher: lobby hand-off refused (mode)");
        JStars::Online::SessionSave::DropStash(session_dir_);
        model_->Notice(why);
        return false;
    }
    using Role = Session::NetplayProfile::Role;
    if (h.kind == LB::HandoffKind::Link) {
        return ContinueLink(h); // the firewall question was the game's (hub), never the launcher's here
    } else {
        LOG_INFO(Frontend, "jstars launcher: lobby hand-off: back to the lobby");
        if (LB::rematch_once(h, rematch_offered_)) {
            LOG_INFO(Frontend, "jstars launcher: lobby hand-off: this session's rematch was offered already: none now");
        }
        if (link_blocked_ || Firewall::QueryWithin(exe_, 1500).blocked) {
            h.reason = Firewall::WithBlockHint(h.reason, true);
        }
        link_blocked_ = false;
        StartGame(Role::Off, &h);
    }
    return game_ != nullptr;
}

// The linked relaunch. The firewall question and the block message live in the game's hub now (owner 2026-12-04:
// online only in the game): the launcher never comes to the front here. It reads the status once (at most 1.5 s, one
// query thread at most) only to name a block rule if the link then fails ("Could not reach the other player").
bool App::ContinueLink(const JStars::Online::Lobby::Handoff& h) {
    using Role = Session::NetplayProfile::Role;
    const Firewall::Status st = Firewall::QueryWithin(exe_, 1500);
    link_blocked_ = st.known && st.enabled && st.blocked;
    LOG_INFO(Frontend, "jstars launcher: lobby hand-off: linked relaunch as {} (firewall {})", h.host ? "host" : "join",
             !st.known ? "unknown" : link_blocked_ ? "blocks the game" : st.rule ? "rule present" : "no rule");
    StartGame(h.host ? Role::Host : Role::Join, &h);
    return game_ != nullptr;
}

// --lobby (or JSTARS_LAUNCHER_AUTOSTART=lobby): no pages; the game starts unlinked into the lobby, as after a return
// (JSTARS_LOBBY_OPEN=1), with this launcher's session folder, launch id and signal_url (or the release default).
// Online must already be on in launcher.json: the switch never turns it on.
void App::StartLobby() {
    namespace LB = JStars::Online::Lobby;
    const Settings& s = model_->GetSettings();
    if (!s.online) {
        LOG_ERROR(Frontend, "jstars launcher: --lobby: this build has no online play; staying on the pages");
        model_->Notice("This test build can't start the game into the lobby.");
        lobby_start_ = false;
        ap_.cfg = {};
        return;
    }
    LB::Handoff h;
    h.kind = LB::HandoffKind::Return;
    h.mode = s.mode == Mode::Mode::Enhanced ? LB::Mode::Enhanced : LB::Mode::Base;
    const std::string url = EffectiveSignalUrl(s);
    LOG_INFO(Frontend, "jstars launcher: --lobby: the game starts into the lobby (server {})",
             url.empty() ? std::string("none") : url);
    StartGame(Session::NetplayProfile::Role::Off, &h);
    lobby_start_ = false;
}

// The main page's "Online lobby": the game starts unlinked into the lobby exactly as --lobby does (JSTARS_LOBBY_OPEN=1,
// this launcher's session folder, launch id and signal_url or the release default), never with a test autopilot.
// The model already turned online on (through "Turn online on?") and asked the firewall question when it was due.
void App::StartLobbyFromMenu() {
    namespace LB = JStars::Online::Lobby;
    const Settings& s = model_->GetSettings();
    const std::string url = EffectiveSignalUrl(s);
    if (!s.online || url.empty()) {
        model_->Notice(url.empty() ? "No lobby server is set in this build." : "Online is off.");
        return;
    }
    if (Autopilot()) {
        LOG_WARNING(Frontend, "jstars launcher: Online lobby: the test autopilot is not used for a menu start");
        ap_.cfg = {};
    }
    LB::Handoff h;
    h.kind = LB::HandoffKind::Return;
    h.mode = s.mode == Mode::Mode::Enhanced ? LB::Mode::Enhanced : LB::Mode::Base;
    LOG_INFO(Frontend, "jstars launcher: Online lobby: the game starts into the lobby");
    lobby_start_ = false;
    StartGame(Session::NetplayProfile::Role::Off, &h);
}

// The launcher comes to the front for a choice between two games (pads open once, window up).
void App::FrontForChoice() {
    if (!pads_up_) {
        SDL_InitSubSystem(SDL_INIT_GAMEPAD);
        OpenPads();
        pads_up_ = true;
    }
    SDL_ShowWindow(window_);
    SDL_RaiseWindow(window_);
}

void App::SendBye(const JStars::Online::Lobby::Handoff& link, const std::string& reason) {
    JStars::Online::Lobby::Request req;
    // the launcher's own Worker (launcher.json or the release's), never one from the hand-off
    const std::string base = EffectiveSignalUrl(model_->GetSettings());
    if (base.empty() || !JStars::Online::Lobby::req_bye(link, &req, reason)) {
        LOG_WARNING(Frontend, "jstars launcher: no bye sent (no lobby server or no session)");
        return;
    }
    // a short background call: the relaunch does not wait for it
    std::thread([base, req] {
#ifdef _WIN32
        // the system's WinHTTP, as the lobby uses (the bundled TLS library missed roots Windows fetches on demand)
        if (auto http = JStars::Net::Traversal::MakeSystemHttpClient(); http && !req.body.empty()) {
            (void)http->Request(base + req.path, req.body, 5000, {}); // no log: the logger may be gone at exit
            return;
        }
#endif
        httplib::Client cli(base);
        cli.set_connection_timeout(5, 0);
        cli.set_read_timeout(5, 0);
        cli.set_write_timeout(5, 0);
        const httplib::Headers headers{{"User-Agent", "jstars-launcher/1"}};
        (void)cli.Post(req.path, headers, req.body, "application/json"); // no log: the logger may be gone at exit
    }).detach();
    LOG_INFO(Frontend, "jstars launcher: bye sent (in the background)");
}

void App::PollFirewallPrime() {
    if (!prime_.Active()) {
        return;
    }
    // the rule query runs on its own thread; its answer is picked up here (PRERELEASE nit: never on the UI thread)
    bool rule = false;
    if (prime_query_.valid() && prime_query_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        rule = prime_query_.get().rule;
        prime_query_ = {};
    }
    if (!prime_query_.valid() && Now() >= prime_next_query_) {
        prime_next_query_ = Now() + 0.5;
        prime_query_ = Firewall::QueryAsync(exe_);
    }
    if (!prime_.Step(Now(), rule)) {
        return;
    }
#ifdef _WIN32
    ClosePrimeSocket(prime_socket_);
    prime_socket_ = INVALID_SOCKET;
#endif
    primed_run_ = true;
    model_->SetBusy("");
    LOG_INFO(Frontend, "jstars launcher: firewall prompt {}; linked relaunch",
             prime_.Answered() ? "answered" : "not answered in 30 s");
    if (!prime_handoff_) {
        return;
    }
    const JStars::Online::Lobby::Handoff h = *prime_handoff_;
    prime_handoff_.reset();
    using Role = Session::NetplayProfile::Role;
    StartGame(h.host ? Role::Host : Role::Join, &h);
}

void App::OnGameExit(int code) {
    {
        // the linked game's save copy goes with it (a lobby relaunch rebuilds it from the stash in StartGame)
        std::error_code ec;
        fs::remove_all(user_ / "jstars" / "session_save", ec);
    }
    session_.ended = Session::Clock::now();
    session_.exit_code = code;
    const int logs = Session::CollectLogs(Common::FS::GetUserPath(Common::FS::PathType::LogDir),
                                          session_dir_, session_since_);
    WriteTextAtomic(session_dir_ / "session.json", Session::InfoJson(session_));
    Session::Prune(user_ / "jstars" / "sessions", model_->GetSettings().keep_sessions);
    LOG_INFO(Frontend, "jstars launcher: game ended, exit {} ({} log files kept)",
             Session::ExitHex(session_.exit_code), logs);
    // a fresh hand-off of this launch counts whatever the exit code (a crash in shutdown, or ended by PID above)
    if (!stop_requested_ && TakeLobbyHandoff()) {
        return; // the next game of the lobby session is starting
    }
    SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    OpenPads();
    SDL_ShowWindow(window_);
    SDL_RaiseWindow(window_);
    const bool stopped = stop_requested_;
    stop_requested_ = false;
    watching_ = false;
    if (!session_.netplay.empty()) {
        // the whole log of this game (collected into the session folder) has the last word
        if (const auto text = ReadText(session_dir_ / "shad_log.txt")) {
            MergeLog(link_, Session::ScanNetplayLog(*text));
        }
        const std::string why = Firewall::WithBlockHint(
            Session::NetplayEndText(link_, Mode::Name(model_->GetSettings().mode)),
            link_blocked_ || Firewall::QueryWithin(exe_, 1500).blocked);
        link_blocked_ = false;
        LOG_INFO(Frontend, "jstars launcher: online session ended (linked {}, reason given {})",
                 link_.linked, !why.empty());
        model_->SetLink(link_);
        model_->NetplayEnded(why, stopped);
    }
    if (!stopped) {
        std::string cause;
        if (session_.Crashed() && session_.ended - session_.started <= Session::kEarlyCrash) {
            // a crash at start-up: the graphics driver is the usual cause (the log, then the PC check)
            const std::string log = ReadText(session_dir_ / "shad_log.txt").value_or(std::string());
            const bool vk_ok = Session::VulkanStartFailure(log) || CheckVulkan().ok;
            cause = Session::CrashCause(session_, log, vk_ok);
            LOG_INFO(Frontend, "jstars launcher: early crash, vulkan in log {}, cause given {}",
                     Session::VulkanStartFailure(log), !cause.empty());
        }
        model_->GameEnded(session_.Crashed(), Session::ExitHex(session_.exit_code), cause);
    }
}

void App::StartBundle() {
    const fs::path script = root_ / "tools" / "bundle" / "New-SupportBundle.ps1";
    if (!Exists(script)) {
        model_->BundleMade("", "The bundle tool is missing from this folder. Unzip the whole "
                               "download again.");
        return;
    }
    if (bundle_thread_.joinable()) {
        return;
    }
    model_->SetBusy("Making a support bundle...");
    bundle_thread_ = std::thread([this, script] {
        const std::string s = Utf8(script), r = Utf8(root_);
        const char* args[] = {"powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
                              s.c_str(),    "-Root",      r.c_str(),          nullptr};
        BundleResult out;
        SDL_Process* p = SDL_CreateProcess(args, true);
        if (p == nullptr) {
            out.error = std::string("The bundle tool could not start: ") + SDL_GetError();
        } else {
            SDL_CloseIO(SDL_GetProcessInput(p));
            size_t n = 0;
            int code = -1;
            void* data = SDL_ReadProcess(p, &n, &code);
            std::string text;
            if (data != nullptr) {
                text.assign(static_cast<const char*>(data), n);
                SDL_free(data);
            }
            SDL_DestroyProcess(p);
            out.path = Session::BundlePathFromOutput(text);
            if (out.path.empty()) {
                out.error = code == 0 ? "The bundle tool did not say where it saved the bundle."
                                      : "The bundle tool stopped with code " + std::to_string(code) +
                                            ".";
            }
        }
        bundle_result_ = std::move(out);
        bundle_done_.store(true);
    });
}

void App::RebuildArt() {
    if (art_env_) {
        model_->Notice("The art folder is set by JSTARS_ART_DIR; rebuild it there.");
        return;
    }
    std::error_code ec;
    fs::remove(art_dir_ / "manifest.json", ec);
    model_->SetArtBuilt(false);
    Save();
    // The art is built once per process: start a fresh launcher to build it again.
    const std::string exe = Utf8(exe_);
    const char* args[] = {exe.c_str(), "--launcher", nullptr};
    if (SDL_Process* p = SDL_CreateProcess(args, false)) {
        SDL_DestroyProcess(p); // does not stop it
        quit_ = true;
    } else {
        model_->Notice("The menu art is rebuilt the next time the launcher starts.");
    }
}

int App::Run(const char* argv0, bool lobby) {
    // its own log file: the game, a second process, writes shadps4.log and the game's log
    Common::Log::Switch("jstars_launcher.log", false);
    LoadState(argv0);
    {
        namespace LB = JStars::Online::Lobby;
        const char* autostart = std::getenv(LB::kEnvLauncherAutostart);
        lobby = lobby || (autostart != nullptr && std::string_view(autostart) == "lobby");
        ap_.cfg = LB::autopilot_config([](const char* k) -> const char* {
            const char* v = std::getenv(k);
            return v != nullptr && *v != '\0' ? v : nullptr;
        });
        if (Autopilot() && !lobby) {
            LOG_WARNING(Frontend, "jstars lobby autopilot: {} is set but the launcher was not started with --lobby; off",
                        LB::kEnvAutopilot);
            ap_.cfg = {};
        }
        if (Autopilot()) {
            if (const char* v = std::getenv(LB::kEnvAutopilotLinkScript); v != nullptr && *v != '\0') {
                ap_.link_script = v;
            }
            if (const char* v = std::getenv(LB::kEnvAutopilotLeaveS); v != nullptr && *v != '\0') {
                ap_.leave_s = std::clamp(std::atoi(v), 0, 600);
            }
            LOG_WARNING(Frontend,
                        "jstars lobby autopilot: TEST ONLY autopilot on: {} , folder {}, rematch {}, linked host leaves "
                        "after {} s, link pad script {}",
                        LB::ap_role_key(ap_.cfg.role), ap_.cfg.dir, ap_.cfg.rematch ? "yes" : "no", ap_.leave_s,
                        ap_.link_script.empty() ? "none" : ap_.link_script);
        }
        lobby_start_ = lobby;
    }
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        LOG_ERROR(Frontend, "jstars launcher: SDL could not start: {}", SDL_GetError());
        return 1;
    }
    window_ = SDL_CreateWindow("J-Stars Victory VS+", 1280, 720,
                               SDL_WINDOW_RESIZABLE |
                                   (EmulatorSettings.IsFullScreen() ? SDL_WINDOW_FULLSCREEN : 0));
    if (window_ == nullptr) {
        LOG_ERROR(Frontend, "jstars launcher: no window: {}", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    Frontend::SetDefaultWindowIcon(window_);
    renderer_ = SDL_CreateRenderer(window_, nullptr);
    if (renderer_ == nullptr) {
        LOG_ERROR(Frontend, "jstars launcher: no renderer: {}", SDL_GetError());
        SDL_DestroyWindow(window_);
        SDL_Quit();
        return 1;
    }
    SDL_SetRenderVSync(renderer_, 1);
    SDL_SetWindowMinimumSize(window_, 960, 540); // the main page's smallest layout (launcher_art_test)
    // the game's window opens on the primary screen: its desktop size bounds the Resolution row
    if (const SDL_DisplayMode* dm = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay()); dm != nullptr) {
        model_->SetScreen(Display::Size{static_cast<std::uint32_t>(dm->w), static_cast<std::uint32_t>(dm->h)});
    }
    g_renderer = renderer_;
    OpenPads();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 1;
    io.FontDefault = ImGui::FontStack::AddPrimaryUiFont(
        io.Fonts, 64.0f, EmulatorSettings.GetConsoleLanguage(), cfg, false);
    ImGui_ImplSDL3_InitForSDLRenderer(window_, renderer_);
    ImGui_ImplSDLRenderer3_Init(renderer_);
    Art::SetImageLoader(LoadSdlImage);
    Art::SetPixelUploader(UploadSdlImage);
    Art::SetLauncherArt(true);
    ClearStaleHandoffs();
    if (lobby_start_) {
        StartLobby();
    }

    while (!quit_) {
        if (game_ != nullptr && !watching_) {
            WaitForGame();
            continue;
        }
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            ImGui_ImplSDL3_ProcessEvent(&e);
            OnEvent(e);
        }
        if (game_ != nullptr) {
            WatchGame();
        }
        if (const bool typing = model_->Typing(); typing != text_input_) {
            text_input_ = typing;
            if (typing) {
                SDL_StartTextInput(window_);
            } else {
                SDL_StopTextInput(window_);
            }
        }
        PollFirewallPrime();
        PollJobs();
        EnsureArt();
        Art::Pump();
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        Paint();
        ImGui::Render();
        SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
        SDL_RenderClear(renderer_);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer_);
        SDL_RenderPresent(renderer_);
    }

    if (bundle_thread_.joinable()) {
        bundle_thread_.join();
    }
    if (check_.valid()) {
        check_.wait();
    }
    if (doctor_.valid()) {
        doctor_.wait();
    }
    if (firewall_check_.valid()) {
        firewall_check_.wait();
    }
    if (firewall_add_.valid()) {
        firewall_add_.wait();
    }
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    for (SDL_Texture* t : g_textures) {
        SDL_DestroyTexture(t);
    }
    g_textures.clear();
    ClosePads();
    SDL_DestroyRenderer(renderer_);
    g_renderer = nullptr;
    SDL_DestroyWindow(window_);
    SDL_Quit();
    LOG_INFO(Frontend, "jstars launcher: closed");
    return 0;
}

} // namespace

bool EnvRequested() {
    const char* v = std::getenv("JSTARS_LAUNCHER");
    return v != nullptr && std::strcmp(v, "1") == 0;
}

int Run(const char* argv0, bool lobby) {
    App app;
    return app.Run(argv0, lobby);
}

} // namespace JStars::Launcher
