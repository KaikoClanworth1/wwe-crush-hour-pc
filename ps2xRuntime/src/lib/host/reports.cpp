// Problem reports and suggestions ("Kaiko's Ports", port/docs/reports.md).
//
// A window of its own (F3, or "Report a problem" on the mod menu's SETTINGS page) with three pages: report a problem,
// suggest an idea, and the reports sent from this PC with their answers. Nothing is sent before the player presses
// Send. The window runs on its own thread, so it still works while the game hangs; requests run on worker threads.
//
// Sent with a problem: the player's texts and pictures, the port's version, Windows version, graphics card, the settings
// file, the mods that are on, and the logs of this and the previous run (the previous one holds the crash, if any).
// The Windows user name, the PC's name and the user folder are taken out of all of it. No game files.
//
// Also here: the session log. The release build has no console, so its output goes to
// <save folder>\logs\game.log (the run before: game.prev.log).
//
// The receipts (id + secret, the only way to see an answer) are kept in <save folder>\reports\receipts.txt.
//
// PS2X_REPORT_BASE=http://127.0.0.1:<port>/svr sends to a server on this PC instead (no other address is taken). Hidden
// test runs (PS2X_BACKGROUND) never contact the real server.

#include "host/win32_host.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <d3d11.h>
#include <dxgi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <winhttp.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <io.h>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <share.h>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace ps2host
{
    // win32_host.cpp: the next game picture (without the FPS counter and the mod menu), RGBA rows, on the GS thread.
    void requestGamePicture(std::function<void(std::vector<uint8_t> &&, uint32_t, uint32_t)> done);
}

namespace
{
    using Microsoft::WRL::ComPtr;
    namespace fs = std::filesystem;

    constexpr const char *kBase = "https://sho-ti.me/svr";
    constexpr const char *kPort = "wwe-crush-hour";
    constexpr const char *kVersion = "0.0.3"; // the release's number (port/release/README.txt)
    constexpr size_t kMaxPictures = 5;
    constexpr size_t kMaxPictureBytes = 5u << 20;
    constexpr size_t kLogTail = 2u << 20; // of each log

    // ------------------------------------------------------------------------------------------------ text
    std::wstring widen(const std::string &s)
    {
        if (s.empty())
            return {};
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring w(static_cast<size_t>(std::max(0, n)), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
        return w;
    }

    std::string narrow(const std::wstring &w)
    {
        if (w.empty())
            return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        std::string s(static_cast<size_t>(std::max(0, n)), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
        return s;
    }

    std::string trim(const std::string &s)
    {
        const auto b = s.find_first_not_of(" \t\r\n");
        if (b == std::string::npos)
            return {};
        return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
    }

    // At most n bytes, not cut inside a UTF-8 character.
    std::string clip(const std::string &s, size_t n)
    {
        if (s.size() <= n)
            return s;
        while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0u) == 0x80u)
            --n;
        return s.substr(0, n);
    }

    std::string readFile(const fs::path &p, size_t tail = ~size_t(0))
    {
        std::ifstream in(p, std::ios::binary);
        if (!in)
            return {};
        in.seekg(0, std::ios::end);
        const auto size = static_cast<size_t>(std::max<std::streamoff>(0, in.tellg()));
        const size_t n = std::min(size, tail);
        in.seekg(static_cast<std::streamoff>(size - n));
        std::string s(n, '\0');
        in.read(s.data(), static_cast<std::streamsize>(n));
        s.resize(static_cast<size_t>(std::max<std::streamsize>(0, in.gcount())));
        return s;
    }

    // ------------------------------------------------------------------------------------------------ JSON
    struct Json
    {
        enum Type { kNull, kBool, kNumber, kString, kArray, kObject } type = kNull;
        std::string text; // a string's text, or a number as written
        bool yes = false;
        std::vector<Json> items;
        std::map<std::string, Json> fields;

        const Json &operator[](const char *key) const
        {
            static const Json s_none;
            const auto it = fields.find(key);
            return it == fields.end() ? s_none : it->second;
        }
        int number() const { return type == kNumber ? std::atoi(text.c_str()) : 0; }
    };

    class JsonReader
    {
    public:
        explicit JsonReader(const std::string &s) : s_(s) {}
        bool read(Json &out)
        {
            if (!value(out, 0))
                return false;
            space();
            return p_ == s_.size();
        }

    private:
        void space()
        {
            while (p_ < s_.size() && std::strchr(" \t\r\n", s_[p_]) && s_[p_])
                ++p_;
        }
        bool word(const char *w)
        {
            const size_t n = std::strlen(w);
            if (s_.compare(p_, n, w) != 0)
                return false;
            p_ += n;
            return true;
        }
        bool hex4(uint32_t &v)
        {
            v = 0;
            for (int i = 0; i < 4; ++i, ++p_)
            {
                if (p_ >= s_.size())
                    return false;
                const char c = s_[p_];
                const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
                if (d < 0)
                    return false;
                v = v * 16u + static_cast<uint32_t>(d);
            }
            return true;
        }
        bool string(std::string &out)
        {
            if (p_ >= s_.size() || s_[p_] != '"')
                return false;
            ++p_;
            while (p_ < s_.size() && s_[p_] != '"')
            {
                char c = s_[p_++];
                if (c != '\\')
                {
                    out += c;
                    continue;
                }
                if (p_ >= s_.size())
                    return false;
                c = s_[p_++];
                switch (c)
                {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b':
                case 'f': break;
                case 'u':
                {
                    uint32_t v = 0, lo = 0;
                    if (!hex4(v))
                        return false;
                    if (v >= 0xD800u && v < 0xDC00u && s_.compare(p_, 2, "\\u") == 0)
                    {
                        p_ += 2;
                        if (!hex4(lo))
                            return false;
                        v = 0x10000u + ((v - 0xD800u) << 10) + ((lo - 0xDC00u) & 0x3FFu);
                    }
                    if (v < 0x80u)
                        out += static_cast<char>(v);
                    else if (v < 0x800u)
                    {
                        out += static_cast<char>(0xC0u | (v >> 6));
                        out += static_cast<char>(0x80u | (v & 0x3Fu));
                    }
                    else if (v < 0x10000u)
                    {
                        out += static_cast<char>(0xE0u | (v >> 12));
                        out += static_cast<char>(0x80u | ((v >> 6) & 0x3Fu));
                        out += static_cast<char>(0x80u | (v & 0x3Fu));
                    }
                    else
                    {
                        out += static_cast<char>(0xF0u | (v >> 18));
                        out += static_cast<char>(0x80u | ((v >> 12) & 0x3Fu));
                        out += static_cast<char>(0x80u | ((v >> 6) & 0x3Fu));
                        out += static_cast<char>(0x80u | (v & 0x3Fu));
                    }
                    break;
                }
                default: out += c; break;
                }
            }
            if (p_ >= s_.size())
                return false;
            ++p_;
            return true;
        }
        bool value(Json &out, int depth)
        {
            space();
            if (p_ >= s_.size() || depth > 16)
                return false;
            const char c = s_[p_];
            if (c == '"')
            {
                out.type = Json::kString;
                return string(out.text);
            }
            if (c == '{' || c == '[')
            {
                const char end = c == '{' ? '}' : ']';
                out.type = c == '{' ? Json::kObject : Json::kArray;
                ++p_;
                space();
                if (p_ < s_.size() && s_[p_] == end)
                {
                    ++p_;
                    return true;
                }
                while (true)
                {
                    std::string key;
                    space();
                    if (c == '{')
                    {
                        if (!string(key))
                            return false;
                        space();
                        if (p_ >= s_.size() || s_[p_++] != ':')
                            return false;
                    }
                    Json v;
                    if (!value(v, depth + 1))
                        return false;
                    if (c == '{')
                        out.fields[key] = std::move(v);
                    else
                        out.items.push_back(std::move(v));
                    space();
                    if (p_ >= s_.size())
                        return false;
                    const char next = s_[p_++];
                    if (next == end)
                        return true;
                    if (next != ',')
                        return false;
                }
            }
            if (word("true"))
            {
                out.type = Json::kBool;
                out.yes = true;
                return true;
            }
            if (word("false"))
            {
                out.type = Json::kBool;
                return true;
            }
            if (word("null"))
                return true;
            const size_t from = p_;
            while (p_ < s_.size() && s_[p_] && std::strchr("+-.0123456789eE", s_[p_]))
                ++p_;
            out.type = Json::kNumber;
            out.text = s_.substr(from, p_ - from);
            return p_ > from;
        }

        const std::string &s_;
        size_t p_ = 0;
    };

    std::string quote(const std::string &s)
    {
        std::string o = "\"";
        for (const unsigned char c : s)
        {
            if (c == '"' || c == '\\')
            {
                o += '\\';
                o += static_cast<char>(c);
            }
            else if (c < 32)
            {
                char b[8];
                std::snprintf(b, sizeof(b), "\\u%04x", c);
                o += b;
            }
            else
                o += static_cast<char>(c);
        }
        return o + "\"";
    }

    std::string object(const std::vector<std::pair<const char *, std::string>> &fields)
    {
        std::string o = "{";
        for (const auto &[k, v] : fields)
            if (!v.empty())
                o += (o.size() > 1 ? ", " : "") + quote(k) + ": " + quote(v);
        return o + "}";
    }

    // ------------------------------------------------------------------------------------------------ server
    bool testRun()
    {
        const char *bg = std::getenv("PS2X_BACKGROUND");
        return bg && *bg && *bg != '0';
    }

    // The server's address; empty when this run may not contact one.
    std::string serverBase()
    {
        if (const char *v = std::getenv("PS2X_REPORT_BASE"); v && *v)
        {
            const std::string base = v;
            return base.rfind("http://127.0.0.1:", 0) == 0 && base.find('@') == std::string::npos ? base : std::string();
        }
        return testRun() ? std::string() : std::string(kBase);
    }

    struct Answer
    {
        int status = 0; // HTTP status, 0 = no answer
        Json json;
        std::string error; // what to show the player; empty = fine
        bool ok() const { return error.empty(); }
    };

    Answer post(const std::string &path, const std::string &type, const std::string &body)
    {
        Answer a;
        const std::string base = serverBase();
        if (base.empty())
        {
            a.error = "This is a test run: no report server is set.";
            return a;
        }
        const std::wstring url = widen(base + path + "?port=" + kPort), header = L"Content-Type: " + widen(type);
        wchar_t host[256], urlPath[1024];
        URL_COMPONENTS u{};
        u.dwStructSize = sizeof(u);
        u.lpszHostName = host;
        u.dwHostNameLength = 256;
        u.lpszUrlPath = urlPath;
        u.dwUrlPathLength = 1024;
        std::string text;
        if (WinHttpCrackUrl(url.c_str(), 0, 0, &u))
        {
            const std::wstring agent = L"WWECrushHourPC/" + widen(kVersion);
            HINTERNET s = WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
            HINTERNET c = s ? WinHttpConnect(s, host, u.nPort, 0) : nullptr;
            HINTERNET r = c ? WinHttpOpenRequest(c, L"POST", urlPath, nullptr, nullptr, nullptr,
                                                 u.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
                            : nullptr;
            if (r)
            {
                DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
                WinHttpSetOption(r, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof(never));
                WinHttpSetTimeouts(r, 10000, 15000, 120000, 120000);
                if (WinHttpSendRequest(r, header.c_str(), static_cast<DWORD>(-1), const_cast<char *>(body.data()),
                                       static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0) &&
                    WinHttpReceiveResponse(r, nullptr))
                {
                    DWORD status = 0, n = sizeof(status);
                    WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &n, nullptr);
                    a.status = static_cast<int>(status);
                    char buf[4096];
                    while (text.size() < (4u << 20) && WinHttpReadData(r, buf, sizeof(buf), &n) && n)
                        text.append(buf, n);
                }
            }
            for (HINTERNET h : {r, c, s})
                if (h)
                    WinHttpCloseHandle(h);
        }
        // A body that isn't the server's JSON comes from something in front of it (a proxy, a login page).
        Json j;
        const bool good = JsonReader(text).read(j) && j.type == Json::kObject;
        if (good)
            a.json = std::move(j);
        if (a.status == 200 && good && a.json["ok"].yes)
            return a;
        if (good && !a.json["error"].text.empty())
            a.error = clip(a.json["error"].text, 400);
        else if (a.status == 0)
            a.error = "No connection to the report server. Check your internet connection and try again.";
        else if (a.status == 413)
            a.error = "That is too large to send. Remove a picture and try again.";
        else
            a.error = "The report server can't be reached properly right now (" + std::to_string(a.status) + "). Try again later.";
        return a;
    }

    struct Part
    {
        std::string name, data;
    };

    Answer postForm(const std::string &path, const std::vector<Part> &parts)
    {
        std::random_device rd;
        char edge[64];
        std::snprintf(edge, sizeof(edge), "----wch%08x%08x%08x%08x", rd(), rd(), rd(), rd());
        std::string body;
        for (const Part &p : parts)
            body += std::string("--") + edge + "\r\nContent-Disposition: form-data; name=\"" + p.name + "\"; filename=\"" +
                    p.name + "\"\r\n\r\n" + p.data + "\r\n";
        body += std::string("--") + edge + "--\r\n";
        return post(path, std::string("multipart/form-data; boundary=") + edge, body);
    }

    // ------------------------------------------------------------------------------------------------ what is sent
    std::string lowerAscii(std::string s)
    {
        for (char &c : s)
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c + 32);
        return s;
    }

    void replaceAll(std::string &s, const std::string &what, const std::string &with, bool wholeWord)
    {
        if (what.size() < 2)
            return;
        const std::string low = lowerAscii(s), key = lowerAscii(what);
        auto wordChar = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || (static_cast<unsigned char>(c) & 0x80u); };
        std::string out;
        size_t p = 0;
        while (true)
        {
            const size_t q = low.find(key, p);
            if (q == std::string::npos)
                break;
            const bool inside = wholeWord && ((q > 0 && wordChar(low[q - 1])) || (q + key.size() < low.size() && wordChar(low[q + key.size()])));
            out.append(s, p, q - p);
            if (inside)
                out.append(s, q, key.size());
            else
                out += with;
            p = q + key.size();
        }
        out.append(s, p, std::string::npos);
        s = std::move(out);
    }

    // Takes the user folder, the Windows user name and the PC's name out of a log. (The log's paths are in the ANSI
    // code page or UTF-8, so both spellings are looked for.)
    std::string scrub(std::string s)
    {
        wchar_t buf[512];
        DWORD n = 512;
        std::vector<std::pair<std::wstring, const char *>> names;
        if (GetEnvironmentVariableW(L"USERPROFILE", buf, 512) > 0)
        {
            const std::wstring home = buf;
            names.emplace_back(home, "<user folder>");
            std::wstring slashes = home;
            std::replace(slashes.begin(), slashes.end(), L'\\', L'/');
            names.emplace_back(slashes, "<user folder>");
            names.emplace_back(fs::path(home).filename().wstring(), "<user>");
        }
        if (GetUserNameW(buf, &n))
            names.emplace_back(buf, "<user>");
        n = 512;
        if (GetComputerNameW(buf, &n))
            names.emplace_back(buf, "<pc>");
        for (size_t i = 0; i < names.size(); ++i)
        {
            const bool word = std::strcmp(names[i].second, "<user folder>") != 0;
            const std::string utf8 = narrow(names[i].first);
            replaceAll(s, utf8, names[i].second, word);
            char ansi[1024];
            const int len = WideCharToMultiByte(CP_ACP, 0, names[i].first.c_str(), -1, ansi, sizeof(ansi), nullptr, nullptr);
            if (len > 1 && utf8 != ansi)
                replaceAll(s, ansi, names[i].second, word);
        }
        return s;
    }

    std::string windowsVersion()
    {
        RTL_OSVERSIONINFOW v{};
        v.dwOSVersionInfoSize = sizeof(v);
        using Fn = LONG(WINAPI *)(RTL_OSVERSIONINFOW *);
        if (const auto fn = reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")))
            fn(&v);
        return std::to_string(v.dwMajorVersion) + "." + std::to_string(v.dwMinorVersion) + "." + std::to_string(v.dwBuildNumber);
    }

    // "0.0.1 (build 2026-12-16)": the day the running program was linked.
    std::string portVersion()
    {
        const auto *base = reinterpret_cast<const uint8_t *>(GetModuleHandleW(nullptr));
        const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
        const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
        const std::time_t t = nt->FileHeader.TimeDateStamp;
        std::tm tm{};
        char day[32] = "";
        if (gmtime_s(&tm, &t) == 0)
            std::strftime(day, sizeof(day), " (build %Y-%m-%d)", &tm);
        return std::string(kVersion) + day;
    }

    std::string systemText()
    {
        std::string t = "WWE Crush Hour PC " + portVersion() + "\r\nWindows " + windowsVersion() + "\r\n";
        if (ID3D11Device *dev = ps2host::device())
        {
            ComPtr<IDXGIDevice> dxgi;
            ComPtr<IDXGIAdapter> adapter;
            DXGI_ADAPTER_DESC d{};
            if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
                SUCCEEDED(adapter->GetDesc(&d)))
            {
                LARGE_INTEGER drv{};
                adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &drv);
                char v[64];
                std::snprintf(v, sizeof(v), "%u.%u.%u.%u", HIWORD(drv.HighPart), LOWORD(drv.HighPart), HIWORD(drv.LowPart), LOWORD(drv.LowPart));
                t += "Graphics card: " + narrow(d.Description) + ", " + std::to_string(d.DedicatedVideoMemory >> 20) + " MB, driver " + v + "\r\n";
            }
        }
        MEMORYSTATUSEX m{};
        m.dwLength = sizeof(m);
        GlobalMemoryStatusEx(&m);
        t += "Memory: " + std::to_string(m.ullTotalPhys >> 20) + " MB, " + std::to_string(m.ullAvailPhys >> 20) + " MB free\r\n";
        t += "Processors: " + std::to_string(std::thread::hardware_concurrency()) + "\r\n";
        t += "Screen: " + std::to_string(GetSystemMetrics(SM_CXSCREEN)) + "x" + std::to_string(GetSystemMetrics(SM_CYSCREEN)) + "\r\n";
        const fs::path ini = ps2host::configPath();
        if (!ini.empty())
        {
            t += "\r\n--- " + ini.filename().string() + "\r\n" + readFile(ini, 64u << 10);
            t += "\r\n--- Mods/enabled.txt\r\n" + readFile(ini.parent_path() / "Mods" / "enabled.txt", 16u << 10);
        }
        return t;
    }

    fs::path dataFolder(const wchar_t *sub)
    {
        fs::path base = ps2host::saveDirectory();
        if (base.empty())
            base = ps2host::configPath().parent_path();
        base /= sub;
        std::error_code ec;
        fs::create_directories(base, ec);
        return base;
    }

    // The lines the crash filter (win32_host.cpp) wrote, from the newest log that has them.
    std::string crashText(const std::string &log)
    {
        const size_t at = log.rfind("[crash] code=");
        if (at == std::string::npos)
            return {};
        std::string out;
        size_t p = at;
        while (p < log.size() && log.compare(p, 7, "[crash]") == 0)
        {
            size_t e = log.find('\n', p);
            e = e == std::string::npos ? log.size() : e + 1;
            out.append(log, p, e - p);
            p = e;
        }
        return out;
    }

    // One line that is the same for the same crash. The server takes all numbers out of it, so the crash's place
    // (the first stack entries' offsets) is written in letters, g = 0 .. v = 15.
    std::string crashSignature(const std::string &crash)
    {
        std::string line = "crash";
        size_t p = crash.find("code=0x");
        auto letters = [&](size_t from)
        {
            std::string w;
            for (size_t i = from; i < crash.size() && std::isxdigit(static_cast<unsigned char>(crash[i])); ++i)
            {
                const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(crash[i])));
                w += static_cast<char>('g' + (c <= '9' ? c - '0' : c - 'a' + 10));
            }
            return w;
        };
        if (p != std::string::npos)
            line += " " + letters(p + 7);
        int frames = 0;
        for (p = crash.find('#'); p != std::string::npos && frames < 3; p = crash.find('#', p + 1), ++frames)
        {
            const size_t name = crash.find(' ', p), plus = crash.find("+0x", p), end = crash.find('\n', p);
            if (name == std::string::npos || plus == std::string::npos || name > plus || (end != std::string::npos && plus > end))
                break;
            line += " " + crash.substr(name + 1, plus - name - 1) + "+" + letters(plus + 3);
        }
        return clip(line, 190);
    }

    std::string storeZip(const std::vector<std::pair<std::string, std::string>> &files) // not compressed
    {
        auto n = [](uint32_t v, int bytes)
        {
            std::string s;
            for (; bytes > 0; --bytes, v >>= 8)
                s += static_cast<char>(v & 0xFFu);
            return s;
        };
        std::string data, dir;
        for (const auto &[name, text] : files)
        {
            uint32_t crc = ~0u;
            for (const unsigned char c : text)
            {
                crc ^= c;
                for (int k = 0; k < 8; ++k)
                    crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
            }
            const uint32_t size = static_cast<uint32_t>(text.size()), at = static_cast<uint32_t>(data.size());
            const std::string same = n(20, 2) + n(0, 2) + n(0, 2) + n(0, 2) + n(0x21, 2) + n(~crc, 4) + n(size, 4) + n(size, 4) +
                                     n(static_cast<uint32_t>(name.size()), 2) + n(0, 2);
            data += "PK\x03\x04" + same + name + text;
            dir += "PK\x01\x02" + n(20, 2) + same + n(0, 2) + n(0, 2) + n(0, 2) + n(0, 4) + n(at, 4) + name;
        }
        const uint32_t count = static_cast<uint32_t>(files.size());
        return data + dir + "PK\x05\x06" + n(0, 4) + n(count, 2) + n(count, 2) + n(static_cast<uint32_t>(dir.size()), 4) +
               n(static_cast<uint32_t>(data.size()), 4) + n(0, 2);
    }

    // ------------------------------------------------------------------------------------------------ pictures
    // Any picture Windows can read, or raw RGBA pixels -> a JPEG of at most 1920 pixels a side. A picture file is
    // always written anew: that drops its hidden data (the place and the camera of a phone's photo).
    std::string encodeJpeg(IWICImagingFactory *wic, IWICBitmapSource *src)
    {
        UINT w = 0, h = 0;
        if (!src || FAILED(src->GetSize(&w, &h)) || !w || !h)
            return {};
        ComPtr<IWICBitmapSource> cur = src;
        const double k = std::min(1.0, 1920.0 / static_cast<double>(std::max(w, h)));
        if (k < 1.0)
        {
            ComPtr<IWICBitmapScaler> scaler;
            w = std::max(1u, static_cast<UINT>(w * k));
            h = std::max(1u, static_cast<UINT>(h * k));
            if (FAILED(wic->CreateBitmapScaler(&scaler)) || FAILED(scaler->Initialize(cur.Get(), w, h, WICBitmapInterpolationModeFant)))
                return {};
            cur = scaler;
        }
        ComPtr<IWICFormatConverter> conv;
        if (FAILED(wic->CreateFormatConverter(&conv)) ||
            FAILED(conv->Initialize(cur.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
            return {};
        ComPtr<IStream> stream;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IPropertyBag2> bag;
        if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc)) ||
            FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) || FAILED(enc->CreateNewFrame(&frame, &bag)))
            return {};
        PROPBAG2 opt{};
        wchar_t quality[] = L"ImageQuality";
        opt.pstrName = quality;
        VARIANT v{};
        v.vt = VT_R4;
        v.fltVal = 0.9f;
        bag->Write(1, &opt, &v);
        WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
        if (FAILED(frame->Initialize(bag.Get())) || FAILED(frame->SetSize(w, h)) || FAILED(frame->SetPixelFormat(&fmt)) ||
            FAILED(frame->WriteSource(conv.Get(), nullptr)) || FAILED(frame->Commit()) || FAILED(enc->Commit()))
            return {};
        HGLOBAL mem = nullptr;
        STATSTG st{};
        if (FAILED(GetHGlobalFromStream(stream.Get(), &mem)) || FAILED(stream->Stat(&st, STATFLAG_NONAME)))
            return {};
        std::string out;
        if (const void *p = GlobalLock(mem))
        {
            out.assign(static_cast<const char *>(p), static_cast<size_t>(st.cbSize.QuadPart));
            GlobalUnlock(mem);
        }
        return out.size() <= kMaxPictureBytes ? out : std::string();
    }

    ComPtr<IWICImagingFactory> wicFactory()
    {
        ComPtr<IWICImagingFactory> wic;
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
        return wic;
    }

    std::string pictureFromFile(const std::wstring &path)
    {
        const auto wic = wicFactory();
        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> frame;
        if (!wic || FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) ||
            FAILED(dec->GetFrame(0, &frame)))
            return {};
        return encodeJpeg(wic.Get(), frame.Get());
    }

    std::string pictureFromPixels(std::vector<uint8_t> &px, uint32_t w, uint32_t h)
    {
        for (size_t i = 3; i < px.size(); i += 4)
            px[i] = 255;
        const auto wic = wicFactory();
        ComPtr<IWICBitmap> bmp;
        if (!wic || FAILED(wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppRGBA, w * 4u, static_cast<UINT>(px.size()), px.data(), &bmp)))
            return {};
        return encodeJpeg(wic.Get(), bmp.Get());
    }

    // ------------------------------------------------------------------------------------------------ receipts
    struct Receipt
    {
        std::string id, secret, kind, title;
        Json state; // the server's last answer (empty until asked)
    };

    fs::path receiptsPath() { return dataFolder(L"reports") / L"receipts.txt"; }

    std::vector<Receipt> readReceipts() // the newest first
    {
        std::vector<Receipt> out;
        std::ifstream in(receiptsPath(), std::ios::binary);
        std::string line;
        while (std::getline(in, line))
        {
            std::vector<std::string> f;
            size_t p = 0;
            for (size_t q; (q = line.find('\t', p)) != std::string::npos && f.size() < 3; p = q + 1)
                f.push_back(line.substr(p, q - p));
            f.push_back(trim(line.substr(p)));
            if (f.size() == 4 && !f[0].empty() && f[0][0] != '#' && !f[1].empty())
                out.insert(out.begin(), Receipt{f[0], f[1], f[2], f[3], {}});
        }
        return out;
    }

    bool keepReceipt(const Receipt &r)
    {
        std::string title = r.title;
        for (char &c : title)
            if (static_cast<unsigned char>(c) < 32)
                c = ' ';
        std::ofstream out(receiptsPath(), std::ios::binary | std::ios::app);
        out << r.id << '\t' << r.secret << '\t' << r.kind << '\t' << title << "\r\n";
        out.flush();
        return static_cast<bool>(out);
    }

    // ------------------------------------------------------------------------------------------------ the window
    enum Page { kProblem, kIdea, kMine, kPages };
    enum Id
    {
        kTabProblem = 100, kTabIdea, kTabMine,
        kProblemKind = 200, kHappens, kWhat, kBefore, kContact, kLogs, kShot, kAddFile, kRemovePicture, kSend,
        kIdeaTitle = 300, kIdeaText, kIdeaContact, kIdeaSend,
        kList = 400, kDetail, kAnswer, kAnswerSend, kRefresh,
        kStatus = 500, kLabel = 600
    };
    constexpr UINT kMsgDone = WM_APP + 1;    // lParam: std::function<void()>*, run on the window's thread
    constexpr UINT kMsgShow = WM_APP + 2;
    constexpr int kWidth = 620, kHeight = 690; // client size at 96 dpi
    constexpr UINT_PTR kShotTimer = 1;

    struct Control
    {
        HWND hwnd;
        int page; // -1 = every page
        RECT at;  // 96 dpi units
    };

    struct Picture
    {
        std::string data, name;
    };

    // All of this is the window thread's.
    HWND g_wnd = nullptr;
    HFONT g_font = nullptr, g_bold = nullptr;
    std::vector<Control> g_controls;
    std::vector<Picture> g_pictures;
    std::vector<Receipt> g_receipts;
    int g_page = kProblem;
    bool g_busy = false;
    HWND g_pictureLabel = nullptr;
    int g_shotWait = 0; // the picture asked for last; 0 = none

    std::mutex g_openMx;
    std::atomic<HWND> g_openWnd{nullptr};
    bool g_started = false;

    HWND item(int id) { return GetDlgItem(g_wnd, id); }

    std::string textOf(int id)
    {
        const HWND h = item(id);
        std::wstring w(static_cast<size_t>(GetWindowTextLengthW(h)) + 1u, L'\0');
        w.resize(static_cast<size_t>(GetWindowTextW(h, w.data(), static_cast<int>(w.size()))));
        std::string s = narrow(w);
        s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
        return trim(s);
    }

    void setText(int id, const std::string &s) // \n line ends
    {
        std::string t;
        for (const char c : s)
        {
            if (c == '\n')
                t += '\r';
            t += c;
        }
        SetWindowTextW(item(id), widen(t).c_str());
    }

    void status(const std::string &s) { setText(kStatus, s); }

    // Work on a worker thread, then `done` with its result on the window's thread.
    template <class T> void later(std::function<T()> work, std::function<void(T &)> done)
    {
        const HWND wnd = g_wnd;
        std::thread([wnd, work = std::move(work), done = std::move(done)]()
        {
            auto result = std::make_shared<T>(work());
            auto *call = new std::function<void()>([result, done]() { done(*result); });
            if (!PostMessageW(wnd, kMsgDone, 0, reinterpret_cast<LPARAM>(call)))
                delete call;
        }).detach();
    }

    void setBusy(bool busy)
    {
        g_busy = busy;
        for (const int id : {static_cast<int>(kSend), static_cast<int>(kIdeaSend), static_cast<int>(kRefresh)})
            EnableWindow(item(id), !busy);
        if (busy)
            EnableWindow(item(kAnswerSend), FALSE);
    }

    void showPictures()
    {
        std::string t = g_pictures.empty() ? "No pictures added (up to 5)." : std::to_string(g_pictures.size()) + " of 5: ";
        for (size_t i = 0; i < g_pictures.size(); ++i)
            t += (i ? ", " : "") + g_pictures[i].name;
        SetWindowTextW(g_pictureLabel, widen(t).c_str());
        EnableWindow(item(kRemovePicture), !g_pictures.empty());
        EnableWindow(item(kShot), g_pictures.size() < kMaxPictures && !g_shotWait);
        EnableWindow(item(kAddFile), g_pictures.size() < kMaxPictures);
    }

    // --- my reports
    std::string stateText(const Receipt &r)
    {
        const std::string &s = r.state["state"].text, &v = r.state["version"].text;
        const bool idea = r.kind == "suggestion";
        if (s.empty()) return "not checked yet";
        if (s == "looking") return "We're looking at it";
        if (s == "needs_info") return "We have a question";
        if (s == "replied") return "Your answer was sent";
        if (s == "fixed") return (idea ? "Done" : "Fixed") + (v.empty() ? std::string() : " in " + v);
        if (s == "planned") return "Planned";
        if (s == "not_planned") return "Not planned";
        if (s == "done" || s == "duplicate") return "Closed";
        if (s == "unknown") return "Deleted";
        return "We have it";
    }

    void showReceipt()
    {
        const int i = ListBox_GetCurSel(item(kList));
        if (i < 0 || i >= static_cast<int>(g_receipts.size()))
        {
            setText(kDetail, g_receipts.empty() ? "You haven't sent anything from this PC yet." : "Pick a report above.");
            EnableWindow(item(kAnswer), FALSE);
            EnableWindow(item(kAnswerSend), FALSE);
            return;
        }
        const Receipt &r = g_receipts[static_cast<size_t>(i)];
        std::string t = r.title + "\n" + stateText(r) + ".";
        for (const char *key : {"question", "note"})
            if (!r.state[key].text.empty())
                t += "\n\n" + std::string(key == std::string("question") ? "Our question: " : "Our note: ") + r.state[key].text;
        if (!r.state["what"].text.empty())
            t += "\n\nYou wrote: " + r.state["what"].text;
        if (!r.state["received"].text.empty())
            t += "\n\nReceived " + r.state["received"].text + ", number " + r.id;
        setText(kDetail, t);
        const std::string &s = r.state["state"].text;
        const bool answer = s == "needs_info" || s == "replied", can = answer || r.state["editable"].yes;
        SetWindowTextW(item(kAnswerSend), answer ? L"Send answer" : L"Add to report");
        EnableWindow(item(kAnswer), can);
        EnableWindow(item(kAnswerSend), can && !g_busy);
    }

    void fillList()
    {
        const HWND list = item(kList);
        const int sel = ListBox_GetCurSel(list);
        ListBox_ResetContent(list);
        for (const Receipt &r : g_receipts)
            {
            const std::wstring line = widen((r.kind == "suggestion" ? "Idea: " : "Problem: ") + r.title + "   -   " + stateText(r));
            SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(line.c_str()));
        }
        ListBox_SetCurSel(list, sel >= 0 && sel < static_cast<int>(g_receipts.size()) ? sel : 0);
        showReceipt();
    }

    // quiet: keep the line the last action wrote.
    void refresh(bool quiet)
    {
        if (g_busy)
            return;
        if (g_receipts.empty())
            g_receipts = readReceipts();
        fillList();
        if (g_receipts.empty())
            return;
        std::string body = "{\"reports\": [";
        for (size_t i = 0; i < g_receipts.size() && i < 100; ++i)
            body += (i ? ", " : "") + object({{"id", g_receipts[i].id}, {"secret", g_receipts[i].secret}});
        body += "]}";
        setBusy(true);
        if (!quiet)
            status("Asking for news...");
        later<Answer>([body]() { return post("/api/reports/status", "application/json", body); },
                      [quiet](Answer &a)
                      {
                          setBusy(false);
                          if (a.ok())
                              for (const Json &j : a.json["reports"].items)
                                  for (Receipt &r : g_receipts)
                                      if (r.id == j["id"].text)
                                          r.state = j;
                          if (!a.ok())
                              status(a.error);
                          else if (!quiet)
                              status("Up to date.");
                          fillList();
                      });
    }

    void sendAnswer()
    {
        const int i = ListBox_GetCurSel(item(kList));
        const std::string text = textOf(kAnswer);
        if (g_busy || i < 0 || i >= static_cast<int>(g_receipts.size()))
            return;
        if (text.empty())
        {
            status("Write something first.");
            return;
        }
        const Receipt &r = g_receipts[static_cast<size_t>(i)];
        const std::string &s = r.state["state"].text;
        const bool answer = s == "needs_info" || s == "replied";
        const std::string json = object({{"id", r.id}, {"secret", r.secret}, {answer ? "text" : "what", clip(text, answer ? 2000 : 4000)}});
        setBusy(true);
        status("Sending...");
        later<Answer>([json, answer]() { return postForm(answer ? "/api/reports/reply" : "/api/reports/edit", {{"report", json}}); },
                      [](Answer &a)
                      {
                          setBusy(false);
                          status(a.ok() ? "Sent. Thank you!" : a.error);
                          if (a.ok())
                          {
                              setText(kAnswer, "");
                              refresh(true);
                          }
                          else
                              showReceipt();
                      });
    }

    void showPage(int page, bool quiet = false)
    {
        g_page = page;
        for (const Control &c : g_controls)
            if (c.page >= 0)
                ShowWindow(c.hwnd, c.page == page ? SW_SHOW : SW_HIDE);
        CheckRadioButton(g_wnd, kTabProblem, kTabMine, kTabProblem + page);
        if (!quiet)
            status("");
        if (page == kMine)
            refresh(quiet);
    }

    struct Sent
    {
        Answer answer;
        Receipt receipt;
        bool kept = false;
    };

    void sent(Sent &s)
    {
        setBusy(false);
        if (!s.answer.ok())
        {
            status(s.answer.error + "\nYour text is still here: press Send to try again.");
            return;
        }
        g_receipts.insert(g_receipts.begin(), s.receipt);
        if (s.receipt.kind == "suggestion")
        {
            setText(kIdeaTitle, "");
            setText(kIdeaText, "");
        }
        else
        {
            setText(kWhat, "");
            setText(kBefore, "");
            g_pictures.clear();
            showPictures();
        }
        showPage(kMine, true);
        ListBox_SetCurSel(item(kList), 0);
        showReceipt();
        status(s.kept ? "Sent. Thank you! Our answer will show up here." : "Sent. Thank you! But this PC couldn't keep the receipt, so the answer won't show up here later.");
    }

    Sent deliver(const std::string &json, std::vector<Part> parts, const std::string &kind, const std::string &title)
    {
        Sent s;
        parts.insert(parts.begin(), Part{"report", json});
        s.answer = postForm("/api/reports", parts);
        if (s.answer.ok())
        {
            s.receipt = Receipt{s.answer.json["id"].text, s.answer.json["secret"].text, kind, title, {}};
            s.kept = keepReceipt(s.receipt);
        }
        return s;
    }

    void sendProblem()
    {
        const int kind = ComboBox_GetCurSel(item(kProblemKind)), happens = ComboBox_GetCurSel(item(kHappens));
        const std::string what = textOf(kWhat);
        if (g_busy)
            return;
        if (kind < 0 || what.empty())
        {
            status(kind < 0 ? "Pick what kind of problem it is." : "Tell us what happened.");
            SetFocus(item(kind < 0 ? kProblemKind : kWhat));
            return;
        }
        const std::string problem = textOf(kProblemKind), often = happens < 0 ? "" : textOf(kHappens);
        const std::string before = textOf(kBefore), contact = textOf(kContact);
        const bool logs = Button_GetCheck(item(kLogs)) == BST_CHECKED;
        const auto pictures = g_pictures;
        setBusy(true);
        status("Sending...");
        later<Sent>([=]()
        {
            std::vector<Part> parts;
            std::string signature;
            if (logs)
            {
                std::fflush(stdout);
                const fs::path folder = dataFolder(L"logs");
                const std::string now = scrub(readFile(folder / L"game.log", kLogTail)), prev = scrub(readFile(folder / L"game.prev.log", kLogTail));
                std::string crash = crashText(now);
                if (crash.empty())
                    crash = crashText(prev);
                std::vector<std::pair<std::string, std::string>> files{{"system.txt", scrub(systemText())}};
                if (!now.empty()) files.emplace_back("game.log", now);
                if (!prev.empty()) files.emplace_back("game.prev.log", prev);
                if (!crash.empty()) files.emplace_back("crash.txt", crash);
                parts.push_back({"zip", storeZip(files)});
                if (kind == 0 && !crash.empty()) // "The game crashed"
                    signature = crashSignature(crash);
            }
            // Without a crash no log line stands for the problem (every run logs some harmless "failed" lines):
            // the player's own first words do, so unrelated reports aren't counted as one.
            if (signature.empty())
                signature = clip(what.substr(0, what.find('\n')), 200);
            for (size_t i = 0; i < pictures.size(); ++i)
                parts.push_back({"image" + std::to_string(i), pictures[i].data});
            const std::string json = object({{"app", "game"}, {"version", portVersion()}, {"platform", "windows"}, {"os", windowsVersion()},
                                             {"problem", problem}, {"happens", often}, {"what", clip(what, 4000)}, {"before", clip(before, 4000)},
                                             {"contact", clip(contact, 200)}, {"signature", signature}});
            return deliver(json, parts, "report", problem);
        }, sent);
    }

    void sendIdea()
    {
        const std::string title = textOf(kIdeaTitle), what = textOf(kIdeaText), contact = textOf(kIdeaContact);
        if (g_busy)
            return;
        if (title.empty() || what.empty())
        {
            status(title.empty() ? "Give your idea a short title." : "Describe your idea.");
            SetFocus(item(title.empty() ? kIdeaTitle : kIdeaText));
            return;
        }
        setBusy(true);
        status("Sending...");
        later<Sent>([=]()
        {
            const std::string json = object({{"kind", "suggestion"}, {"app", "game"}, {"version", portVersion()}, {"platform", "windows"},
                                             {"problem", clip(title, 200)}, {"what", clip(what, 4000)}, {"contact", clip(contact, 200)}});
            return deliver(json, {}, "suggestion", clip(title, 200));
        }, sent);
    }

    void addPicture(const std::string &data, const std::string &name)
    {
        if (data.empty())
            status("That picture can't be used.");
        else if (g_pictures.size() < kMaxPictures)
        {
            g_pictures.push_back({data, name});
            status("Picture added.");
        }
        showPictures();
    }

    void takeGamePicture()
    {
        static int s_number = 0;
        const int number = ++s_number;
        const HWND wnd = g_wnd;
        g_shotWait = number;
        showPictures();
        SetTimer(g_wnd, kShotTimer, 3000, nullptr); // a game that hangs shows no new picture
        ps2host::requestGamePicture([wnd, number](std::vector<uint8_t> &&px, uint32_t w, uint32_t h)
        {
            auto pixels = std::make_shared<std::vector<uint8_t>>(std::move(px));
            auto *call = new std::function<void()>([pixels, w, h, number]()
            {
                if (g_shotWait != number)
                    return;
                g_shotWait = 0;
                KillTimer(g_wnd, kShotTimer);
                addPicture(pictureFromPixels(*pixels, w, h), "game picture");
            });
            if (!PostMessageW(wnd, kMsgDone, 0, reinterpret_cast<LPARAM>(call)))
                delete call;
        });
    }

    void pickPictures()
    {
        ComPtr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))))
            return;
        const COMDLG_FILTERSPEC types[] = {{L"Pictures", L"*.png;*.jpg;*.jpeg;*.bmp;*.webp"}};
        dlg->SetFileTypes(1, types);
        dlg->SetOptions(FOS_ALLOWMULTISELECT | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
        ComPtr<IShellItemArray> items;
        DWORD n = 0;
        if (FAILED(dlg->Show(g_wnd)) || FAILED(dlg->GetResults(&items)) || FAILED(items->GetCount(&n)))
            return;
        for (DWORD i = 0; i < n && g_pictures.size() < kMaxPictures; ++i)
        {
            ComPtr<IShellItem> it;
            PWSTR path = nullptr;
            if (SUCCEEDED(items->GetItemAt(i, &it)) && SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &path)))
                addPicture(pictureFromFile(path), narrow(fs::path(path).filename().wstring()));
            CoTaskMemFree(path);
        }
    }

    // --- layout
    HWND add(int page, const wchar_t *cls, const wchar_t *text, DWORD style, int id, int x, int y, int w, int h, DWORD ex = 0)
    {
        const HWND hwnd = CreateWindowExW(ex, cls, text, WS_CHILD | style | (page < 0 ? WS_VISIBLE : 0), 0, 0, 0, 0, g_wnd,
                                          reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
        g_controls.push_back({hwnd, page, RECT{x, y, w, h}});
        return hwnd;
    }

    void layout()
    {
        const int dpi = static_cast<int>(GetDpiForWindow(g_wnd));
        auto S = [&](int v) { return MulDiv(v, dpi, 96); };
        for (HFONT *f : {&g_font, &g_bold})
        {
            const HFONT old = *f;
            *f = CreateFontW(-S(14), 0, 0, 0, f == &g_bold ? FW_SEMIBOLD : FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            for (const Control &c : g_controls)
                if ((GetDlgCtrlID(c.hwnd) >= kLabel || GetDlgCtrlID(c.hwnd) <= kTabMine) == (f == &g_bold))
                    SendMessageW(c.hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(*f), TRUE);
            if (old)
                DeleteObject(old);
        }
        for (const Control &c : g_controls)
            SetWindowPos(c.hwnd, nullptr, S(c.at.left), S(c.at.top), S(c.at.right), S(c.at.bottom), SWP_NOZORDER | SWP_NOACTIVATE);
    }

    void build()
    {
        constexpr DWORD kEdit = WS_TABSTOP | ES_AUTOHSCROLL, kMemo = WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL;
        constexpr DWORD kCombo = WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, kButton = WS_TABSTOP | BS_PUSHBUTTON;
        constexpr DWORD kTab = BS_AUTORADIOBUTTON | BS_PUSHLIKE;
        constexpr int X = 16, W = kWidth - 32;
        add(-1, L"BUTTON", L"Report a problem", kTab | WS_TABSTOP | WS_GROUP, kTabProblem, X, 14, 190, 32);
        add(-1, L"BUTTON", L"Suggest an idea", kTab, kTabIdea, X + 198, 14, 190, 32);
        add(-1, L"BUTTON", L"My reports", kTab, kTabMine, X + 396, 14, 192, 32);

        auto label = [](int page, const wchar_t *t, int x, int y, int w) { add(page, L"STATIC", t, 0, kLabel, x, y, w, 20); };
        label(kProblem, L"What is the problem?", X, 60, 300);
        HWND combo = add(kProblem, L"COMBOBOX", L"", kCombo | WS_GROUP, kProblemKind, X, 82, 340, 300);
        for (const wchar_t *t : {L"The game crashed", L"The game froze or stays black", L"Something looks wrong", L"Sound or music",
                                 L"Slow or stuttering", L"Controller or keyboard", L"A superstar, car, arena or match", L"Saves or unlocks",
                                 L"Mod menu or settings", L"Something else"}) // (sendProblem: 0 = a crash)
            SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(t));
        label(kProblem, L"How often?", X + 356, 60, 230);
        combo = add(kProblem, L"COMBOBOX", L"", kCombo, kHappens, X + 356, 82, 232, 200);
        for (const wchar_t *t : {L"Every time", L"Sometimes", L"Once", L"I don't know"})
            SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(t));
        label(kProblem, L"What happened?", X, 118, W);
        add(kProblem, L"EDIT", L"", kMemo, kWhat, X, 140, W, 110, WS_EX_CLIENTEDGE);
        label(kProblem, L"What did you do just before? (optional)", X, 258, W);
        add(kProblem, L"EDIT", L"", kMemo, kBefore, X, 280, W, 64, WS_EX_CLIENTEDGE);
        label(kProblem, L"Your Discord name or e-mail, if we may contact you (optional)", X, 352, W);
        add(kProblem, L"EDIT", L"", kEdit, kContact, X, 374, W, 26, WS_EX_CLIENTEDGE);
        label(kProblem, L"Pictures (optional)", X, 410, W);
        add(kProblem, L"BUTTON", L"Picture of the game now", kButton, kShot, X, 432, 190, 30);
        add(kProblem, L"BUTTON", L"Add from file...", kButton, kAddFile, X + 198, 432, 140, 30);
        add(kProblem, L"BUTTON", L"Remove last", kButton, kRemovePicture, X + 346, 432, 120, 30);
        g_pictureLabel = add(kProblem, L"STATIC", L"", SS_ENDELLIPSIS | SS_NOPREFIX, kStatus + 1, X, 466, W, 20);
        add(kProblem, L"BUTTON", L"Send my logs and system details too (this helps a lot)", WS_TABSTOP | BS_AUTOCHECKBOX, kLogs, X, 492, W, 24);
        Button_SetCheck(item(kLogs), BST_CHECKED);
        add(kProblem, L"STATIC",
            L"Send sends what you wrote, your pictures and the port's and Windows' version. With the box ticked also the logs of this "
            L"run and the last one, your graphics card, memory, settings and mods. Your Windows user name and PC name are taken out. "
            L"No game files are sent. Please write in English, without web addresses.",
            SS_NOPREFIX, kStatus + 2, X, 518, W, 82);
        add(kProblem, L"BUTTON", L"Send", kButton, kSend, X + W - 130, 602, 130, 34);

        label(kIdea, L"Your idea in a few words", X, 60, W);
        add(kIdea, L"EDIT", L"", kEdit | WS_GROUP, kIdeaTitle, X, 82, W, 26, WS_EX_CLIENTEDGE);
        SendMessageW(item(kIdeaTitle), EM_LIMITTEXT, 190, 0);
        label(kIdea, L"Tell us more", X, 118, W);
        add(kIdea, L"EDIT", L"", kMemo, kIdeaText, X, 140, W, 300, WS_EX_CLIENTEDGE);
        label(kIdea, L"Your Discord name or e-mail, if we may contact you (optional)", X, 450, W);
        add(kIdea, L"EDIT", L"", kEdit, kIdeaContact, X, 472, W, 26, WS_EX_CLIENTEDGE);
        add(kIdea, L"STATIC", L"Send sends only what you wrote here and the port's version. Please write in English, without web addresses.",
            SS_NOPREFIX, kStatus + 3, X, 520, W, 40);
        add(kIdea, L"BUTTON", L"Send", kButton, kIdeaSend, X + W - 130, 602, 130, 34);

        label(kMine, L"Sent from this PC", X, 60, 300);
        add(kMine, L"LISTBOX", L"", WS_TABSTOP | WS_GROUP | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | WS_VSCROLL, kList, X, 82, W, 170, WS_EX_CLIENTEDGE);
        add(kMine, L"EDIT", L"", WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, kDetail, X, 262, W, 190, WS_EX_CLIENTEDGE);
        label(kMine, L"Answer us, or add something to this report", X, 462, W);
        add(kMine, L"EDIT", L"", kMemo, kAnswer, X, 484, W, 106, WS_EX_CLIENTEDGE);
        add(kMine, L"BUTTON", L"Check for news", kButton, kRefresh, X, 602, 130, 34);
        add(kMine, L"BUTTON", L"Add to report", kButton, kAnswerSend, X + W - 130, 602, 130, 34);

        add(-1, L"STATIC", L"", SS_NOPREFIX, kStatus, X, 644, W, 40);
        for (const int id : {static_cast<int>(kWhat), static_cast<int>(kBefore), static_cast<int>(kIdeaText)})
            SendMessageW(item(id), EM_LIMITTEXT, 4000, 0);
        SendMessageW(item(kAnswer), EM_LIMITTEXT, 2000, 0);
        for (const int id : {static_cast<int>(kContact), static_cast<int>(kIdeaContact)})
            SendMessageW(item(id), EM_LIMITTEXT, 200, 0);
        layout();
        showPictures();
        showPage(kProblem);
    }

    LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        switch (msg)
        {
        case WM_CREATE:
            g_wnd = hwnd;
            build();
            return 0;
        case kMsgDone:
        {
            const std::unique_ptr<std::function<void()>> call(reinterpret_cast<std::function<void()> *>(lp));
            (*call)();
            return 0;
        }
        case kMsgShow:
            ShowWindow(hwnd, testRun() ? SW_SHOWNOACTIVATE : IsIconic(hwnd) ? SW_RESTORE : SW_SHOW);
            if (!testRun())
            {
                SetForegroundWindow(hwnd);
                SetFocus(item(g_page == kProblem ? kProblemKind : g_page == kIdea ? kIdeaTitle : kList));
            }
            if (g_page == kMine)
                refresh(false);
            return 0;
        case WM_TIMER:
            if (wp == kShotTimer)
            {
                KillTimer(hwnd, kShotTimer);
                if (g_shotWait)
                {
                    g_shotWait = 0;
                    status("The game isn't showing new pictures right now. Add one from a file instead.");
                    showPictures();
                }
            }
            return 0;
        case WM_COMMAND:
            switch (LOWORD(wp))
            {
            case kTabProblem:
            case kTabIdea:
            case kTabMine:
                if (HIWORD(wp) == BN_CLICKED && g_page != LOWORD(wp) - kTabProblem)
                    showPage(LOWORD(wp) - kTabProblem);
                return 0;
            case kSend: sendProblem(); return 0;
            case kIdeaSend: sendIdea(); return 0;
            case kShot: takeGamePicture(); return 0;
            case kAddFile: pickPictures(); return 0;
            case kRemovePicture:
                if (!g_pictures.empty())
                    g_pictures.pop_back();
                status("");
                showPictures();
                return 0;
            case kRefresh: refresh(false); return 0;
            case kAnswerSend: sendAnswer(); return 0;
            case kList:
                if (HIWORD(wp) == LBN_SELCHANGE)
                    showReceipt();
                return 0;
            case IDCANCEL: // Esc
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            default: return 0;
            }
        case WM_CTLCOLORSTATIC:
            SetBkColor(reinterpret_cast<HDC>(wp), GetSysColor(COLOR_WINDOW));
            SetTextColor(reinterpret_cast<HDC>(wp), GetSysColor(COLOR_WINDOWTEXT));
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
        case WM_DPICHANGED:
        {
            const RECT &r = *reinterpret_cast<const RECT *>(lp);
            SetWindowPos(hwnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
            layout();
            return 0;
        }
        case WM_CLOSE: // what the player wrote stays for the next time
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        default: return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    void windowThread()
    {
        (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
        InitCommonControlsEx(&icc);
        const HINSTANCE inst = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
        wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
        wc.lpszClassName = L"PS2XReportWindow";
        RegisterClassExW(&wc);
        constexpr DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
        // On the game's monitor, in its middle.
        const HWND game = static_cast<HWND>(ps2host::windowHandle());
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromWindow(game, MONITOR_DEFAULTTOPRIMARY), &mi);
        const UINT dpi = game ? GetDpiForWindow(game) : GetDpiForSystem();
        RECT r{0, 0, MulDiv(kWidth, dpi, 96), MulDiv(kHeight, dpi, 96)};
        AdjustWindowRectExForDpi(&r, style, FALSE, 0, dpi);
        const int w = r.right - r.left, h = r.bottom - r.top;
        int x = std::max(mi.rcWork.left, (mi.rcWork.left + mi.rcWork.right - w) / 2);
        const int y = std::max(mi.rcWork.top, (mi.rcWork.top + mi.rcWork.bottom - h) / 2);
        if (testRun())
            x = -30000; // hidden test runs: drawn, but never seen
        const HWND hwnd = CreateWindowExW(testRun() ? (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW) : 0, wc.lpszClassName,
                                          L"WWE Crush Hour - problems and ideas", style, x, y, w, h, nullptr, nullptr, inst, nullptr);
        if (!hwnd)
        {
            std::lock_guard<std::mutex> lock(g_openMx);
            g_started = false;
            return;
        }
        g_openWnd.store(hwnd);
        PostMessageW(hwnd, kMsgShow, 0, 0);
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0)
        {
            if (IsDialogMessageW(hwnd, &msg))
                continue;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
}

namespace reports
{
    void openWindow()
    {
        std::lock_guard<std::mutex> lock(g_openMx);
        if (const HWND hwnd = g_openWnd.load())
            PostMessageW(hwnd, kMsgShow, 0, 0);
        else if (!g_started)
        {
            g_started = true;
            std::thread(windowThread).detach();
        }
    }

    // At start-up: without a console or a redirection (the release build), the program's output goes to the log.
    // Under RecompLauncher it always does: the launcher sends the newest log in its data folder with a crash report.
    void openSessionLog()
    {
        const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
        const wchar_t *launcher = _wgetenv(L"RECOMPLAUNCHER_DATA");
        if (!(launcher && *launcher) && out && out != INVALID_HANDLE_VALUE && GetFileType(out) != FILE_TYPE_UNKNOWN)
            return;
        const fs::path folder = dataFolder(L"logs"), log = folder / L"game.log";
        MoveFileExW(log.c_str(), (folder / L"game.prev.log").c_str(), MOVEFILE_REPLACE_EXISTING);
        FILE *f = nullptr;
        if (_wfreopen_s(&f, L"NUL", L"w", stderr) != 0 || !(f = _wfreopen(log.c_str(), L"w", stdout)))
            return;
        _dup2(_fileno(stdout), _fileno(stderr));
        std::setvbuf(stdout, nullptr, _IOFBF, 16384);
        std::cout.clear(); // (what was written before failed: there was nowhere to write to)
        std::cerr.clear();
        std::clog.clear();
        std::printf("WWE Crush Hour PC %s\n", portVersion().c_str());
        std::fflush(stdout);
    }

    // From the message pump: at most two seconds of the log are lost when the game is killed.
    void flushLog()
    {
        static ULONGLONG s_next = 0;
        const ULONGLONG now = GetTickCount64();
        if (now < s_next)
            return;
        s_next = now + 2000;
        std::fflush(stdout);
    }
}
