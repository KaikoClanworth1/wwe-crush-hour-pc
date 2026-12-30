#pragma once

// Controller and keyboard mapping shared by the native host's input backends (host/gamepad_input.cpp): stick
// deadzones, trigger pressure, and the [Controls] key bindings in ps2x_settings.ini. Header-only and free of
// platform headers so the unit tests can exercise it.

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ps2host::input
{
    // A stick (signed 16-bit axes, +y down as the PS2 reports it) to DualShock bytes (0..255, centre 0x80) with
    // a radial deadzone: inside `deadzone` (fraction of full deflection) the stick is centred, outside it the
    // remaining range is rescaled so the edge of the deadzone maps to zero and full deflection stays full.
    // Unlike a per-axis (square) deadzone this keeps diagonals and small angles intact.
    struct StickBytes
    {
        uint8_t x = 0x80, y = 0x80;
    };

    inline StickBytes radialStick(int x, int y, float deadzone)
    {
        const float fx = std::clamp(static_cast<float>(x) / 32767.0f, -1.0f, 1.0f);
        const float fy = std::clamp(static_cast<float>(y) / 32767.0f, -1.0f, 1.0f);
        const float magnitude = std::sqrt(fx * fx + fy * fy);
        const float dz = std::clamp(deadzone, 0.0f, 0.9f);
        if (magnitude <= dz || magnitude == 0.0f)
            return {};
        const float scaled = std::min(1.0f, (magnitude - dz) / (1.0f - dz)) / magnitude;
        auto toByte = [](float v)
        {
            return static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround((v + 1.0f) * 127.5f)), 0, 255)); // -1..1 -> 0..255
        };
        return {toByte(fx * scaled), toByte(fy * scaled)};
    }

    // An analog trigger (0..32767) to DualShock 2 pressure (0..255).
    inline uint8_t triggerPressure(int value)
    {
        return static_cast<uint8_t>(std::clamp(value * 255 / 32767, 0, 255));
    }

    // Pull (0..255) above its rest at which a trigger counts as pressed.
    inline constexpr uint8_t kTriggerPressedAt = 40;

    // Is an analog trigger pressed? The game fires a picked-up weapon only after R2 has been released, so a trigger
    // that never seems released blocks it for ever. A fixed threshold is not enough: worn pads rest well above 0,
    // some come back to a different place after each pull, and a pad that reconnects can report 0 for a moment. So
    // press and release are changes: up by kTriggerPressedAt from the lowest value since the last release, and down
    // by kReleaseDrop from the highest since the press (or to the bottom). A value that stands still part of the
    // way for kSettleSeconds is where the trigger rests, not a finger.
    struct TriggerState
    {
        static constexpr int kReleaseDrop = 64, kSteady = 4, kNearlyFull = 235;
        static constexpr double kSettleSeconds = 3.0;
        bool pressed = false, known = false;
        int low = 0, high = 0, steadyAt = 0;
        double steadySince = 0.0;

        // value: 0..32767 as the controller reports it. Returns the pressure for the game: 0 unless pressed.
        uint8_t operator()(int value, double now)
        {
            const int v = triggerPressure(value);
            if (!known)
            {
                known = true;
                low = high = steadyAt = v;
                steadySince = now;
            }
            if (v > steadyAt + kSteady || v < steadyAt - kSteady)
            {
                steadyAt = v;
                steadySince = now;
            }
            if (!pressed)
            {
                low = std::min(low, v);
                if (v > low + kTriggerPressedAt)
                {
                    pressed = true;
                    high = v;
                }
            }
            else
            {
                high = std::max(high, v);
                const bool settled = v < kNearlyFull && now - steadySince >= kSettleSeconds;
                if (v <= high - kReleaseDrop || v <= kTriggerPressedAt / 2 || settled)
                {
                    pressed = false;
                    low = v;
                }
            }
            return pressed ? static_cast<uint8_t>(std::max(v, static_cast<int>(kTriggerPressedAt) + 1)) : uint8_t{0};
        }
    };

    // PlayStation 4 pads send each trigger twice: its analog position and an on/off bit. Some third-party pads have
    // one of the two stuck (seen: R2 at 255 for a whole match, so the game never saw a new press). Once a trigger's
    // bit has been seen going on and off, it decides whether the trigger is pulled at all; a bit that is on while a
    // working analog value says 0 is ignored. Pads that send only one of the two keep working.
    struct TwoWayTrigger
    {
        bool bitWasOn = false, bitWasOff = false, analogWasZero = false, analogMoved = false;

        // value: 0..32767 from SDL; bit / analog: as in the pad's own report. Returns the value to use.
        int operator()(int value, bool bit, uint8_t analog)
        {
            (bit ? bitWasOn : bitWasOff) = true;
            if (analog == 0)
                analogWasZero = true;
            else
                analogMoved = true;
            if (!bit)
                return bitWasOn ? 0 : value;
            if (analog == 0 && analogMoved && !bitWasOff)
                return 0; // the bit is the stuck one
            return bitWasOff && !analogWasZero ? 32767 : value; // stuck analog: any pull is a full one
        }
    };

    // PS2 pad buttons by name, in libpad bit order (matches ps2host::PadButton).
    struct ButtonName
    {
        const char *name;
        uint16_t bit;
    };
    inline constexpr std::array<ButtonName, 16> kButtonNames{{
        {"Select", 1u << 0}, {"L3", 1u << 1}, {"R3", 1u << 2}, {"Start", 1u << 3},
        {"Up", 1u << 4}, {"Right", 1u << 5}, {"Down", 1u << 6}, {"Left", 1u << 7},
        {"L2", 1u << 8}, {"R2", 1u << 9}, {"L1", 1u << 10}, {"R1", 1u << 11},
        {"Triangle", 1u << 12}, {"Circle", 1u << 13}, {"Cross", 1u << 14}, {"Square", 1u << 15},
    }};

    // Keyboard keys and mouse buttons by name, as Windows virtual-key codes (letters and digits are their ASCII
    // codes). Names are matched ignoring case, spaces, '-' and '_', so RecompLauncher's names ("Page Up",
    // "Numpad 0", "Mouse Left", "BracketLeft": the browser's key codes) and the older ones ("PageUp",
    // "Numpad0") are the same key. The mouse wheel has no virtual-key code: it gets two unassigned ones.
    inline constexpr int kVkWheelUp = 0x0E, kVkWheelDown = 0x0F;
    struct KeyName
    {
        const char *name;
        int vk;
    };
    inline constexpr std::array<KeyName, 78> kKeyNames{{
        {"Up", 0x26}, {"Down", 0x28}, {"Left", 0x25}, {"Right", 0x27}, {"ArrowUp", 0x26}, {"ArrowDown", 0x28},
        {"ArrowLeft", 0x25}, {"ArrowRight", 0x27}, {"Space", 0x20}, {"Spacebar", 0x20}, {"Enter", 0x0D},
        {"Return", 0x0D}, {"NumpadEnter", 0x0D}, {"Backspace", 0x08}, {"Tab", 0x09}, {"Escape", 0x1B},
        {"Esc", 0x1B}, {"Shift", 0x10}, {"LShift", 0xA0}, {"RShift", 0xA1}, {"ShiftLeft", 0xA0},
        {"ShiftRight", 0xA1}, {"Ctrl", 0x11}, {"Control", 0x11}, {"LCtrl", 0xA2}, {"RCtrl", 0xA3},
        {"ControlLeft", 0xA2}, {"ControlRight", 0xA3}, {"Alt", 0x12}, {"LAlt", 0xA4}, {"RAlt", 0xA5},
        {"AltLeft", 0xA4}, {"AltRight", 0xA5}, {"CapsLock", 0x14}, {"Insert", 0x2D}, {"Ins", 0x2D},
        {"Delete", 0x2E}, {"Del", 0x2E}, {"Home", 0x24}, {"End", 0x23}, {"PageUp", 0x21}, {"PgUp", 0x21},
        {"PageDown", 0x22}, {"PgDn", 0x22}, {"NumpadMultiply", 0x6A}, {"NumpadAdd", 0x6B},
        {"NumpadSubtract", 0x6D}, {"NumpadDecimal", 0x6E}, {"NumpadDivide", 0x6F}, {"NumLock", 0x90},
        {"ScrollLock", 0x91}, {"Pause", 0x13}, {"PrintScreen", 0x2C}, {"ContextMenu", 0x5D},
        {"Minus", 0xBD}, {"Equal", 0xBB}, {"BracketLeft", 0xDB}, {"BracketRight", 0xDD}, {"Backslash", 0xDC},
        {"IntlBackslash", 0xE2}, {"Semicolon", 0xBA}, {"Quote", 0xDE}, {"Backquote", 0xC0}, {"Comma", 0xBC},
        {"Period", 0xBE}, {"Slash", 0xBF}, {"MouseLeft", 0x01}, {"Mouse1", 0x01}, {"MouseRight", 0x02},
        {"Mouse2", 0x02}, {"MouseMiddle", 0x04}, {"Mouse3", 0x04}, {"Mouse4", 0x05}, {"XButton1", 0x05},
        {"Mouse5", 0x06}, {"XButton2", 0x06}, {"WheelUp", kVkWheelUp}, {"WheelDown", kVkWheelDown},
    }};

    inline bool equalsNoCase(std::string_view a, std::string_view b)
    {
        if (a.size() != b.size())
            return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
                return false;
        return true;
    }

    // "X", "Space", "F5", "Numpad 2", "Mouse Left" ... to a virtual-key code; 0 if unknown.
    inline int keyCode(std::string_view name)
    {
        std::string n; // lower case, without spaces, '-' and '_'
        for (const char ch : name)
            if (!std::isspace(static_cast<unsigned char>(ch)) && ch != '-' && ch != '_')
                n.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        if (n.empty())
            return 0;
        if (n.size() == 1)
        {
            const char c = static_cast<char>(std::toupper(static_cast<unsigned char>(n[0])));
            if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
                return c;
        }
        auto number = [&](size_t from, int lo, int hi)
        {
            if (from >= n.size() || n.size() - from > 2)
                return -1;
            int v = 0;
            for (size_t i = from; i < n.size(); ++i)
            {
                if (!std::isdigit(static_cast<unsigned char>(n[i])))
                    return -1;
                v = v * 10 + (n[i] - '0');
            }
            return (v >= lo && v <= hi) ? v : -1;
        };
        if (n[0] == 'f' && n.size() <= 3)
        {
            const int f = number(1, 1, 24);
            return f > 0 ? 0x70 + f - 1 : 0;
        }
        if (n.rfind("numpad", 0) == 0)
            if (const int d = number(6, 0, 9); d >= 0)
                return 0x60 + d;
        for (const KeyName &k : kKeyNames)
        {
            std::string kn;
            for (const char *p = k.name; *p; ++p)
                kn.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
            if (n == kn)
                return k.vk;
        }
        return 0;
    }

    inline bool isMouseKey(int vk) { return (vk >= 0x01 && vk <= 0x06 && vk != 0x03) || vk == kVkWheelUp || vk == kVkWheelDown; }

    // The text on a key cap for a key (the button prompts drawn for keyboard players, gs/key_caps.cpp): a letter or
    // digit itself, short upper-case names for the others. \x01..\x04 are arrows pointing left / right / up / down.
    inline std::string keyLabel(int vk)
    {
        if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9'))
            return std::string(1, static_cast<char>(vk));
        if (vk >= 0x70 && vk <= 0x87)
            return "F" + std::to_string(vk - 0x70 + 1);
        if (vk >= 0x60 && vk <= 0x69)
            return "NUM" + std::string(1, static_cast<char>('0' + vk - 0x60));
        switch (vk)
        {
        case 0x25: return "\x01";
        case 0x27: return "\x02";
        case 0x26: return "\x03";
        case 0x28: return "\x04";
        case 0x20: return "SPACE";
        case 0x0D: return "ENTER";
        case 0x08: return "BACK";
        case 0x09: return "TAB";
        case 0x1B: return "ESC";
        case 0x10: case 0xA0: case 0xA1: return "SHIFT";
        case 0x11: case 0xA2: case 0xA3: return "CTRL";
        case 0x12: case 0xA4: case 0xA5: return "ALT";
        case 0x14: return "CAPS";
        case 0x2D: return "INS";
        case 0x2E: return "DEL";
        case 0x24: return "HOME";
        case 0x23: return "END";
        case 0x21: return "PGUP";
        case 0x22: return "PGDN";
        case 0x6A: return "*";
        case 0x6B: return "+";
        case 0x6D: return "-";
        case 0x6E: return ".";
        case 0x6F: return "/";
        case 0x90: return "NUM";
        case 0x91: return "SCRL";
        case 0x13: return "PAUSE";
        case 0x2C: return "PRTSC";
        case 0x5D: return "MENU";
        case 0xBD: return "-";
        case 0xBB: return "=";
        case 0xDB: return "[";
        case 0xDD: return "]";
        case 0xDC: case 0xE2: return "\\";
        case 0xBA: return ";";
        case 0xDE: return "'";
        case 0xC0: return "`";
        case 0xBC: return ",";
        case 0xBE: return ".";
        case 0xBF: return "/";
        case 0x01: return "LMB";
        case 0x02: return "RMB";
        case 0x04: return "MMB";
        case 0x05: return "MB4";
        case 0x06: return "MB5";
        case kVkWheelUp: return "WH\x03";
        case kVkWheelDown: return "WH\x04";
        default: return vk ? "?" : "-";
        }
    }

    // Keys bound to one PS2 button: "X, Space" -> {'X', VK_SPACE}. Unknown names are skipped (and listed in
    // *unknown, for the log).
    inline std::vector<int> parseKeyList(std::string_view list, std::vector<std::string> *unknown = nullptr)
    {
        std::vector<int> keys;
        while (!list.empty())
        {
            const size_t comma = list.find(',');
            const std::string_view name = list.substr(0, comma);
            const int vk = keyCode(name);
            if (vk != 0)
                keys.push_back(vk);
            else if (unknown && name.find_first_not_of(" \t") != std::string_view::npos)
                unknown->emplace_back(name);
            if (comma == std::string_view::npos)
                break;
            list.remove_prefix(comma + 1);
        }
        return keys;
    }

    // Default keyboard layout for player 1 (also what the README documents).
    inline constexpr std::array<std::pair<const char *, const char *>, 16> kDefaultKeys{{
        {"Up", "Up"}, {"Down", "Down"}, {"Left", "Left"}, {"Right", "Right"},
        {"Cross", "X, Space"}, {"Circle", "C, Backspace"}, {"Square", "Z"}, {"Triangle", "V"},
        {"L1", "Q"}, {"R1", "E"}, {"L2", "1"}, {"R2", "3"},
        {"Start", "Enter"}, {"Select", "RShift, Tab"}, {"L3", ""}, {"R3", ""},
    }};
}
