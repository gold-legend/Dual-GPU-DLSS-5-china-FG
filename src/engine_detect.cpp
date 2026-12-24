// Engine recognition: see engine_detect.hpp.
//
// What UE4/UE5 share at the point where ReShade hands us the real swapchain:
//   - the top-level game window is registered as "UnrealWindow";
//   - the executable follows the "-Win64-Shipping.exe" (or -Test/-Debug)
//     naming convention of Unreal's UBT;
//   - a monolithic game module may be loaded as "<exe stem>Base.dll";
//   - for UE5 titles ReShade is commonly injected as a local d3d12.dll
//     proxy (UE4 titles commonly use dxgi.dll). The proxy is recorded as a
//     diagnostic signal, not as proof of engine version.
//
// The version distinction (UE4 vs UE5) is deliberately not guessed here:
// both expose the same window class and naming convention. If a future
// tweak needs an exact engine major version, it should come from a positive
// marker rather than from the proxy DLL name.
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>

#include "engine_detect.hpp"
#include "diag.hpp"

namespace mgpu::engine
{
namespace
{
std::mutex g_mu;
bool g_done = false;

bool g_unreal = false;
char g_name[24] = "Unknown";
char g_conf[16] = "none";
char g_proxy[32] = "none";
char g_cls[64] = "";
char g_exe[128] = "";
char g_mod[128] = "";

void w_to_ascii(const wchar_t *src, char *dst, size_t dst_n)
{
    if (dst == nullptr || dst_n == 0) return;
    if (src == nullptr) { dst[0] = '\0'; return; }
    size_t i = 0;
    for (; i + 1 < dst_n && src[i] != L'\0'; ++i)
        dst[i] = (src[i] >= 0x20 && src[i] < 0x7f) ? (char)src[i] : '?';
    dst[i] = '\0';
}

void ascii_lower(char *s)
{
    if (s == nullptr) return;
    for (; *s; ++s)
        if (*s >= 'A' && *s <= 'Z') *s = (char)(*s - 'A' + 'a');
}

bool ends_with(const char *s, const char *tail)
{
    if (s == nullptr || tail == nullptr) return false;
    const size_t n = std::strlen(s), m = std::strlen(tail);
    return n >= m && std::strcmp(s + n - m, tail) == 0;
}

bool has_ue_exe_suffix(const char *lower_exe)
{
    static const char *kSuffix[] = {
        "-win64-shipping.exe", "-win32-shipping.exe",
        "-win64-test.exe",     "-win32-test.exe",
        "-win64-debug.exe",    "-win32-debug.exe",
        "-win64-development.exe"
    };
    for (const char *s : kSuffix)
        if (ends_with(lower_exe, s)) return true;
    return false;
}

bool path_in_dir(const wchar_t *path, const wchar_t *dir, size_t dir_len)
{
    if (path == nullptr || dir == nullptr || dir_len == 0) return false;
    return _wcsnicmp(path, dir, dir_len) == 0;
}

// Which of the two usual proxy names is loaded from the game folder?
void detect_proxy(const wchar_t *game_dir, size_t game_dir_len)
{
    static const wchar_t *kNames[] = { L"d3d12.dll", L"dxgi.dll" };
    for (const wchar_t *n : kNames)
    {
        HMODULE m = GetModuleHandleW(n);
        if (m == nullptr) continue;
        wchar_t p[MAX_PATH] = {};
        if (GetModuleFileNameW(m, p, MAX_PATH) == 0) continue;
        if (path_in_dir(p, game_dir, game_dir_len))
        {
            w_to_ascii(n, g_proxy, sizeof g_proxy);
            return;
        }
    }
}
}   // namespace

void detect_once(void *hwnd)
{
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_done) return;
    g_done = true;

    wchar_t exe_path[MAX_PATH] = {};
    const DWORD en = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    wchar_t *base = exe_path;
    if (en != 0)
    {
        if (wchar_t *cut = wcsrchr(exe_path, L'\\')) base = cut + 1;
    }
    w_to_ascii(base, g_exe, sizeof g_exe);

    // Game window class. The swap-chain HWND is the reliable source; only
    // fall back to a class lookup when the caller had no HWND.
    wchar_t cls_w[64] = {};
    HWND hw = static_cast<HWND>(hwnd);
    if (hw == nullptr || !IsWindow(hw))
        hw = FindWindowW(L"UnrealWindow", nullptr);
    if (hw != nullptr) GetClassNameW(hw, cls_w, 64);
    w_to_ascii(cls_w, g_cls, sizeof g_cls);
    const bool window_unreal = (_wcsicmp(cls_w, L"UnrealWindow") == 0);

    char exe_lower[sizeof g_exe];
    std::memcpy(exe_lower, g_exe, sizeof g_exe);
    ascii_lower(exe_lower);
    const bool exe_unreal = has_ue_exe_suffix(exe_lower);

    // Monolithic UE builds commonly load <stem>Base.dll beside the exe.
    bool module_unreal = false;
    if (base[0] != L'\0')
    {
        wchar_t mod_w[MAX_PATH] = {};
        wcsncpy_s(mod_w, base, _TRUNCATE);
        wchar_t *dot = wcsrchr(mod_w, L'.');
        if (dot != nullptr) *dot = L'\0';
        if (wcslen(mod_w) + 9 < MAX_PATH) wcscat_s(mod_w, L"Base.dll");
        if (GetModuleHandleW(mod_w) != nullptr)
        {
            module_unreal = true;
            w_to_ascii(mod_w, g_mod, sizeof g_mod);
        }
    }

    // Directory holding the game exe (the proxy lives beside it).
    wchar_t game_dir[MAX_PATH] = {};
    size_t game_dir_len = 0;
    if (en != 0)
    {
        wcsncpy_s(game_dir, exe_path, _TRUNCATE);
        if (wchar_t *cut = wcsrchr(game_dir, L'\\'))
        {
            cut[1] = L'\0';
            game_dir_len = wcslen(game_dir);
            detect_proxy(game_dir, game_dir_len);
        }
    }

    const bool high = (window_unreal && (exe_unreal || module_unreal))
                   || (exe_unreal && module_unreal);
    const bool medium = window_unreal || exe_unreal || module_unreal;
    g_unreal = high || medium;
    std::snprintf(g_name, sizeof g_name, "%s", g_unreal ? "UnrealEngine" : "Unknown");
    std::snprintf(g_conf, sizeof g_conf, "%s", high ? "high" : (medium ? "medium" : "none"));

    char signals[192] = {};
    auto add = [&signals](const char *s)
    {
        if (s == nullptr || *s == '\0') return;
        strncat_s(signals, sizeof signals, s, _TRUNCATE);
    };
    if (exe_unreal)    add("exe-shipping;");
    if (window_unreal) add("window-UnrealWindow;");
    if (module_unreal) add("module-Base.dll;");
    if (std::strcmp(g_proxy, "none") != 0) add("proxy-in-game-folder;");
    size_t sig_n = std::strlen(signals);
    if (sig_n > 0 && signals[sig_n - 1] == ';') signals[sig_n - 1] = '\0';
    if (signals[0] == '\0') std::snprintf(signals, sizeof signals, "none");

    char line[768];
    if (g_unreal)
        std::snprintf(line, sizeof line,
            "[MGPU][ENGINE] engine=UnrealEngine confidence=%s exe=\"%s\" window_class=\"%s\" "
            "module=\"%s\" reshade_proxy=\"%s\" signals=%s. Recognition only: no config or render path changed. "
            "UE4/UE5 share UnrealWindow and UBT shipping naming; engine major version is not guessed.",
            g_conf, g_exe, g_cls[0] ? g_cls : "none", g_mod[0] ? g_mod : "none",
            g_proxy, signals);
    else
        std::snprintf(line, sizeof line,
            "[MGPU][ENGINE] engine=Unknown confidence=none exe=\"%s\" window_class=\"%s\" "
            "reshade_proxy=\"%s\" signals=%s. No Unreal Engine signature observed; recognition only.",
            g_exe, g_cls[0] ? g_cls : "none", g_proxy, signals);
    mgpu::diag::info(line);
}

bool is_unreal()
{
    std::lock_guard<std::mutex> lock(g_mu);
    return g_unreal;
}

const char *name()
{
    std::lock_guard<std::mutex> lock(g_mu);
    return g_name;
}

const char *confidence()
{
    std::lock_guard<std::mutex> lock(g_mu);
    return g_conf;
}

const char *proxy()
{
    std::lock_guard<std::mutex> lock(g_mu);
    return g_proxy;
}

const char *window_class()
{
    std::lock_guard<std::mutex> lock(g_mu);
    return g_cls;
}
}   // namespace mgpu::engine