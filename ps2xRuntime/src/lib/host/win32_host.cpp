#include "host/win32_host.h"
#include "host/gamepad_input.h"
#include "host/input_mapping.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>
#include <tlhelp32.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_5.h>
#include <xaudio2.h>
#include "../audio/mix_limiter.h"
#include <Xinput.h>
#include <shlobj.h>
#include <shellapi.h>
#include <libchdr/chd.h>
#include <wrl/client.h>

#include <algorithm>
#include <memory>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <array>
#include <unordered_map>

extern std::atomic<double> g_hitchLastFlip; // ps2_runtime.cpp (PS2X_HITCH_LOG): host time of the last flip

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "xaudio2.lib")
#pragma comment(lib, "xinput.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

using Microsoft::WRL::ComPtr;

uint64_t ps2Vif1KickCount(); // ps2_memory.cpp: game frames (VIF1 frame kicks) so far

// Crash report: an unhandled exception prints the faulting thread's stack as module+offset (x64 unwind
// data, no PDB needed) to stdout; tools/crashsym.py resolves the offsets with ps2EntryRunner.map.
static LONG WINAPI ps2xCrashFilter(EXCEPTION_POINTERS *ep)
{
    CONTEXT c = *ep->ContextRecord;
    std::printf("[crash] code=0x%08lx addr=%p thread=%lu\n", ep->ExceptionRecord->ExceptionCode,
                ep->ExceptionRecord->ExceptionAddress, GetCurrentThreadId());
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        std::printf("[crash] %s address 0x%llx\n", ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                    static_cast<unsigned long long>(ep->ExceptionRecord->ExceptionInformation[1]));
    for (int i = 0; i < 48 && c.Rip; ++i)
    {
        HMODULE mod = nullptr;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(c.Rip), &mod))
            GetModuleFileNameA(mod, name, MAX_PATH);
        const char *base = std::strrchr(name, '\\');
        std::printf("[crash]   #%02d %s+0x%llx\n", i, base ? base + 1 : name,
                    static_cast<unsigned long long>(c.Rip - reinterpret_cast<DWORD64>(mod)));
        DWORD64 imageBase = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(c.Rip, &imageBase, nullptr);
        if (!fn)
        {
            c.Rip = *reinterpret_cast<DWORD64 *>(c.Rsp); // leaf function
            c.Rsp += 8;
            continue;
        }
        void *handlerData = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, c.Rip, fn, &c, &handlerData, &establisher, nullptr);
    }
    std::fflush(stdout);
    return EXCEPTION_CONTINUE_SEARCH;
}

namespace reports // reports.cpp
{
    void openWindow();
    void openSessionLog();
    void flushLog();
}

namespace modmenu // mod_menu.cpp
{
    void filterInput(ps2host::PadState *pads, int count, bool hotkeyDown);
    bool panel(uint32_t outH, const uint32_t *&px, uint32_t &w, uint32_t &h, bool &changed);
    bool credit(uint32_t outH, const uint32_t *&px, uint32_t &w, uint32_t &h, bool &changed);
}

namespace ps2host
{
    constexpr int kAutoAnchorHits = 32;
    // Anchored auto-input: the dispatcher stamps g_autoAnchorAt when the guest first calls g_autoAnchorPc.
    uint32_t g_autoAnchorPc = 0;
    int g_autoAnchorCount = 1;          // PS2X_AUTOINPUT_ANCHOR=<hex pc>[:<n>] = default call index for "@t"
    std::atomic<double> g_autoAnchorAt[kAutoAnchorHits]; // time of the 1st..32nd call of the anchor pc
    uint32_t g_autoWatchPc[8] = {};     // PS2X_AUTOINPUT_WATCH=<hex pc>,... : log call times (finding anchors)
    int g_autoWatchN = 0;
    namespace
    {
        HostConfig g_config;
        bool g_background = false;      // PS2X_BACKGROUND: hidden, never activated (automated tests)
        std::string g_shotDir;          // PS2X_SCREENSHOT_DIR: periodic back-buffer dumps
        double g_shotInterval = 5.0;    // PS2X_SCREENSHOT_SEC
        double g_nextShot = 0.0;
        int g_shotIndex = 0;
        struct AutoPress { double t, until; uint16_t button; int anchorHit; int pad; }; // anchorHit 0 = absolute time
        std::vector<AutoPress> g_autoPress; // PS2X_AUTOINPUT="12:START,@0.5:RIGHT,@3+1.0:CROSS" ('@[n+]t' = t s after anchor call n)
        HWND g_hwnd = nullptr;
        std::atomic<bool> g_quit{false};
        bool g_ready = false;

        ComPtr<ID3D11Device> g_device;
        ComPtr<ID3D11DeviceContext> g_ctx;
        ComPtr<IDXGISwapChain1> g_swap;
        HANDLE g_frameWaitable = nullptr;
        ComPtr<ID3D11RenderTargetView> g_backRtv;
        // Player 2's window (split_windows.cpp): created hidden with the main one, shown while a two-player match
        // is split into windows. Its swap chain has no frame-latency waitable (the main window paces the frames).
        HWND g_hwnd2 = nullptr;
        ComPtr<IDXGISwapChain1> g_swap2;
        ComPtr<ID3D11RenderTargetView> g_backRtv2;
        std::atomic<bool> g_window2Shown{false};
        ComPtr<ID3D11VertexShader> g_blitVs;
        ComPtr<ID3D11PixelShader> g_blitPs;
        ComPtr<ID3D11SamplerState> g_linearSampler;
        ComPtr<ID3D11Buffer> g_blitCb;
        ComPtr<ID3D11Texture2D> g_uploadTex;
        ComPtr<ID3D11ShaderResourceView> g_uploadSrv;
        uint32_t g_uploadW = 0, g_uploadH = 0;
        std::recursive_mutex g_d3dMutex;
        std::atomic<uint64_t> g_d3dEpoch{1}; // bumped whenever the host changes immediate-context state

        ComPtr<IXAudio2> g_xaudio;
        IXAudio2MasteringVoice *g_master = nullptr;
        ps2audio::MixLimiter *g_mixLimiter = nullptr; // on g_master: master volume and peak limiter
        std::recursive_mutex g_audioMutex;
        std::vector<std::function<void()>> g_audioResetListeners;
        std::atomic<bool> g_audioLost{false}; // XAudio2 critical error (device removed); rebuilt in pumpMessages
        double g_nextAudioRetry = 0.0;          // no device: look for one again at this time

        // XAudio2 reports a lost device (headset unplugged, driver reset) as a critical error on its own thread;
        // the engine is unusable from then on and has to be recreated.
        struct AudioEngineCallback final : IXAudio2EngineCallback
        {
            void STDMETHODCALLTYPE OnProcessingPassStart() override {}
            void STDMETHODCALLTYPE OnProcessingPassEnd() override {}
            void STDMETHODCALLTYPE OnCriticalError(HRESULT) override { g_audioLost.store(true); }
        } g_audioEngineCallback;

        std::mutex g_inputMutex;
        // [Controls] keyboard bindings: keys per PS2 button, indexed by the button's bit (input::kButtonNames).
        std::array<std::vector<int>, 16> g_keyBindings;
        bool g_keyBindingsLoaded = false;
        bool g_keys[256]{};
        bool g_keyBound[256]{}; // a key or mouse button some PS2 button is bound to (or W / A / S / D)
        // Button prompts for the keyboard (gs/key_caps.cpp): 1 while the keyboard and mouse were used last, 0 while a
        // controller was; -1 until the first input poll decides. PS2X_KEY_PROMPTS=1 / 0 forces one or the other.
        std::atomic<int> g_keyPrompts{-1};
        // Mouse wheel notches still to press (up, down), as short presses with a gap between them.
        int g_wheelPending[2]{};
        double g_wheelHeldUntil[2]{}, g_wheelFreeAt[2]{};

        void loadKeyBindings(const char *iniPath)
        {
            std::memset(g_keyBound, 0, sizeof(g_keyBound));
            for (const int vk : {'W', 'A', 'S', 'D'})
                g_keyBound[vk] = true;
            for (size_t bit = 0; bit < g_keyBindings.size(); ++bit)
            {
                const char *button = input::kButtonNames[bit].name;
                const char *fallback = "";
                for (const auto &[name, keys] : input::kDefaultKeys)
                    if (std::string_view(name) == button)
                        fallback = keys;
                char value[128] = {};
                if (iniPath)
                    GetPrivateProfileStringA("Controls", button, fallback, value, sizeof(value), iniPath);
                else
                    std::snprintf(value, sizeof(value), "%s", fallback);
                std::vector<std::string> unknown;
                g_keyBindings[bit] = input::parseKeyList(value, &unknown);
                for (const std::string &u : unknown)
                    std::fprintf(stderr, "[host] [Controls] %s: unknown key \"%s\" (ignored)\n", button, u.c_str());
                for (const int vk : g_keyBindings[bit])
                    if (vk > 0 && vk < 256)
                        g_keyBound[vk] = true;
            }
            g_keyBindingsLoaded = true;
        }

        // A key or mouse button went down or up (WM_KEYDOWN / WM_LBUTTONDOWN ...), under g_inputMutex. A bound one
        // pressed switches the prompts to the keyboard's.
        void setKey(int vk, bool down)
        {
            if (vk <= 0 || vk >= 256)
                return;
            if (down && !g_keys[vk] && g_keyBound[vk])
                g_keyPrompts.store(1, std::memory_order_relaxed);
            g_keys[vk] = down;
        }

        // Shift, Ctrl and Alt arrive as VK_SHIFT / VK_CONTROL / VK_MENU: also set the left or right one (bindings to
        // RShift, LCtrl ...), and keep the plain one down while either side is.
        void setModifierKey(WPARAM wp, LPARAM lp, bool down)
        {
            const UINT scan = (static_cast<UINT>(lp) >> 16) & 0xFFu;
            const bool extended = (lp & (1 << 24)) != 0;
            int left = 0, right = 0;
            if (wp == VK_SHIFT)
            {
                left = VK_LSHIFT;
                right = VK_RSHIFT;
                const int side = static_cast<int>(MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX));
                setKey(side == VK_RSHIFT ? VK_RSHIFT : VK_LSHIFT, down);
            }
            else
            {
                left = wp == VK_CONTROL ? VK_LCONTROL : VK_LMENU;
                right = wp == VK_CONTROL ? VK_RCONTROL : VK_RMENU;
                setKey(extended ? right : left, down);
            }
            setKey(static_cast<int>(wp), down || g_keys[left] || g_keys[right]);
        }
        PadState g_pads[kMaxPads];

        LARGE_INTEGER g_qpcFreq{};
        LARGE_INTEGER g_qpcStart{};
        double g_nextFrameTime = 0.0;
        double g_lastFrameMs = 0.0;
        double g_lastPresentTime = 0.0;

        // FPS counter: on-screen box (F1 toggles, ShowFPS in [Display]) and the window title.
        bool g_showFps = true;
        std::filesystem::path g_configPath; // settings file in use (loadConfig)
        // Swap chain created with ALLOW_TEARING: with VSync off, presents go out at once (variable refresh /
        // G-Sync / FreeSync displays follow the game's frame rate instead of tearing at a fixed one).
        bool g_tearingSupported = false;
        double g_displayHz = 60.0;

        UINT swapChainFlags()
        {
            return DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                   (g_tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);
        }
        UINT swapChain2Flags() { return g_tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u; }
        std::wstring g_baseTitle;
        std::atomic<int> g_titleFps{-1}, g_titleGameFps{-1};
        int g_shownTitleFps = -2, g_shownTitleGameFps = -2;
        bool g_shownTitleSplit = false;
        double g_fpsWindowStart = 0.0;
        uint32_t g_fpsPresents = 0;
        uint64_t g_fpsKickStart = 0;
        double g_presentFps = 0.0, g_gameFps = 0.0;
        ComPtr<ID3D11Texture2D> g_fpsTex;
        ComPtr<ID3D11ShaderResourceView> g_fpsSrv;
        ComPtr<ID3D11SamplerState> g_pointSampler;

        const char *kBlitShader = R"(
cbuffer Blit : register(b0) { float4 uvRect; };
Texture2D tex : register(t0);
SamplerState samp : register(s0);
struct VsOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VsOut vs_main(uint id : SV_VertexID)
{
    VsOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = uvRect.xy + p * uvRect.zw;
    return o;
}
float4 ps_main(VsOut i) : SV_Target
{
    float4 c = tex.Sample(samp, i.uv);
    return float4(c.rgb, 1.0);
}
)";

        std::wstring widen(const char *s)
        {
            if (!s)
                return L"";
            int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
            std::wstring w(static_cast<size_t>(std::max(0, n - 1)), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
            return w;
        }

        constexpr UINT kMsgSetFullscreen = WM_APP + 1; // wParam: fullscreen on/off (setSetting)

        void applyFullscreen(HWND hwnd, bool fullscreen)
        {
            g_config.fullscreen = fullscreen;
            LONG style = fullscreen ? (WS_POPUP | WS_VISIBLE) : (WS_OVERLAPPEDWINDOW | WS_VISIBLE);
            SetWindowLongPtrW(hwnd, GWL_STYLE, style);
            if (fullscreen)
            {
                MONITORINFO mi{sizeof(mi)};
                GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
                SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                             mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                             SWP_FRAMECHANGED);
            }
            else
            {
                RECT r{0, 0, (LONG)g_config.width, (LONG)g_config.height};
                AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
                SetWindowPos(hwnd, HWND_TOP, 64, 64, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED);
            }
        }

        constexpr UINT kMsgSplitWindows = WM_APP + 2; // wParam: player 2's window opens (1) / closes (0)
        RECT g_preSplitRect{};          // the main window before the split moved it
        bool g_preSplitFullscreen = false;
        bool g_splitMovedMain = false;

        // Player 2's window: fullscreen on another monitor when the game runs fullscreen and there is one; else
        // both players windowed side by side (the main window shrunk to half the monitor's width when needed), put
        // back as it was when the split ends. Never takes the focus.
        void applySplitWindows(bool show)
        {
            if (!show)
            {
                ShowWindow(g_hwnd2, SW_HIDE);
                if (g_splitMovedMain)
                {
                    g_splitMovedMain = false;
                    if (g_preSplitFullscreen)
                        applyFullscreen(g_hwnd, true);
                    else
                        SetWindowPos(g_hwnd, nullptr, g_preSplitRect.left, g_preSplitRect.top,
                                     g_preSplitRect.right - g_preSplitRect.left, g_preSplitRect.bottom - g_preSplitRect.top,
                                     SWP_NOZORDER | SWP_NOACTIVATE);
                }
                return;
            }
            const HMONITOR mon1 = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST);
            struct Find { HMONITOR skip, other; } find{mon1, nullptr};
            EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM lp) -> BOOL
            {
                auto *f = reinterpret_cast<Find *>(lp);
                if (m != f->skip && !f->other)
                    f->other = m;
                return TRUE;
            }, reinterpret_cast<LPARAM>(&find));
            MONITORINFO mi{sizeof(mi)};
            if (g_config.fullscreen && find.other && GetMonitorInfoW(find.other, &mi))
            {
                SetWindowLongPtrW(g_hwnd2, GWL_STYLE, WS_POPUP);
                SetWindowPos(g_hwnd2, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                             mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOACTIVATE | SWP_FRAMECHANGED);
                ShowWindow(g_hwnd2, SW_SHOWNOACTIVATE);
                return;
            }
            GetWindowRect(g_hwnd, &g_preSplitRect);
            g_preSplitFullscreen = g_config.fullscreen;
            if (g_config.fullscreen)
                applyFullscreen(g_hwnd, false);
            RECT r1{};
            GetWindowRect(g_hwnd, &r1);
            GetMonitorInfoW(mon1, &mi);
            const RECT &work = mi.rcWork;
            LONG w = r1.right - r1.left, h = r1.bottom - r1.top;
            if (2 * w > work.right - work.left)
            {
                h = h * ((work.right - work.left) / 2) / std::max<LONG>(1, w);
                w = (work.right - work.left) / 2;
            }
            LONG x = std::clamp<LONG>(r1.left, work.left, std::max(work.left, work.right - 2 * w));
            LONG y = std::clamp<LONG>(r1.top, work.top, std::max(work.top, work.bottom - h));
            g_splitMovedMain = true;
            SetWindowPos(g_hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
            SetWindowLongPtrW(g_hwnd2, GWL_STYLE, WS_OVERLAPPEDWINDOW);
            SetWindowPos(g_hwnd2, HWND_TOP, x + w, y, w, h, SWP_NOACTIVATE | SWP_FRAMECHANGED);
            ShowWindow(g_hwnd2, SW_SHOWNOACTIVATE);
        }

        LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
        {
            switch (msg)
            {
            case kMsgSplitWindows:
                if (g_hwnd2)
                    applySplitWindows(wp != 0);
                return 0;
            case WM_CLOSE: // either window (player 2's too) closes the game
                g_quit.store(true);
                return 0;
            case WM_DESTROY:
                g_quit.store(true);
                PostQuitMessage(0);
                return 0;
            case kMsgSetFullscreen:
                applyFullscreen(hwnd, wp != 0);
                return 0;
            case WM_KEYDOWN:
            case WM_SYSKEYDOWN:
                if (wp < 256)
                {
                    std::lock_guard lock(g_inputMutex);
                    if (wp == VK_SHIFT || wp == VK_CONTROL || wp == VK_MENU)
                        setModifierKey(wp, lp, true);
                    else
                        setKey(static_cast<int>(wp), true);
                }
                if (wp == VK_F3 && !(lp & (1 << 30)))
                    reports::openWindow();
                if (wp == VK_F1 && !(lp & (1 << 30)))
                    g_showFps = !g_showFps;
                if (wp == VK_RETURN && (lp & (1 << 29)) && hwnd == g_hwnd)
                {
                    // Alt+Enter toggles borderless fullscreen.
                    applyFullscreen(hwnd, !g_config.fullscreen);
                    return 0;
                }
                break;
            case WM_KEYUP:
            case WM_SYSKEYUP:
                if (wp < 256)
                {
                    std::lock_guard lock(g_inputMutex);
                    if (wp == VK_SHIFT || wp == VK_CONTROL || wp == VK_MENU)
                        setModifierKey(wp, lp, false);
                    else
                        setKey(static_cast<int>(wp), false);
                    // Alt or F10 bound to a button: releasing it must not open the window menu (which would take
                    // the next key presses).
                    if (msg == WM_SYSKEYUP && ((wp == VK_MENU && (g_keyBound[VK_MENU] || g_keyBound[VK_LMENU] ||
                                                                   g_keyBound[VK_RMENU])) ||
                                               (wp == VK_F10 && g_keyBound[VK_F10])))
                        return 0;
                }
                break;
            // Mouse buttons and the wheel, for [Controls] bindings to them ("Mouse Left", "Wheel Up" ...). The
            // window keeps the mouse while a button is down, so a release outside it still arrives.
            case WM_LBUTTONDOWN:
            case WM_RBUTTONDOWN:
            case WM_MBUTTONDOWN:
            case WM_XBUTTONDOWN:
            case WM_LBUTTONUP:
            case WM_RBUTTONUP:
            case WM_MBUTTONUP:
            case WM_XBUTTONUP:
            {
                const bool down = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN;
                const int vk = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP)   ? VK_LBUTTON
                               : (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) ? VK_RBUTTON
                               : (msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) ? VK_MBUTTON
                               : (GET_XBUTTON_WPARAM(wp) == XBUTTON2)           ? VK_XBUTTON2
                                                                                : VK_XBUTTON1;
                {
                    std::lock_guard lock(g_inputMutex);
                    setKey(vk, down);
                }
                if (down)
                    SetCapture(hwnd);
                else if (!(wp & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2)))
                    ReleaseCapture();
                if (msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP)
                    return TRUE;
                break;
            }
            case WM_MOUSEWHEEL:
            {
                static int s_wheelRest = 0; // part of a notch (high-resolution wheels)
                s_wheelRest += GET_WHEEL_DELTA_WPARAM(wp);
                const int notches = s_wheelRest / WHEEL_DELTA;
                s_wheelRest -= notches * WHEEL_DELTA;
                if (notches != 0)
                {
                    std::lock_guard lock(g_inputMutex);
                    const int dir = notches > 0 ? 0 : 1;
                    g_wheelPending[dir] = std::min(4, g_wheelPending[dir] + std::abs(notches));
                    if (g_keyBound[dir == 0 ? input::kVkWheelUp : input::kVkWheelDown])
                        g_keyPrompts.store(1, std::memory_order_relaxed);
                }
                return 0;
            }
            case WM_CAPTURECHANGED:
            case WM_KILLFOCUS:
            {
                std::lock_guard lock(g_inputMutex);
                if (msg == WM_KILLFOCUS)
                    std::memset(g_keys, 0, sizeof(g_keys));
                else
                    for (const int vk : {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2})
                        if (!(GetAsyncKeyState(vk) & 0x8000))
                            g_keys[vk] = false;
                break;
            }
            default:
                break;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }

        bool compileShader(const char *src, const char *entry, const char *target, ComPtr<ID3DBlob> &out)
        {
            ComPtr<ID3DBlob> err;
            HRESULT hr = D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr, entry, target,
                                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &err);
            if (FAILED(hr))
            {
                std::fprintf(stderr, "[host] shader compile failed (%s): %s\n", entry,
                             err ? static_cast<const char *>(err->GetBufferPointer()) : "?");
                return false;
            }
            return true;
        }

        // Window 0 = the main window, 1 = player 2's.
        struct OutWindow
        {
            HWND hwnd;
            IDXGISwapChain1 *swap;
            ComPtr<ID3D11RenderTargetView> *rtv;
            UINT flags;
        };
        OutWindow outWindow(int which)
        {
            // std::addressof: ComPtr's operator& releases the pointer it guards.
            return which == 0 ? OutWindow{g_hwnd, g_swap.Get(), std::addressof(g_backRtv), swapChainFlags()}
                              : OutWindow{g_hwnd2, g_swap2.Get(), std::addressof(g_backRtv2), swapChain2Flags()};
        }

        void createBackBufferView(int which = 0)
        {
            const OutWindow w = outWindow(which);
            w.rtv->Reset();
            ComPtr<ID3D11Texture2D> back;
            w.swap->GetBuffer(0, IID_PPV_ARGS(&back));
            g_device->CreateRenderTargetView(back.Get(), nullptr, w.rtv->GetAddressOf());
        }

        void resizeIfNeeded(int which = 0)
        {
            const OutWindow ow = outWindow(which);
            RECT rc{};
            GetClientRect(ow.hwnd, &rc);
            UINT w = std::max<LONG>(1, rc.right - rc.left);
            UINT h = std::max<LONG>(1, rc.bottom - rc.top);
            DXGI_SWAP_CHAIN_DESC1 desc{};
            ow.swap->GetDesc1(&desc);
            if (desc.Width == w && desc.Height == h)
                return;
            g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
            ow.rtv->Reset();
            ow.swap->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, ow.flags);
            createBackBufferView(which);
        }

        double nowSeconds()
        {
            LARGE_INTEGER t;
            QueryPerformanceCounter(&t);
            return static_cast<double>(t.QuadPart - g_qpcStart.QuadPart) / static_cast<double>(g_qpcFreq.QuadPart);
        }

        void frameLimit()
        {
            if (g_config.targetFps == 0)
                return;
            const double period = 1.0 / static_cast<double>(g_config.targetFps);
            double now = nowSeconds();
            if (g_nextFrameTime == 0.0 || now - g_nextFrameTime > 0.25)
                g_nextFrameTime = now;
            g_nextFrameTime += period;
            while (true)
            {
                now = nowSeconds();
                double remain = g_nextFrameTime - now;
                if (remain <= 0.0)
                    break;
                if (remain > 0.002)
                    Sleep(static_cast<DWORD>((remain - 0.0015) * 1000.0));
                else
                    std::this_thread::yield();
            }
            g_lastFrameMs = (now - g_lastPresentTime) * 1000.0;
            g_lastPresentTime = now;
        }

        double nowSeconds();

        // shot_<n>.bmp; player 2's window (split screen) as shot_<n>_p2.bmp with the main window's number.
        // The report window's "picture of the game now" (reports.cpp): taken once, at the next present.
        std::mutex g_pictureMx;
        std::function<void(std::vector<uint8_t> &&, uint32_t, uint32_t)> g_pictureDone;
        std::atomic<bool> g_pictureWanted{false};

        // A window's back buffer as tightly packed RGBA rows.
        bool readBackBuffer(int which, std::vector<uint8_t> &pixels, uint32_t &w, uint32_t &h)
        {
            ComPtr<ID3D11Texture2D> back;
            if (FAILED(outWindow(which).swap->GetBuffer(0, IID_PPV_ARGS(&back))))
                return false;
            D3D11_TEXTURE2D_DESC td{};
            back->GetDesc(&td);
            td.Usage = D3D11_USAGE_STAGING;
            td.BindFlags = 0;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            td.MiscFlags = 0;
            ComPtr<ID3D11Texture2D> staging;
            if (FAILED(g_device->CreateTexture2D(&td, nullptr, &staging)))
                return false;
            g_ctx->CopyResource(staging.Get(), back.Get());
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(g_ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
                return false;
            w = td.Width;
            h = td.Height;
            pixels.resize(static_cast<size_t>(w) * h * 4u);
            for (uint32_t y = 0; y < h; ++y)
                std::memcpy(pixels.data() + static_cast<size_t>(y) * w * 4u,
                            static_cast<const uint8_t *>(m.pData) + static_cast<size_t>(y) * m.RowPitch, w * 4u);
            g_ctx->Unmap(staging.Get(), 0);
            return true;
        }

        void givePicture()
        {
            if (!g_pictureWanted.exchange(false))
                return;
            std::function<void(std::vector<uint8_t> &&, uint32_t, uint32_t)> done;
            {
                std::lock_guard<std::mutex> lock(g_pictureMx);
                done = std::move(g_pictureDone);
                g_pictureDone = nullptr;
            }
            std::vector<uint8_t> pixels;
            uint32_t w = 0, h = 0;
            if (done && readBackBuffer(0, pixels, w, h))
                done(std::move(pixels), w, h);
        }

        void saveScreenshot(int which = 0)
        {
            // Copy the pixels out and write the file on a worker: a 6 MB write to a busy disk under the D3D
            // lock stalled the GS thread for seconds (test runs only).
            std::vector<uint8_t> pixels;
            uint32_t w = 0, h = 0;
            if (!readBackBuffer(which, pixels, w, h))
                return;
            char path[512];
            if (which == 0)
                std::snprintf(path, sizeof(path), "%s/shot_%04d.bmp", g_shotDir.c_str(), g_shotIndex++);
            else
                std::snprintf(path, sizeof(path), "%s/shot_%04d_p2.bmp", g_shotDir.c_str(), std::max(0, g_shotIndex - 1));
            std::thread([pixels = std::move(pixels), w, h, file = std::string(path)]()
            {
                FILE *f = std::fopen(file.c_str(), "wb");
                if (!f)
                    return;
                const uint32_t row = w * 3u, pad = (4u - row % 4u) % 4u;
                const uint32_t dataSize = (row + pad) * h;
                BITMAPFILEHEADER fh{};
                fh.bfType = 0x4D42;
                fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
                fh.bfSize = fh.bfOffBits + dataSize;
                BITMAPINFOHEADER ih{};
                ih.biSize = sizeof(ih);
                ih.biWidth = static_cast<LONG>(w);
                ih.biHeight = static_cast<LONG>(h);
                ih.biPlanes = 1;
                ih.biBitCount = 24;
                std::fwrite(&fh, sizeof(fh), 1, f);
                std::fwrite(&ih, sizeof(ih), 1, f);
                std::vector<uint8_t> line(row + pad, 0);
                for (int y = static_cast<int>(h) - 1; y >= 0; --y)
                {
                    const uint8_t *src = pixels.data() + static_cast<size_t>(y) * w * 4u;
                    for (uint32_t x = 0; x < w; ++x)
                    {
                        line[x * 3 + 0] = src[x * 4 + 2];
                        line[x * 3 + 1] = src[x * 4 + 1];
                        line[x * 3 + 2] = src[x * 4 + 0];
                    }
                    std::fwrite(line.data(), 1, line.size(), f);
                }
                std::fclose(f);
            }).detach();
        }

        // 5x7 glyphs (one byte per row, low 5 bits, bit 4 = left column) for the FPS box.
        const uint8_t *glyph(char c)
        {
            static const uint8_t digits[10][7] = {
                {14, 17, 19, 21, 25, 17, 14}, {4, 12, 4, 4, 4, 4, 14},  {14, 17, 1, 2, 4, 8, 31},
                {31, 2, 4, 2, 1, 17, 14},     {2, 6, 10, 18, 31, 2, 2}, {31, 16, 30, 1, 1, 17, 14},
                {6, 8, 16, 30, 17, 17, 14},   {31, 1, 2, 4, 8, 8, 8},   {14, 17, 17, 14, 17, 17, 14},
                {14, 17, 17, 15, 1, 2, 12}};
            static const uint8_t F[7] = {31, 16, 16, 30, 16, 16, 16}, P[7] = {30, 17, 17, 30, 16, 16, 16},
                                 S[7] = {15, 16, 16, 14, 1, 1, 30}, G[7] = {14, 17, 16, 23, 17, 17, 15},
                                 A[7] = {14, 17, 17, 31, 17, 17, 17}, M[7] = {17, 27, 21, 21, 17, 17, 17},
                                 E[7] = {31, 16, 16, 30, 16, 16, 31}, blank[7] = {0, 0, 0, 0, 0, 0, 0};
            if (c >= '0' && c <= '9')
                return digits[c - '0'];
            switch (c)
            {
            case 'F': return F;
            case 'P': return P;
            case 'S': return S;
            case 'G': return G;
            case 'A': return A;
            case 'M': return M;
            case 'E': return E;
            default: return blank;
            }
        }

        // Counts presents and game frames (VIF1 frame kicks) and draws the FPS box over the back buffer.
        void updateAndDrawFps(float bh)
        {
            const double now = nowSeconds();
            ++g_fpsPresents;
            if (g_fpsWindowStart == 0.0)
            {
                g_fpsWindowStart = now;
                g_fpsKickStart = ps2Vif1KickCount();
            }
            else if (now - g_fpsWindowStart >= 0.5)
            {
                const double dt = now - g_fpsWindowStart;
                const uint64_t kicks = ps2Vif1KickCount();
                g_presentFps = g_fpsPresents / dt;
                g_gameFps = static_cast<double>(kicks - g_fpsKickStart) / dt;
                g_fpsPresents = 0;
                g_fpsWindowStart = now;
                g_fpsKickStart = kicks;
                g_titleFps.store(static_cast<int>(g_presentFps + 0.5));
                g_titleGameFps.store(static_cast<int>(g_gameFps + 0.5));
            }
            if (!g_showFps)
                return;

            char lines[2][16];
            std::snprintf(lines[0], sizeof(lines[0]), "FPS  %3d", static_cast<int>(g_presentFps + 0.5));
            std::snprintf(lines[1], sizeof(lines[1]), "GAME %3d", static_cast<int>(g_gameFps + 0.5));
            constexpr uint32_t kCols = 8, kW = kCols * 6 + 3, kH = 2 * 9 + 3;
            uint32_t px[kW * kH];
            for (uint32_t &p : px)
                p = 0xFF000000u; // opaque black box
            for (int l = 0; l < 2; ++l)
            {
                // RGBA in memory (little endian ABGR): green normally, orange when the game drops below 55.
                const uint32_t color = (l == 1 && g_gameFps < 55.0) ? 0xFF3090FFu : 0xFF60FF60u;
                for (uint32_t ci = 0; ci < kCols && lines[l][ci]; ++ci)
                {
                    const uint8_t *g = glyph(lines[l][ci]);
                    for (uint32_t y = 0; y < 7; ++y)
                        for (uint32_t x = 0; x < 5; ++x)
                            if (g[y] & (16u >> x))
                                px[(2 + l * 9 + y) * kW + 2 + ci * 6 + x] = color;
                }
            }
            if (!g_fpsTex)
            {
                D3D11_TEXTURE2D_DESC td{};
                td.Width = kW;
                td.Height = kH;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                if (FAILED(g_device->CreateTexture2D(&td, nullptr, &g_fpsTex)))
                    return;
                g_device->CreateShaderResourceView(g_fpsTex.Get(), nullptr, &g_fpsSrv);
                D3D11_SAMPLER_DESC sd{};
                sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
                sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
                sd.MaxLOD = D3D11_FLOAT32_MAX;
                g_device->CreateSamplerState(&sd, &g_pointSampler);
            }
            g_ctx->UpdateSubresource(g_fpsTex.Get(), 0, nullptr, px, kW * 4u, 0);
            const float s = std::max(2.0f, std::floor(bh / 360.0f)); // integer scale: 3x at 1080p
            D3D11_VIEWPORT vp{8.0f, 8.0f, kW * s, kH * s, 0.0f, 1.0f};
            g_ctx->RSSetViewports(1, &vp);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(g_ctx->Map(g_blitCb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
            {
                const float rect[4] = {0.0f, 0.0f, 1.0f, 1.0f};
                std::memcpy(m.pData, rect, sizeof(rect));
                g_ctx->Unmap(g_blitCb.Get(), 0);
            }
            ID3D11ShaderResourceView *srv = g_fpsSrv.Get();
            g_ctx->PSSetShaderResources(0, 1, &srv);
            ID3D11SamplerState *smp = g_pointSampler.Get();
            g_ctx->PSSetSamplers(0, 1, &smp);
            g_ctx->Draw(3, 0);
            ID3D11ShaderResourceView *nullSrv = nullptr;
            g_ctx->PSSetShaderResources(0, 1, &nullSrv);
        }

        // Widescreen=1: the GS backend shows frames without a 3D scene (movies, loading screens) 4:3 with bars.
        std::atomic<bool> g_presentWide{true};
        int g_internalScale = 0; // [Display] InternalScale (0 = from the output size)

        // The mod menu panel (mod_menu.cpp renders it): centred over the frame, premultiplied alpha.
        ComPtr<ID3D11Texture2D> g_modTex;
        ComPtr<ID3D11ShaderResourceView> g_modSrv;
        ComPtr<ID3D11PixelShader> g_alphaPs;
        ComPtr<ID3D11BlendState> g_premulBlend;
        uint32_t g_modW = 0, g_modH = 0;

        // The overlays' shader (a premultiplied-alpha copy) and blend state, made on first use.
        bool ensureAlphaPs()
        {
            if (!g_alphaPs)
            {
                static const char *kAlphaPs = R"(
Texture2D tex : register(t0);
SamplerState samp : register(s0);
float4 ps_main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return tex.Sample(samp, uv); }
)";
                ComPtr<ID3DBlob> b;
                if (!compileShader(kAlphaPs, "ps_main", "ps_5_0", b))
                    return false;
                g_device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_alphaPs);
                D3D11_BLEND_DESC bd{};
                bd.RenderTarget[0].BlendEnable = TRUE;
                bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
                bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
                bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
                bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
                bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
                bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
                bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
                g_device->CreateBlendState(&bd, &g_premulBlend);
            }
            return g_alphaPs && g_premulBlend;
        }

        void drawModMenu(float bw, float bh)
        {
            const uint32_t *px = nullptr;
            uint32_t w = 0, h = 0;
            bool changed = false;
            if (!modmenu::panel(static_cast<uint32_t>(bh), px, w, h, changed))
                return;
            if (!ensureAlphaPs())
                return;
            if (!g_modTex || w != g_modW || h != g_modH)
            {
                g_modTex.Reset();
                g_modSrv.Reset();
                D3D11_TEXTURE2D_DESC td{};
                td.Width = w;
                td.Height = h;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                if (FAILED(g_device->CreateTexture2D(&td, nullptr, &g_modTex)))
                    return;
                g_device->CreateShaderResourceView(g_modTex.Get(), nullptr, &g_modSrv);
                g_modW = w;
                g_modH = h;
                changed = true;
            }
            if (changed)
                g_ctx->UpdateSubresource(g_modTex.Get(), 0, nullptr, px, w * 4u, 0);
            D3D11_VIEWPORT vp{std::floor((bw - static_cast<float>(w)) * 0.5f), std::floor((bh - static_cast<float>(h)) * 0.5f),
                              static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
            g_ctx->RSSetViewports(1, &vp);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(g_ctx->Map(g_blitCb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
            {
                const float rect[4] = {0.0f, 0.0f, 1.0f, 1.0f};
                std::memcpy(m.pData, rect, sizeof(rect));
                g_ctx->Unmap(g_blitCb.Get(), 0);
            }
            g_ctx->OMSetBlendState(g_premulBlend.Get(), nullptr, 0xFFFFFFFFu);
            g_ctx->PSSetShader(g_alphaPs.Get(), nullptr, 0);
            ID3D11ShaderResourceView *srv = g_modSrv.Get();
            g_ctx->PSSetShaderResources(0, 1, &srv);
            ID3D11SamplerState *smp = g_pointSampler ? g_pointSampler.Get() : g_linearSampler.Get();
            g_ctx->PSSetSamplers(0, 1, &smp);
            g_ctx->Draw(3, 0);
            ID3D11ShaderResourceView *nullSrv = nullptr;
            g_ctx->PSSetShaderResources(0, 1, &nullSrv);
            g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
            g_ctx->PSSetShader(g_blitPs.Get(), nullptr, 0);
        }

        // The main menu's "By Kaiko Clanworth", in the picture's bottom-right corner (vx..vh: the picture's rectangle).
        ComPtr<ID3D11Texture2D> g_creditTex;
        ComPtr<ID3D11ShaderResourceView> g_creditSrv;
        uint32_t g_creditW = 0, g_creditH = 0;

        void drawCredit(float vx, float vy, float vw, float vh)
        {
            const uint32_t *px = nullptr;
            uint32_t w = 0, h = 0;
            bool changed = false;
            if (!ensureAlphaPs() || !modmenu::credit(static_cast<uint32_t>(vh), px, w, h, changed))
                return;
            if (!g_creditTex || w != g_creditW || h != g_creditH)
            {
                g_creditTex.Reset();
                g_creditSrv.Reset();
                D3D11_TEXTURE2D_DESC td{};
                td.Width = w;
                td.Height = h;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                if (FAILED(g_device->CreateTexture2D(&td, nullptr, &g_creditTex)))
                    return;
                g_device->CreateShaderResourceView(g_creditTex.Get(), nullptr, &g_creditSrv);
                g_creditW = w;
                g_creditH = h;
                changed = true;
            }
            if (changed)
                g_ctx->UpdateSubresource(g_creditTex.Get(), 0, nullptr, px, w * 4u, 0);
            const float margin = std::floor(vh * 0.03f);
            D3D11_VIEWPORT vp{std::floor(vx + vw - static_cast<float>(w) - margin), std::floor(vy + vh - static_cast<float>(h) - margin),
                              static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
            g_ctx->RSSetViewports(1, &vp);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(g_ctx->Map(g_blitCb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
            {
                const float rect[4] = {0.0f, 0.0f, 1.0f, 1.0f};
                std::memcpy(m.pData, rect, sizeof(rect));
                g_ctx->Unmap(g_blitCb.Get(), 0);
            }
            g_ctx->OMSetBlendState(g_premulBlend.Get(), nullptr, 0xFFFFFFFFu);
            g_ctx->PSSetShader(g_alphaPs.Get(), nullptr, 0);
            ID3D11ShaderResourceView *srv = g_creditSrv.Get();
            g_ctx->PSSetShaderResources(0, 1, &srv);
            ID3D11SamplerState *smp = g_pointSampler ? g_pointSampler.Get() : g_linearSampler.Get();
            g_ctx->PSSetSamplers(0, 1, &smp);
            g_ctx->Draw(3, 0);
            ID3D11ShaderResourceView *nullSrv = nullptr;
            g_ctx->PSSetShaderResources(0, 1, &nullSrv);
            g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
            g_ctx->PSSetShader(g_blitPs.Get(), nullptr, 0);
        }

        // Player 2's window opens and closes with the split (from the GS thread: the layout is done by the message
        // thread, which owns both windows). Hidden test runs keep it hidden but still draw it (screenshots).
        void showWindow2(bool show)
        {
            if (!g_hwnd2 || show == g_window2Shown.load())
                return;
            g_window2Shown.store(show);
            if (!g_background)
                PostMessageW(g_hwnd, kMsgSplitWindows, show ? 1 : 0, 0);
        }

        // One window's picture: the source rectangle (uv) scaled into the back buffer, aspect kept.
        void blitWindow(int which, ID3D11ShaderResourceView *srv, float u0, float v0, float u1, float v1, bool shot)
        {
            const OutWindow ow = outWindow(which);
            resizeIfNeeded(which);
            DXGI_SWAP_CHAIN_DESC1 desc{};
            ow.swap->GetDesc1(&desc);
            const float bw = static_cast<float>(desc.Width);
            const float bh = static_cast<float>(desc.Height);

            float vw = bw, vh = bh;
            if (g_config.keepAspect)
            {
                const float aspect = (g_config.widescreen && g_presentWide.load(std::memory_order_relaxed)) ? (16.0f / 9.0f) : (4.0f / 3.0f);
                if (bw / bh > aspect)
                    vw = bh * aspect;
                else
                    vh = bw / aspect;
            }

            const float clear[4] = {0, 0, 0, 1};
            ID3D11RenderTargetView *rtv = ow.rtv->Get();
            g_ctx->ClearRenderTargetView(rtv, clear);
            D3D11_VIEWPORT vp{(bw - vw) * 0.5f, (bh - vh) * 0.5f, vw, vh, 0.0f, 1.0f};
            g_ctx->RSSetViewports(1, &vp);
            g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
            g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
            g_ctx->OMSetDepthStencilState(nullptr, 0);
            g_ctx->RSSetState(nullptr);

            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(g_ctx->Map(g_blitCb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
            {
                float rect[4] = {u0, v0, u1 - u0, v1 - v0};
                std::memcpy(m.pData, rect, sizeof(rect));
                g_ctx->Unmap(g_blitCb.Get(), 0);
            }
            g_ctx->IASetInputLayout(nullptr);
            g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g_ctx->VSSetShader(g_blitVs.Get(), nullptr, 0);
            g_ctx->PSSetShader(g_blitPs.Get(), nullptr, 0);
            ID3D11Buffer *cb = g_blitCb.Get();
            g_ctx->VSSetConstantBuffers(0, 1, &cb);
            g_ctx->PSSetShaderResources(0, 1, &srv);
            ID3D11SamplerState *s = g_linearSampler.Get();
            g_ctx->PSSetSamplers(0, 1, &s);
            g_ctx->GSSetShader(nullptr, nullptr, 0);
            g_ctx->Draw(3, 0);
            ID3D11ShaderResourceView *nullSrv = nullptr;
            g_ctx->PSSetShaderResources(0, 1, &nullSrv);
            if (which == 0)
            {
                givePicture();
                drawCredit((bw - vw) * 0.5f, (bh - vh) * 0.5f, vw, vh);
                updateAndDrawFps(bh);
                drawModMenu(bw, bh);
            }
            if (shot)
                saveScreenshot(which);
            if (which != 0)
                ow.swap->Present(0, 0); // the main window's present waits for the display
            else if (g_config.vsync)
                g_swap->Present(1, 0);
            else
                g_swap->Present(0, g_tearingSupported ? DXGI_PRESENT_ALLOW_TEARING : 0); // borderless / windowed only
        }

        // The guest frame (uv 0..u1, 0..v1 of the texture): in a split-screen match the top half (player 1) goes to
        // the main window and the bottom half (player 2) to player 2's window, else the whole frame to the main one.
        void drawBlit(ID3D11ShaderResourceView *srv, uint32_t srcW, uint32_t srcH, float u1, float v1)
        {
            (void)srcW;
            (void)srcH;
            g_d3dEpoch.fetch_add(1, std::memory_order_relaxed); // GS backend state cache must rebind
            const bool shot = !g_shotDir.empty() && nowSeconds() >= g_nextShot;
            if (shot)
                g_nextShot = nowSeconds() + g_shotInterval;
            const bool split = g_swap2 && splitScreenActive();
            showWindow2(split);
            if (!split)
            {
                blitWindow(0, srv, 0.0f, 0.0f, u1, v1, shot);
                return;
            }
            blitWindow(0, srv, 0.0f, 0.0f, u1, v1 * 0.5f, shot);
            blitWindow(1, srv, 0.0f, v1 * 0.5f, u1, v1, shot);
        }

        // Called outside the D3D lock: waits for the swap chain (vsync) and applies the FPS cap.
        void waitForNextFrame()
        {
            if (g_frameWaitable && g_config.vsync)
                WaitForSingleObjectEx(g_frameWaitable, 100, TRUE);
            frameLimit();
        }

    }

    const HostConfig &config() { return g_config; }

    void requestGamePicture(std::function<void(std::vector<uint8_t> &&, uint32_t, uint32_t)> done)
    {
        std::lock_guard<std::mutex> lock(g_pictureMx);
        g_pictureDone = std::move(done);
        g_pictureWanted.store(true);
    }

    std::filesystem::path saveDirectory()
    {
        if (const wchar_t *dir = _wgetenv(L"PS2X_SAVE_DIR"); dir && *dir)
            return dir;
        // Under RecompLauncher everything the game writes (saves, logs, reports) goes in the game's data folder.
        if (const wchar_t *data = _wgetenv(L"RECOMPLAUNCHER_DATA"); data && *data)
            return data;
        if (!g_config.saveFolder.empty())
            return g_config.saveFolder;
        PWSTR savedGames = nullptr;
        std::filesystem::path result;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_SavedGames, KF_FLAG_CREATE, nullptr, &savedGames)))
            result = std::filesystem::path(savedGames) / L"WWE Crush Hour";
        CoTaskMemFree(savedGames);
        return result;
    }

    std::filesystem::path configPath() { return g_configPath; }

    namespace
    {
        void writeSetting(const wchar_t *section, const wchar_t *key, int value)
        {
            if (g_configPath.empty())
                return;
            WritePrivateProfileStringW(section, key, std::to_wstring(value).c_str(), g_configPath.c_str());
        }
    }

    int getSetting(Setting setting)
    {
        switch (setting)
        {
        case Setting::ShowFps: return g_showFps ? 1 : 0;
        case Setting::VSync: return g_config.vsync ? 1 : 0;
        case Setting::Fullscreen: return g_config.fullscreen ? 1 : 0;
        case Setting::TargetFps: return static_cast<int>(g_config.targetFps);
        case Setting::Widescreen: return g_config.widescreen ? 1 : 0;
        case Setting::SplitWindows: return g_config.splitWindows ? 1 : 0;
        case Setting::TextureFiltering: return static_cast<int>(g_config.textureFiltering);
        case Setting::MasterVolume: return static_cast<int>(g_config.masterVolume);
        case Setting::EffectsVolume: return static_cast<int>(g_config.effectsVolume);
        case Setting::CommentaryVolume: return static_cast<int>(g_config.commentaryVolume);
        case Setting::MovieVolume: return static_cast<int>(g_config.movieVolume);
        }
        return 0;
    }

    void setSetting(Setting setting, int value)
    {
        const uint32_t volume = static_cast<uint32_t>(std::clamp(value, 0, 100));
        switch (setting)
        {
        case Setting::ShowFps:
            g_showFps = value != 0;
            writeSetting(L"Display", L"ShowFPS", value != 0);
            break;
        case Setting::VSync:
            g_config.vsync = value != 0;
            writeSetting(L"Display", L"VSync", value != 0);
            break;
        case Setting::Fullscreen:
            // From the input thread: the window belongs to the message thread, so post the change there.
            if (g_hwnd && (value != 0) != g_config.fullscreen)
                PostMessageW(g_hwnd, kMsgSetFullscreen, value != 0, 0);
            writeSetting(L"Display", L"Fullscreen", value != 0);
            break;
        case Setting::TargetFps:
            g_config.targetFps = static_cast<uint32_t>(std::clamp(value, 0, 360));
            writeSetting(L"Display", L"TargetFPS", static_cast<int>(g_config.targetFps));
            break;
        case Setting::Widescreen:
            g_config.widescreen = value != 0;
            writeSetting(L"Display", L"Widescreen", value != 0);
            break;
        case Setting::SplitWindows:
            g_config.splitWindows = value != 0;
            writeSetting(L"Display", L"SplitWindows", value != 0);
            break;
        case Setting::TextureFiltering:
            g_config.textureFiltering = static_cast<uint32_t>(std::clamp(value, 0, 16));
            writeSetting(L"Display", L"TextureFiltering", static_cast<int>(g_config.textureFiltering));
            break;
        case Setting::MasterVolume:
        {
            g_config.masterVolume = volume;
            std::lock_guard lock(g_audioMutex);
            const char *mute = std::getenv("PS2X_MUTE");
            if (g_mixLimiter && !(mute && *mute && *mute != '0'))
                g_mixLimiter->setVolume(static_cast<float>(volume) / 100.0f);
            writeSetting(L"Audio", L"MasterVolume", static_cast<int>(volume));
            break;
        }
        case Setting::EffectsVolume:
            g_config.effectsVolume = volume;
            writeSetting(L"Audio", L"EffectsVolume", static_cast<int>(volume));
            break;
        case Setting::CommentaryVolume:
            g_config.commentaryVolume = volume;
            writeSetting(L"Audio", L"CommentaryVolume", static_cast<int>(volume));
            break;
        case Setting::MovieVolume:
            g_config.movieVolume = volume;
            writeSetting(L"Audio", L"MovieVolume", static_cast<int>(volume));
            break;
        }
    }

    bool loadConfig(const char *iniName)
    {
        if (!iniName)
            return false;
        // The working directory (the old launcher cd'd into GameFiles), then next to the executable.
        std::vector<std::filesystem::path> candidates;
        std::error_code ec;
        const std::filesystem::path name(iniName);
        const wchar_t *launcherData = _wgetenv(L"RECOMPLAUNCHER_DATA");
        const bool inLauncherData = launcherData && *launcherData && name.is_relative();
        if (inLauncherData)
        {
            // RecompLauncher: the settings, and the Mods and Textures folders beside them, live in its data folder.
            const std::filesystem::path dataDir(launcherData);
            std::filesystem::create_directories(dataDir / "Mods", ec);
            std::filesystem::create_directories(dataDir / "Textures", ec);
            candidates.push_back(dataDir / name);
        }
        else
            candidates.push_back(std::filesystem::absolute(name, ec));
        if (name.is_relative() && !inLauncherData)
        {
            wchar_t exe[MAX_PATH];
            const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
            if (n > 0 && n < MAX_PATH)
            {
                const std::filesystem::path exeDir = std::filesystem::path(exe).parent_path();
                candidates.push_back(exeDir / "GameFiles" / name);
                candidates.push_back(exeDir / name);
            }
        }
        g_configPath.clear();
        for (const auto &candidate : candidates)
            if (std::filesystem::is_regular_file(candidate, ec))
            {
                g_configPath = candidate;
                break;
            }
        if (g_configPath.empty())
        {
            // None yet: the settings page writes one where the game files are (or the working directory).
            g_configPath = candidates.size() > 1 && std::filesystem::is_directory(candidates[1].parent_path(), ec)
                               ? candidates[1]
                               : candidates[0];
            return false;
        }
        const std::string pathA = g_configPath.string(); // GetPrivateProfile*A: needs an absolute path
        const char *iniPath = pathA.c_str();
        g_config.width = GetPrivateProfileIntA("Display", "Width", g_config.width, iniPath);
        g_config.height = GetPrivateProfileIntA("Display", "Height", g_config.height, iniPath);
        g_config.fullscreen = GetPrivateProfileIntA("Display", "Fullscreen", g_config.fullscreen, iniPath) != 0;
        g_config.vsync = GetPrivateProfileIntA("Display", "VSync", g_config.vsync, iniPath) != 0;
        g_config.targetFps = GetPrivateProfileIntA("Display", "TargetFPS", g_config.targetFps, iniPath);
        g_config.keepAspect = GetPrivateProfileIntA("Display", "KeepAspect", g_config.keepAspect, iniPath) != 0;
        g_config.widescreen = GetPrivateProfileIntA("Display", "Widescreen", g_config.widescreen, iniPath) != 0;
        g_config.splitWindows = GetPrivateProfileIntA("Display", "SplitWindows", g_config.splitWindows, iniPath) != 0;
        g_config.textureFiltering = std::min(16u, static_cast<uint32_t>(GetPrivateProfileIntA("Display", "TextureFiltering", g_config.textureFiltering, iniPath)));
        g_config.dumpTextures = GetPrivateProfileIntA("Display", "DumpTextures", g_config.dumpTextures, iniPath) != 0;
        g_showFps = GetPrivateProfileIntA("Display", "ShowFPS", g_showFps ? 1 : 0, iniPath) != 0;
        g_config.wallClockTimers = GetPrivateProfileIntA("Timing", "WallClockTimers", g_config.wallClockTimers, iniPath) != 0;
        g_config.deadzonePercent = std::min(90u, static_cast<uint32_t>(GetPrivateProfileIntA("Controls", "Deadzone", g_config.deadzonePercent, iniPath)));
        loadKeyBindings(iniPath);
        g_config.masterVolume = GetPrivateProfileIntA("Audio", "MasterVolume", g_config.masterVolume, iniPath);
        g_config.effectsVolume = GetPrivateProfileIntA("Audio", "EffectsVolume", g_config.effectsVolume, iniPath);
        g_config.commentaryVolume = GetPrivateProfileIntA("Audio", "CommentaryVolume", g_config.commentaryVolume, iniPath);
        g_config.movieVolume = GetPrivateProfileIntA("Audio", "MovieVolume", g_config.movieVolume, iniPath);
        {
            wchar_t widePath[MAX_PATH], folder[MAX_PATH];
            if (MultiByteToWideChar(CP_ACP, 0, iniPath, -1, widePath, MAX_PATH) != 0 &&
                GetPrivateProfileStringW(L"Saves", L"Folder", L"", folder, MAX_PATH, widePath) > 0)
                g_config.saveFolder = folder;
        }
        // InternalScale=N: the GS is rendered at N x the PS2 resolution (640x448 -> 1920x1344 at 3), 1..6;
        // 0 = from the output size (init). The GS backend reads PS2X_GS_SCALE when it starts (an explicit
        // PS2X_GS_SCALE wins).
        g_internalScale = static_cast<int>(GetPrivateProfileIntA("Display", "InternalScale", 0, iniPath));
        if (g_internalScale >= 1 && g_internalScale <= 6 && !std::getenv("PS2X_GS_SCALE"))
            _putenv_s("PS2X_GS_SCALE", std::to_string(g_internalScale).c_str());
        if (const char *ws = std::getenv("PS2X_WIDESCREEN")) // test override
            g_config.widescreen = *ws != '0';
        return true;
    }

    namespace
    {
        // Caller holds g_audioMutex (or runs before any voice exists).
        bool createAudioEngine()
        {
            if (FAILED(XAudio2Create(&g_xaudio, 0, XAUDIO2_DEFAULT_PROCESSOR)))
            {
                g_xaudio.Reset();
                return false;
            }
            g_mixLimiter = new ps2audio::MixLimiter();
            XAUDIO2_EFFECT_DESCRIPTOR effect{static_cast<IXAPO *>(g_mixLimiter), TRUE, 2};
            const XAUDIO2_EFFECT_CHAIN chain{1, &effect};
            if (FAILED(g_xaudio->CreateMasteringVoice(&g_master, 2, 48000, 0, nullptr, &chain)))
            {
                g_master = nullptr;
                g_mixLimiter->Release();
                g_mixLimiter = nullptr;
                g_xaudio.Reset();
                return false;
            }
            g_xaudio->RegisterForCallbacks(&g_audioEngineCallback);
            float master = static_cast<float>(std::min(g_config.masterVolume, 100u)) / 100.0f;
            if (const char *mute = std::getenv("PS2X_MUTE"); mute && *mute && *mute != '0')
                master = 0.0f; // silent automated test runs
            g_mixLimiter->setVolume(master);
            return true;
        }

        void destroyAudioEngine()
        {
            std::lock_guard lock(g_audioMutex);
            for (const auto &onReset : g_audioResetListeners)
                onReset();
            if (g_master)
            {
                g_master->DestroyVoice();
                g_master = nullptr;
            }
            if (g_mixLimiter)
            {
                g_mixLimiter->Release();
                g_mixLimiter = nullptr;
            }
            if (g_xaudio)
            {
                g_xaudio->UnregisterForCallbacks(&g_audioEngineCallback);
                g_xaudio.Reset();
            }
        }

        // Runs on the message thread: rebuild a lost engine at once, retry a missing one every few seconds.
        void serviceAudio()
        {
            const bool lost = g_audioLost.exchange(false);
            if (!lost && (g_master || nowSeconds() < g_nextAudioRetry))
                return;
            std::lock_guard lock(g_audioMutex);
            if (lost)
                std::fprintf(stdout, "[host] audio device lost, reopening\n");
            destroyAudioEngine();
            if (createAudioEngine())
                std::fprintf(stdout, "[host] XAudio2 ready\n");
            else
                g_nextAudioRetry = nowSeconds() + 3.0;
        }
    }

    bool init(const char *title)
    {
        if (g_ready)
            return true;
        reports::openSessionLog();
        SetUnhandledExceptionFilter(ps2xCrashFilter);
        // RecompLauncher's Big Picture mode (a controller on the couch): start full screen. The settings file keeps
        // its own value.
        if (const char *mode = std::getenv("RECOMPLAUNCHER_MODE"); mode && std::strcmp(mode, "bigpicture") == 0)
            g_config.fullscreen = true;

        QueryPerformanceFrequency(&g_qpcFreq);
        QueryPerformanceCounter(&g_qpcStart);
        timeBeginPeriod(1);
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

        HINSTANCE inst = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = wndProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
        wc.lpszClassName = L"PS2XNativeWindow";
        RegisterClassExW(&wc);

        DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
        int x = CW_USEDEFAULT, y = CW_USEDEFAULT;
        int w = static_cast<int>(g_config.width), h = static_cast<int>(g_config.height);
        if (g_config.fullscreen)
        {
            style = WS_POPUP | WS_VISIBLE;
            x = 0;
            y = 0;
            w = GetSystemMetrics(SM_CXSCREEN);
            h = GetSystemMetrics(SM_CYSCREEN);
        }
        if (g_internalScale == 0 && !std::getenv("PS2X_GS_SCALE"))
        {
            // InternalScale=0: enough GS pixels for the picture on screen. The 640x448 frame fills the screen's
            // height and 4:3 (or, with Widescreen, 16:9) of its width: 1080p -> 3, 1440p -> 4, 2160p (4K) -> 6.
            const double outW = static_cast<double>(w), outH = static_cast<double>(h);
            const double picW = std::min(outW, outH * (g_config.widescreen ? 16.0 / 9.0 : 4.0 / 3.0));
            const int scale = std::clamp(static_cast<int>(std::ceil(std::max(picW / 640.0, outH / 448.0) - 0.05)), 1, 6);
            _putenv_s("PS2X_GS_SCALE", std::to_string(scale).c_str());
            std::printf("[host] output %dx%d: internal scale %d%c", w, h, scale, 10);
        }
        if (!g_config.fullscreen)
        {
            RECT r{0, 0, w, h};
            AdjustWindowRect(&r, style, FALSE);
            w = r.right - r.left;
            h = r.bottom - r.top;
        }
        if (const char *bg = std::getenv("PS2X_BACKGROUND"); bg && *bg && *bg != '0')
        {
            g_background = true;
            style &= ~WS_VISIBLE;
            g_config.fullscreen = false;
        }
        if (const char *d = std::getenv("PS2X_SCREENSHOT_DIR"))
        {
            g_shotDir = d;
            CreateDirectoryA(d, nullptr);
            if (const char *iv = std::getenv("PS2X_SCREENSHOT_SEC"))
                g_shotInterval = std::max(0.5, std::atof(iv));
            g_nextShot = g_shotInterval;
        }
        for (auto &a : g_autoAnchorAt)
            a.store(-1.0);
        if (const char *an = std::getenv("PS2X_AUTOINPUT_ANCHOR"))
        {
            char *endp = nullptr;
            g_autoAnchorPc = static_cast<uint32_t>(std::strtoul(an, &endp, 16));
            if (endp && *endp == ':')
                g_autoAnchorCount = std::max(1, std::atoi(endp + 1));
        }
        if (const char *aw = std::getenv("PS2X_AUTOINPUT_WATCH"))
        {
            const char *q = aw;
            while (*q && g_autoWatchN < 8)
            {
                char *endp = nullptr;
                const unsigned long v = std::strtoul(q, &endp, 16);
                if (endp == q)
                    break;
                g_autoWatchPc[g_autoWatchN++] = static_cast<uint32_t>(v);
                q = (*endp == ',') ? endp + 1 : endp;
            }
        }
        if (const char *ai = std::getenv("PS2X_AUTOINPUT"))
        {
            // "seconds:BUTTON" (0.25 s press) or "from-to:BUTTON" (held) entries separated by commas.
            std::string spec = ai;
            size_t pos = 0;
            while (pos < spec.size())
            {
                size_t end = spec.find(',', pos);
                std::string item = spec.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
                size_t colon = item.find(':');
                if (colon != std::string::npos)
                {
                    std::string when = item.substr(0, colon);
                    // "@seconds" entries count from the first guest call of PS2X_AUTOINPUT_ANCHOR=<hex pc>
                    // (menu timing drifts with load; e.g. anchor OnInitLevelSelect_Tag for the arena chooser).
                    int anchorHit = 0;
                    if (!when.empty() && when[0] == '@')
                    {
                        when.erase(0, 1);
                        anchorHit = g_autoAnchorCount;
                        const size_t plus = when.find('+');
                        if (plus != std::string::npos)
                        {
                            anchorHit = std::max(1, std::atoi(when.c_str()));
                            when.erase(0, plus + 1);
                        }
                        anchorHit = std::min(anchorHit, kAutoAnchorHits);
                    }
                    const size_t dash = when.find('-', 1);
                    const double t = std::atof(when.c_str());
                    const double until = dash != std::string::npos ? std::atof(when.c_str() + dash + 1) : t + 0.25;
                    // "BUTTON#n": pad n (1-based; default 1), e.g. "CROSS#2" for a split-screen player 2.
                    std::string b = item.substr(colon + 1);
                    int padIndex = 0;
                    const size_t hash = b.find('#');
                    if (hash != std::string::npos)
                    {
                        padIndex = std::clamp(std::atoi(b.c_str() + hash + 1) - 1, 0, kMaxPads - 1);
                        b.erase(hash);
                    }
                    static const std::pair<const char *, uint16_t> names[] = {
                        {"START", kBtnStart}, {"SELECT", kBtnSelect}, {"CROSS", kBtnCross}, {"CIRCLE", kBtnCircle},
                        {"SQUARE", kBtnSquare}, {"TRIANGLE", kBtnTriangle}, {"UP", kBtnUp}, {"DOWN", kBtnDown},
                        {"LEFT", kBtnLeft}, {"RIGHT", kBtnRight}, {"L1", kBtnL1}, {"R1", kBtnR1}, {"L2", kBtnL2}, {"R2", kBtnR2}};
                    for (const auto &n : names)
                        if (b == n.first)
                            g_autoPress.push_back({t, until, n.second, anchorHit, padIndex});
                }
                if (end == std::string::npos)
                    break;
                pos = end + 1;
            }
        }
        g_baseTitle = widen(title);
        g_hwnd = CreateWindowExW(g_background ? (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW) : 0, wc.lpszClassName, widen(title).c_str(), style, x, y, w, h,
                                 nullptr, nullptr, inst, nullptr);
        if (!g_hwnd)
            return false;

        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#ifdef _DEBUG
        if (GetEnvironmentVariableA("PS2X_D3D_DEBUG", nullptr, 0) > 0)
            flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 2,
                                       D3D11_SDK_VERSION, &g_device, nullptr, &g_ctx);
        if (FAILED(hr))
        {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels, 2,
                                   D3D11_SDK_VERSION, &g_device, nullptr, &g_ctx);
            if (FAILED(hr))
                return false;
        }

        ComPtr<IDXGIDevice> dxgiDev;
        g_device.As(&dxgiDev);
        ComPtr<IDXGIAdapter> adapter;
        dxgiDev->GetAdapter(&adapter);
        ComPtr<IDXGIFactory2> factory;
        adapter->GetParent(IID_PPV_ARGS(&factory));
        {
            ComPtr<IDXGIFactory5> factory5;
            BOOL allowTearing = FALSE;
            if (SUCCEEDED(factory.As(&factory5)) &&
                SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing))))
                g_tearingSupported = allowTearing != FALSE;
        }
        {
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
                g_displayHz = static_cast<double>(mode.dmDisplayFrequency);
        }

        RECT rc{};
        GetClientRect(g_hwnd, &rc);
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = std::max<LONG>(1, rc.right - rc.left);
        sd.Height = std::max<LONG>(1, rc.bottom - rc.top);
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Flags = swapChainFlags();
        hr = factory->CreateSwapChainForHwnd(g_device.Get(), g_hwnd, &sd, nullptr, nullptr, &g_swap);
        if (FAILED(hr))
            return false;
        {
            ComPtr<IDXGISwapChain2> swap2;
            if (SUCCEEDED(g_swap.As(&swap2)))
            {
                swap2->SetMaximumFrameLatency(1);
                g_frameWaitable = swap2->GetFrameLatencyWaitableObject();
            }
        }
        factory->MakeWindowAssociation(g_hwnd, DXGI_MWA_NO_ALT_ENTER);
        createBackBufferView();

        // Player 2's window for split-screen matches (split_windows.cpp), hidden until one starts. Made also with
        // SplitWindows=0: the setting can be turned on in game.
        {
            RECT wr{};
            GetWindowRect(g_hwnd, &wr);
            g_hwnd2 = CreateWindowExW(g_background ? (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW) : 0, wc.lpszClassName,
                                      (g_baseTitle + L"  |  Player 2").c_str(), WS_OVERLAPPEDWINDOW, wr.right, wr.top,
                                      wr.right - wr.left, wr.bottom - wr.top, nullptr, nullptr, inst, nullptr);
            DXGI_SWAP_CHAIN_DESC1 sd2 = sd;
            sd2.Flags = swapChain2Flags();
            if (g_hwnd2 && SUCCEEDED(factory->CreateSwapChainForHwnd(g_device.Get(), g_hwnd2, &sd2, nullptr, nullptr, &g_swap2)))
            {
                factory->MakeWindowAssociation(g_hwnd2, DXGI_MWA_NO_ALT_ENTER);
                createBackBufferView(1);
            }
            else
            {
                g_swap2.Reset();
                if (g_hwnd2)
                    DestroyWindow(g_hwnd2);
                g_hwnd2 = nullptr;
            }
        }

        ComPtr<ID3DBlob> vsb, psb;
        if (!compileShader(kBlitShader, "vs_main", "vs_5_0", vsb) ||
            !compileShader(kBlitShader, "ps_main", "ps_5_0", psb))
            return false;
        g_device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g_blitVs);
        g_device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g_blitPs);

        D3D11_SAMPLER_DESC samp{};
        samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        samp.AddressU = samp.AddressV = samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        samp.MaxLOD = D3D11_FLOAT32_MAX;
        g_device->CreateSamplerState(&samp, &g_linearSampler);

        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = 16;
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g_device->CreateBuffer(&cbd, nullptr, &g_blitCb);

        // XAudio2 (optional: a missing audio device must not stop the game; the sound engine then runs silent
        // and pumpMessages keeps looking for a device).
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        createAudioEngine();

        if (!g_keyBindingsLoaded)
            loadKeyBindings(nullptr); // no settings file: the default keyboard layout
        input::init(static_cast<float>(g_config.deadzonePercent) / 100.0f);

        if (!g_background)
        {
            ShowWindow(g_hwnd, SW_SHOW);
            UpdateWindow(g_hwnd);
        }
        g_ready = true;
        std::fprintf(stdout, "[host] D3D11 %ux%u ready, XAudio2 %s\n", sd.Width, sd.Height,
                     g_master ? "ready" : "unavailable");
        return true;
    }

    void shutdown()
    {
        if (!g_ready)
            return;
        input::shutdown();
        destroyAudioEngine();
        g_uploadSrv.Reset();
        g_uploadTex.Reset();
        g_backRtv.Reset();
        g_swap.Reset();
        g_backRtv2.Reset();
        g_swap2.Reset();
        if (g_hwnd2)
            DestroyWindow(g_hwnd2);
        g_hwnd2 = nullptr;
        g_ctx.Reset();
        g_device.Reset();
        if (g_frameWaitable)
            CloseHandle(g_frameWaitable);
        g_frameWaitable = nullptr;
        if (g_hwnd)
            DestroyWindow(g_hwnd);
        g_hwnd = nullptr;
        timeEndPeriod(1);
        g_ready = false;
    }

    bool isReady() { return g_ready; }

    bool pumpMessages()
    {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT)
                g_quit.store(true);
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        pollInput();
        serviceAudio();
        reports::flushLog();
        const int fps = g_titleFps.load(), gameFps = g_titleGameFps.load();
        const bool split = g_window2Shown.load();
        if (g_hwnd && fps >= 0 && (fps != g_shownTitleFps || gameFps != g_shownTitleGameFps || split != g_shownTitleSplit))
        {
            g_shownTitleFps = fps;
            g_shownTitleGameFps = gameFps;
            g_shownTitleSplit = split;
            const std::wstring t = g_baseTitle + (split ? L"  |  Player 1" : L"") + L"  |  " + std::to_wstring(fps) +
                                   L" fps  (game " + std::to_wstring(gameFps) + L")";
            SetWindowTextW(g_hwnd, t.c_str());
        }
        return !g_quit.load();
    }

    bool quitRequested() { return g_quit.load(); }

    void presentRgba(const uint8_t *rgba, uint32_t width, uint32_t height, uint32_t stride)
    {
        if (!g_ready || !rgba || width == 0 || height == 0)
            return;
        waitForNextFrame();
        std::lock_guard lock(g_d3dMutex);
        if (!g_uploadTex || g_uploadW != width || g_uploadH != height)
        {
            g_uploadSrv.Reset();
            g_uploadTex.Reset();
            D3D11_TEXTURE2D_DESC td{};
            td.Width = width;
            td.Height = height;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(g_device->CreateTexture2D(&td, nullptr, &g_uploadTex)))
                return;
            g_device->CreateShaderResourceView(g_uploadTex.Get(), nullptr, &g_uploadSrv);
            g_uploadW = width;
            g_uploadH = height;
        }
        g_ctx->UpdateSubresource(g_uploadTex.Get(), 0, nullptr, rgba, stride, 0);
        drawBlit(g_uploadSrv.Get(), width, height, 1.0f, 1.0f);
    }

    void setPresentWide(bool wide) { g_presentWide.store(wide, std::memory_order_relaxed); }

    void presentTexture(void *srv, uint32_t width, uint32_t height, float u1, float v1)
    {
        if (!g_ready || !srv)
            return;
        std::lock_guard lock(g_d3dMutex);
        drawBlit(static_cast<ID3D11ShaderResourceView *>(srv), width, height, u1, v1);
    }

    std::recursive_mutex &d3dLock() { return g_d3dMutex; }
    uint64_t d3dStateEpoch() { return g_d3dEpoch.load(std::memory_order_relaxed); }
    void beginFrame() { waitForNextFrame(); }
    ID3D11Device *device() { return g_device.Get(); }
    ID3D11DeviceContext *context() { return g_ctx.Get(); }
    void *windowHandle() { return g_hwnd; }

    void pollInput()
    {
        PadState pads[kMaxPads];
        // Hidden test runs (PS2X_BACKGROUND) and PS2X_NO_XINPUT=1 ignore real controllers: controller input is
        // global, so a pad the user plays something else with would otherwise drive the test too.
        static const bool s_noControllers = std::getenv("PS2X_BACKGROUND") != nullptr || std::getenv("PS2X_NO_XINPUT") != nullptr;
        if (!s_noControllers)
            input::poll(pads, nowSeconds());
        {
            // Keyboard or controller prompts: the controller once player 1's is plugged in or used, the keyboard
            // when a bound key or mouse button is pressed (setKey). Hidden test runs start on the controller's.
            static int s_forced = []()
            {
                const char *v = std::getenv("PS2X_KEY_PROMPTS");
                return (v && *v) ? (*v != '0' ? 1 : 0) : -1;
            }();
            static bool s_wasConnected = false;
            const PadState &p = pads[0];
            const bool used = p.connected && (p.buttons != 0 || p.l2 > 40 || p.r2 > 40 || std::abs(p.lx - 128) > 64 ||
                                              std::abs(p.ly - 128) > 64 || std::abs(p.rx - 128) > 64 ||
                                              std::abs(p.ry - 128) > 64);
            if (s_forced >= 0)
                g_keyPrompts.store(s_forced, std::memory_order_relaxed);
            else if (g_keyPrompts.load(std::memory_order_relaxed) < 0)
                g_keyPrompts.store((p.connected || s_noControllers) ? 0 : 1, std::memory_order_relaxed);
            else if (used || (p.connected && !s_wasConnected))
                g_keyPrompts.store(0, std::memory_order_relaxed);
            s_wasConnected = p.connected;
        }

        if (!g_autoPress.empty())
        {
            const double t = nowSeconds();
            // PS2X_AUTOINPUT_STOP_AT_ANCHOR=1: timed (unanchored) presses end at the first anchor call -- the START
            // taps that get a slow boot past the title must not reach the menu the anchored presses navigate.
            static const bool s_stopAtAnchor = std::getenv("PS2X_AUTOINPUT_STOP_AT_ANCHOR") != nullptr;
            const bool anchored = g_autoAnchorAt[0].load() >= 0.0;
            for (const auto &ap : g_autoPress)
            {
                if (ap.pad > 0)
                    pads[ap.pad].connected = true; // a scripted pad 2..4 is plugged in from boot
                if (!ap.anchorHit && s_stopAtAnchor && anchored)
                    continue;
                const double anchorAt = ap.anchorHit ? g_autoAnchorAt[ap.anchorHit - 1].load() : 0.0;
                if (ap.anchorHit && anchorAt < 0.0)
                    continue;
                const double rt = ap.anchorHit ? t - anchorAt : t;
                if (rt >= ap.t && rt < ap.until)
                    pads[ap.pad].buttons |= ap.button;
            }
        }
        std::lock_guard lock(g_inputMutex);
        // Wheel notches: each one a press of about 70 ms, then 50 ms up, so the game sees every one.
        {
            const double t = nowSeconds();
            for (int dir = 0; dir < 2; ++dir)
            {
                const int vk = dir == 0 ? input::kVkWheelUp : input::kVkWheelDown;
                if (g_keys[vk] && t >= g_wheelHeldUntil[dir])
                {
                    g_keys[vk] = false;
                    g_wheelFreeAt[dir] = t + 0.05;
                }
                else if (!g_keys[vk] && g_wheelPending[dir] > 0 && t >= g_wheelFreeAt[dir])
                {
                    g_keys[vk] = true;
                    g_wheelHeldUntil[dir] = t + 0.07;
                    --g_wheelPending[dir];
                }
            }
        }
        // Keyboard drives player 1 (merged with controller 1), with the [Controls] bindings.
        PadState &k = pads[0];
        for (size_t bit = 0; bit < g_keyBindings.size(); ++bit)
            for (const int vk : g_keyBindings[bit])
                if (vk > 0 && vk < 256 && g_keys[vk])
                {
                    k.buttons |= static_cast<uint16_t>(1u << bit);
                    if (bit == 8)
                        k.l2 = 0xFF; // a key is a fully pressed trigger
                    else if (bit == 9)
                        k.r2 = 0xFF;
                }
        float ax = 0, ay = 0;
        if (g_keys['D']) ax += 1;
        if (g_keys['A']) ax -= 1;
        if (g_keys['S']) ay += 1;
        if (g_keys['W']) ay -= 1;
        if (ax != 0 || ay != 0)
        {
            k.lx = static_cast<uint8_t>(std::clamp((ax + 1.0f) * 127.5f, 0.0f, 255.0f));
            k.ly = static_cast<uint8_t>(std::clamp((ay + 1.0f) * 127.5f, 0.0f, 255.0f));
        }
        // Keyboard player is always considered present so the game has a pad on port 0.
        k.connected = true;
        // The mod menu (F2, the guide button, BACK + RB, or the main menu's m plank) takes player 1's input while
        // it is up.
        bool menuKey = g_keys[VK_F2];
        for (const PadState &p : pads)
            menuKey |= p.menu;
        modmenu::filterInput(pads, kMaxPads, menuKey);
        for (int i = 0; i < kMaxPads; ++i)
            g_pads[i] = pads[i];
    }

    PadState pad(int index)
    {
        if (index < 0 || index >= kMaxPads)
            return {};
        std::lock_guard lock(g_inputMutex);
        return g_pads[index];
    }

    int connectedPadCount()
    {
        std::lock_guard lock(g_inputMutex);
        int n = 0;
        for (const auto &p : g_pads)
            n += p.connected ? 1 : 0;
        return n;
    }

    bool keyDown(int vk)
    {
        if (vk < 0 || vk >= 256)
            return false;
        std::lock_guard lock(g_inputMutex);
        return g_keys[vk];
    }

    // For the key cap prompts (gs/key_caps.cpp): whether the keyboard's are up, and the first key bound to a PS2
    // button (its bit in input::kButtonNames; 0 when none is).
    extern "C" int ps2x_keyboard_prompts() { return g_keyPrompts.load(std::memory_order_relaxed) == 1 ? 1 : 0; }
    extern "C" int ps2x_button_key(int bit)
    {
        if (!g_keyBindingsLoaded || bit < 0 || bit >= static_cast<int>(g_keyBindings.size()) || g_keyBindings[bit].empty())
            return 0;
        return g_keyBindings[bit].front();
    }

    void setVibration(int index, uint8_t smallMotor, uint8_t largeMotor)
    {
        if (index < 0 || index >= kMaxPads)
            return;
        input::rumble(index, smallMotor, largeMotor);
    }

    IXAudio2 *xaudio() { return g_xaudio.Get(); }
    IXAudio2MasteringVoice *masteringVoice() { return g_master; }
    bool audioReady() { return g_master != nullptr; }
    std::recursive_mutex &audioMutex() { return g_audioMutex; }

    void addAudioResetListener(std::function<void()> onReset)
    {
        std::lock_guard lock(g_audioMutex);
        g_audioResetListeners.push_back(std::move(onReset));
    }

    double displayRefreshHz() { return g_displayHz; }

    float effectsGain() { return static_cast<float>(std::min(g_config.effectsVolume, 100u)) / 100.0f; }
    float commentaryGain() { return static_cast<float>(std::min(g_config.commentaryVolume, 100u)) / 100.0f; }
    float movieGain() { return static_cast<float>(std::min(g_config.movieVolume, 100u)) / 100.0f; }

    double timeSeconds() { return nowSeconds(); }
    double lastFrameMs() { return g_lastFrameMs; }

    // ---- Sampling profiler (PS2X_PROFILE=<output file>) ------------------------------------------
    namespace
    {
        std::atomic<bool> g_profRun{false};
        std::thread g_profThread;
        HANDLE g_profTarget = nullptr;
        std::string g_profPath;
        std::unordered_map<std::string, uint64_t> g_profStacks;
    }

    void profileCurrentThread()
    {
        const char *out = std::getenv("PS2X_PROFILE");
        if (!out || !*out || g_profRun.load())
            return;
        g_profPath = out;
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_profTarget,
                        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
        g_profRun.store(true);
        g_profThread = std::thread([]()
        {
            std::unordered_map<uint64_t, uint64_t> hist;
            const uint64_t base = reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr));
            uint64_t samples = 0;
            auto dump = [&]()
            {
                if (FILE *f = std::fopen(g_profPath.c_str(), "w"))
                {
                    std::fprintf(f, "base %llx samples %llu\n", (unsigned long long)base, (unsigned long long)samples);
                    for (const auto &[rip, n] : hist)
                        std::fprintf(f, "%llx %llu\n", (unsigned long long)rip, (unsigned long long)n);
                    for (const auto &[stack, n] : g_profStacks)
                        std::fprintf(f, "S %llu%s\n", (unsigned long long)n, stack.c_str());
                    std::fclose(f);
                }
            };
            auto lastDump = std::chrono::steady_clock::now();
            // PS2X_PROFILE_SEC=<s>: start sampling that long after launch (e.g. once the menu is up).
            static const double s_profStart = std::getenv("PS2X_PROFILE_SEC") ? std::atof(std::getenv("PS2X_PROFILE_SEC")) : 0.0;
            const auto profBoot = std::chrono::steady_clock::now();
            while (g_profRun.load() && std::chrono::duration<double>(std::chrono::steady_clock::now() - profBoot).count() < s_profStart)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            while (g_profRun.load())
            {
                // PS2X_PROFILE_STALL=1 (with PS2X_HITCH_LOG): sample only while no frame has been flipped for 50 ms.
                static const bool s_stallOnly = std::getenv("PS2X_PROFILE_STALL") != nullptr;
                if (s_stallOnly)
                {
                    const double lastFlip = g_hitchLastFlip.load(std::memory_order_relaxed);
                    if (lastFlip <= 0.0 || nowSeconds() - lastFlip < 0.05)
                    {
                        Sleep(1);
                        if (std::chrono::steady_clock::now() - lastDump > std::chrono::seconds(5))
                        {
                            dump();
                            lastDump = std::chrono::steady_clock::now();
                        }
                        continue;
                    }
                }
                // PS2X_PROFILE_ALL=1 samples every thread of the process (guest threads run on their own
                // host threads, so the game thread alone mostly shows hand-off waits).
                static const bool s_all = std::getenv("PS2X_PROFILE_ALL") != nullptr;
                static std::vector<HANDLE> s_threads;
                static auto s_lastEnum = std::chrono::steady_clock::time_point{};
                if (s_all && std::chrono::steady_clock::now() - s_lastEnum > std::chrono::milliseconds(500))
                {
                    s_lastEnum = std::chrono::steady_clock::now();
                    for (HANDLE h : s_threads)
                        CloseHandle(h);
                    s_threads.clear();
                    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
                    if (snap != INVALID_HANDLE_VALUE)
                    {
                        THREADENTRY32 te{};
                        te.dwSize = sizeof(te);
                        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
                        {
                            if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId())
                                continue;
                            if (HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID))
                                s_threads.push_back(h);
                        }
                        CloseHandle(snap);
                    }
                }
                std::vector<HANDLE> targets = s_all ? s_threads : std::vector<HANDLE>{g_profTarget};
                for (HANDLE target : targets)
                {
                if (SuspendThread(target) != static_cast<DWORD>(-1))
                {
                    CONTEXT c{};
                    c.ContextFlags = CONTEXT_FULL;
                    if (GetThreadContext(target, &c))
                    {
                        // Attribute samples outside the exe to the first caller frame inside it.
                        const uint64_t modBase = base;
                        const uint64_t modEnd = base + 0x10000000ull;
                        uint64_t attributed = c.Rip;
                        CONTEXT u = c;
                        for (int depth = 0; depth < 24 && !(u.Rip >= modBase && u.Rip < modEnd); ++depth)
                        {
                            DWORD64 imageBase = 0;
                            PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(u.Rip, &imageBase, nullptr);
                            if (!fn)
                            {
                                u.Rip = *reinterpret_cast<DWORD64 *>(u.Rsp);
                                u.Rsp += 8;
                            }
                            else
                            {
                                PVOID handlerData = nullptr;
                                DWORD64 establisher = 0;
                                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, u.Rip, fn, &u, &handlerData, &establisher, nullptr);
                            }
                            if (u.Rip == 0)
                                break;
                        }
                        if (c.Rip < modBase || c.Rip >= modEnd)
                            attributed = (u.Rip >= modBase && u.Rip < modEnd) ? (u.Rip | 0x8000000000000000ull) : 0x7FFFFFFFFFFFFFFFull;
                        // No allocation while the target is suspended (it may hold the heap lock).
                        uint64_t frames[10];
                        int nframes = 0;
                        CONTEXT w = (c.Rip >= modBase && c.Rip < modEnd) ? c : u;
                        for (; nframes < 10 && w.Rip >= modBase && w.Rip < modEnd; ++nframes)
                        {
                            frames[nframes] = w.Rip;
                            DWORD64 imageBase = 0;
                            PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(w.Rip, &imageBase, nullptr);
                            if (!fn)
                            {
                                ++nframes;
                                break;
                            }
                            PVOID handlerData = nullptr;
                            DWORD64 establisher = 0;
                            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, w.Rip, fn, &w, &handlerData, &establisher, nullptr);
                        }
                        ResumeThread(target);
                        ++hist[attributed];
                        std::string key;
                        for (int i = 0; i < nframes; ++i)
                        {
                            char buf[24];
                            std::snprintf(buf, sizeof(buf), " %llx", static_cast<unsigned long long>(frames[i]));
                            key += buf;
                        }
                        ++g_profStacks[key];
                        ++samples;
                        continue;
                    }
                    ResumeThread(target);
                }
                }
                Sleep(1);
                if (std::chrono::steady_clock::now() - lastDump > std::chrono::seconds(5))
                {
                    dump();
                    lastDump = std::chrono::steady_clock::now();
                }
            }
            dump();
        });
        g_profThread.detach();
    }

}

// RecompLauncher's setup step (port/docs/recomplauncher.md):
//   WWECrushHour.exe --prepare --to <folder> --game=<disc image>
// copies the game's files from the player's own disc image (.iso or .chd, the USA release SLUS-20385) into <folder>,
// with no window, printing "progress <0..1> <text>" lines, and exits. It runs before main(), so nothing of the
// game starts. Without --prepare this does nothing.
namespace
{
    namespace fs = std::filesystem;

    constexpr const char *kPrepareVersion = "wwe-crush-hour-prepare 1"; // change when what the step writes changes
    constexpr const char *kPrepareMarker = ".recomp-prepared";        // written last: the copy is complete
    constexpr uint32_t kSector = 2048;
    constexpr uint64_t kElfSize = 23025524; // SLUS_203.85 of the USA release

    struct IsoFile
    {
        fs::path rel;
        uint32_t lba = 0;
        uint32_t size = 0;
    };

    uint32_t isoLe32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24); }

    // The player's disc image as the 2048-byte sectors of its ISO 9660 file system: a plain .iso, or a CHD
    // (libchdr; chdman createdvd / createhd store the sectors as they are, createcd stores 2448-byte frames
    // with the sector's data at an offset that depends on the track's mode).
    class DiscImage
    {
    public:
        DiscImage() = default;
        DiscImage(const DiscImage &) = delete;
        DiscImage &operator=(const DiscImage &) = delete;
        ~DiscImage()
        {
            if (m_chd)
                chd_close(m_chd);
            if (m_file) // chd_open_file never closes the FILE it is given
                std::fclose(m_file);
        }

        // "" when it opened; otherwise why not, in words for the player.
        std::string open(const fs::path &path)
        {
            m_file = _wfopen(path.c_str(), L"rb");
            if (!m_file)
                return "That file can't be opened. Choose the .iso or .chd of your WWE Crush Hour disc.";
            char magic[8] = {};
            const bool chd = std::fread(magic, 1, sizeof(magic), m_file) == sizeof(magic) &&
                             std::memcmp(magic, "MComprHD", sizeof(magic)) == 0;
            _fseeki64(m_file, 0, SEEK_SET);
            if (!chd)
                return "";
            if (chd_open_file(m_file, CHD_OPEN_READ, nullptr, &m_chd) != CHDERR_NONE)
            {
                m_chd = nullptr;
                return "That .chd file is damaged, or it's a CHD that needs another one beside it. Make it from your disc again.";
            }
            const chd_header *h = chd_get_header(m_chd);
            m_hunkBytes = h->hunkbytes;
            m_totalHunks = h->totalhunks;
            m_hunk.resize(m_hunkBytes);
            char meta[512] = {};
            uint32_t len = 0, tag = 0;
            uint8_t flags = 0;
            if (chd_get_metadata(m_chd, CDROM_TRACK_METADATA2_TAG, 0, meta, sizeof(meta) - 1, &len, &tag, &flags) == CHDERR_NONE ||
                chd_get_metadata(m_chd, CDROM_TRACK_METADATA_TAG, 0, meta, sizeof(meta) - 1, &len, &tag, &flags) == CHDERR_NONE)
            {
                // A CD image: the first track holds the file system.
                meta[std::min<size_t>(len, sizeof(meta) - 1)] = 0;
                char type[32] = {}, pgtype[32] = {};
                int pregap = 0;
                if (const char *t = std::strstr(meta, "TYPE:"))
                    std::sscanf(t + 5, "%31s", type);
                if (const char *p = std::strstr(meta, "PREGAP:"))
                    pregap = std::atoi(p + 7);
                if (const char *p = std::strstr(meta, "PGTYPE:"))
                    std::sscanf(p + 7, "%31s", pgtype);
                const std::string t = type;
                m_frameBytes = 2352 + 96; // CD_FRAME_SIZE: sector and subcode
                m_dataOffset = t == "MODE1_RAW" ? 16u : t == "MODE2_RAW" ? 24u : (t == "MODE2_FORM_MIX" || t == "MODE2") ? 8u : 0u;
                if (t == "AUDIO")
                    return "That .chd holds a music CD, not the game. Make it from your WWE Crush Hour disc again.";
                if (pgtype[0] == 'V') // the pregap's frames are in the image, before the track's data
                    m_firstFrame = static_cast<uint32_t>(std::max(0, pregap));
            }
            return "";
        }

        bool read(uint64_t offset, void *out, size_t size)
        {
            if (!m_chd)
            {
                return _fseeki64(m_file, static_cast<long long>(offset), SEEK_SET) == 0 &&
                       std::fread(out, 1, size, m_file) == size;
            }
            auto *dst = static_cast<uint8_t *>(out);
            while (size > 0)
            {
                const uint64_t sector = offset / kSector;
                const uint32_t within = static_cast<uint32_t>(offset % kSector);
                const uint64_t pos = (sector + m_firstFrame) * m_frameBytes + m_dataOffset + within;
                const uint64_t hunk = pos / m_hunkBytes;
                const uint32_t inHunk = static_cast<uint32_t>(pos % m_hunkBytes);
                if (hunk >= m_totalHunks)
                    return false;
                if (hunk != m_hunkIndex)
                {
                    if (chd_read(m_chd, static_cast<uint32_t>(hunk), m_hunk.data()) != CHDERR_NONE)
                        return false;
                    m_hunkIndex = hunk;
                }
                const size_t n = std::min<size_t>({size, static_cast<size_t>(kSector - within), static_cast<size_t>(m_hunkBytes - inHunk)});
                std::memcpy(dst, m_hunk.data() + inHunk, n);
                dst += n;
                offset += n;
                size -= n;
            }
            return true;
        }

    private:
        FILE *m_file = nullptr;
        chd_file *m_chd = nullptr;
        std::vector<uint8_t> m_hunk;
        uint64_t m_hunkIndex = ~0ull;
        uint32_t m_hunkBytes = 0, m_totalHunks = 0;
        uint32_t m_frameBytes = 2048, m_dataOffset = 0, m_firstFrame = 0;
    };

    bool isoRead(DiscImage &iso, uint64_t offset, void *out, size_t size) { return iso.read(offset, out, size); }

    // One ISO 9660 directory and everything below it.
    bool isoWalk(DiscImage &iso, uint32_t lba, uint32_t size, const fs::path &rel, std::vector<IsoFile> &out, int depth)
    {
        if (depth > 16 || size == 0 || size > (16u << 20))
            return false;
        std::vector<uint8_t> dir(size);
        if (!isoRead(iso, static_cast<uint64_t>(lba) * kSector, dir.data(), size))
            return false;
        for (size_t p = 0; p < size;)
        {
            const uint8_t len = dir[p];
            if (len == 0) // records never cross a sector: the rest of this one is empty
            {
                p = (p / kSector + 1) * kSector;
                continue;
            }
            if (len < 34 || p + len > size || 33u + dir[p + 32] > len)
                return false;
            const uint8_t *r = &dir[p];
            p += len;
            const uint8_t nameLen = r[32];
            if (nameLen == 1 && (r[33] == 0 || r[33] == 1)) // "." and ".."
                continue;
            std::string name(reinterpret_cast<const char *>(r + 33), nameLen);
            name = name.substr(0, name.find(';')); // "SLUS_203.85;1"
            if (!name.empty() && name.back() == '.')
                name.pop_back();
            if (name.empty() || name == "." || name == ".." || name.find_first_of("/\\:") != std::string::npos)
                return false;
            if (r[25] & 2)
            {
                if (!isoWalk(iso, isoLe32(r + 2), isoLe32(r + 10), rel / name, out, depth + 1))
                    return false;
            }
            else
                out.push_back({rel / name, isoLe32(r + 2), isoLe32(r + 10)});
        }
        return true;
    }

    void prepareSay(const std::string &line)
    {
        std::fputs(line.c_str(), stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
    }

    void prepareProgress(double done, const std::string &text)
    {
        char num[32];
        std::snprintf(num, sizeof(num), "%.3f", std::clamp(done, 0.0, 1.0));
        prepareSay(std::string("progress ") + num + " " + text);
    }

    bool prepareIsDone(const fs::path &to)
    {
        std::error_code ec;
        std::ifstream marker(to / kPrepareMarker);
        std::string line;
        std::getline(marker, line);
        return line == kPrepareVersion && fs::file_size(to / "SLUS_203.85", ec) == kElfSize && !ec;
    }

    int runPrepare(const std::vector<std::wstring> &args)
    {
        fs::path to, game;
        for (size_t i = 0; i < args.size(); ++i)
        {
            const std::wstring &a = args[i];
            if (a == L"--to" && i + 1 < args.size())
                to = args[++i];
            else if (a.rfind(L"--to=", 0) == 0)
                to = a.substr(5);
            else if (a == L"--game" && i + 1 < args.size())
                game = args[++i];
            else if (a.rfind(L"--game=", 0) == 0)
                game = a.substr(7);
        }
        if (to.empty())
        {
            prepareSay("Setup needs --to <folder>: where to put the game's files.");
            return 2;
        }
        std::error_code ec;
        to = fs::absolute(to, ec);
        if (prepareIsDone(to))
        {
            prepareProgress(1.0, "Already built");
            return 0;
        }
        if (game.empty())
        {
            prepareSay("Choose your WWE Crush Hour disc image (.iso or .chd) to set the game up.");
            return 2;
        }

        prepareProgress(0.0, "Reading your disc image");
        DiscImage iso;
        if (const std::string why = iso.open(game); !why.empty())
        {
            prepareSay("wrong-input game " + why);
            return 2;
        }
        uint8_t pvd[kSector];
        if (!isoRead(iso, 16ull * kSector, pvd, kSector) || pvd[0] != 1 || std::memcmp(pvd + 1, "CD001", 5) != 0)
        {
            prepareSay("wrong-input game That isn't a PlayStation 2 disc image. Choose the .iso or .chd of your WWE Crush Hour disc.");
            return 2;
        }
        std::vector<IsoFile> files;
        if (!isoWalk(iso, isoLe32(pvd + 156 + 2), isoLe32(pvd + 156 + 10), fs::path(), files, 0))
        {
            prepareSay("wrong-input game The disc image is damaged or incomplete. Make it from your disc again.");
            return 7;
        }
        const auto elf = std::find_if(files.begin(), files.end(), [](const IsoFile &f) { return f.rel == fs::path("SLUS_203.85"); });
        if (elf == files.end())
        {
            prepareSay("wrong-input game That is another game. This port needs WWE Crush Hour for the PlayStation 2, USA release (SLUS-20385).");
            return 3;
        }
        if (elf->size != kElfSize)
        {
            prepareSay("wrong-input game That is another release of WWE Crush Hour. This port needs the USA release (SLUS-20385).");
            return 3;
        }

        uint64_t total = 0;
        for (const IsoFile &f : files)
            total += f.size;
        fs::create_directories(to, ec);
        const fs::space_info space = fs::space(to, ec);
        if (!ec && space.available < total + (64ull << 20))
        {
            char need[64];
            std::snprintf(need, sizeof(need), "%.1f GB", static_cast<double>(total + (64ull << 20)) / 1e9);
            prepareSay(std::string("There is not enough room on that drive. The game's files need ") + need + ".");
            return 5;
        }

        // A run that was cut short left no marker: this run writes every file again.
        fs::remove(to / kPrepareMarker, ec);
        std::vector<char> buf(4u << 20);
        uint64_t copied = 0;
        double shown = -1.0;
        for (size_t n = 0; n < files.size(); ++n)
        {
            const IsoFile &f = files[n];
            const fs::path dest = to / f.rel;
            fs::create_directories(dest.parent_path(), ec);
            fs::permissions(dest, fs::perms::owner_write, fs::perm_options::add, ec); // an older read-only copy
            std::ofstream out(dest, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                prepareSay("Windows does not let the game's files be written to that folder.");
                return 4;
            }
            for (uint32_t left = f.size, at = 0; left > 0;)
            {
                const uint32_t chunk = std::min<uint32_t>(left, static_cast<uint32_t>(buf.size()));
                if (!isoRead(iso, static_cast<uint64_t>(f.lba) * kSector + at, buf.data(), chunk))
                {
                    prepareSay("wrong-input game The disc image is damaged or incomplete. Make it from your disc again.");
                    return 7;
                }
                if (!out.write(buf.data(), chunk))
                {
                    prepareSay("Writing the game's files failed. Is the drive full?");
                    return 5;
                }
                left -= chunk;
                at += chunk;
                copied += chunk;
                const double done = total ? static_cast<double>(copied) / static_cast<double>(total) : 1.0;
                if (done - shown >= 0.01)
                {
                    shown = done;
                    prepareProgress(done * 0.99, "Copying the game from your disc (" + std::to_string(n + 1) + " of " +
                                                     std::to_string(files.size()) + " files)");
                }
            }
        }
        std::ofstream marker(to / kPrepareMarker, std::ios::trunc);
        marker << kPrepareVersion << '\n';
        marker.close();
        if (!marker)
        {
            prepareSay("Windows does not let the game's files be written to that folder.");
            return 4;
        }
        prepareProgress(1.0, "Done");
        return 0;
    }

    [[maybe_unused]] const int g_prepareRun = []
    {
        int argc = 0;
        LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (!argv)
            return 0;
        const std::vector<std::wstring> args(argv + 1, argv + argc);
        LocalFree(argv);
        if (std::find(args.begin(), args.end(), std::wstring(L"--prepare")) == args.end())
            return 0;
        const int code = runPrepare(args);
        std::fflush(stdout);
        std::_Exit(code);
    }();
}
