// Recomp Achievements (port/docs/achievements.md): the game's wins, seasons and save loads go to RecompLauncher as
// events, through the rl_achievements library (github.com/elripalda/RecompAchievements). Started without the
// launcher, every library call returns at once; RL_ACH_TEST=<list.json> tries a list without it (Test Mode).
// Hooks from port/tools/patch_achievements.py, on the EE thread.
#include <rl_achievements.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace
{
    constexpr uint32_t kRamSize = 32u << 20;    // the EE's RAM, as the game's own addresses see it
    constexpr uint32_t kLevelInit = 0x3DA640u;  // gLevelInitData: +0 the level's name
    constexpr uint32_t kHumans = 0x3DA6C4u;     // gLevelInitData + 0x84: human players (Referee::IsHuman: i < this)
    constexpr uint32_t kGameplay = 0x3DA924u;   // gLevelInitData + 0x2E4: the match's type (gameplay())
    constexpr uint32_t kSeasonMode = 0x497B88u; // s_SeasonMode: 1 in a season
    constexpr uint32_t kCheatFlags = 0x4A2298u; // Player::muCheatFlags: the game's cheats (and the mod menu's)
    constexpr uint32_t kOptions = 0x4A57F8u;    // WWFOptions::Instance(); + 0x558: Unlock Everything
    constexpr uint32_t kReferee = 0x4A6150u;    // Referee::sm_Instance: set during a match

    uint8_t *g_rdram = nullptr;
    bool g_started = false;
    bool g_casual = false;

    uint32_t rd32(uint32_t a)
    {
        if (!g_rdram || a > kRamSize - 4u)
            return 0;
        uint32_t v;
        std::memcpy(&v, g_rdram + a, 4);
        return v;
    }

    uint32_t readRam(uint32_t address, uint8_t *buffer, uint32_t n, void *)
    {
        if (!g_rdram || address >= kRamSize)
            return 0;
        n = std::min(n, kRamSize - address);
        std::memcpy(buffer, g_rdram + address, n);
        return n;
    }

    // The level being played, as the shell names it ("raw", "hell_inthe_cell"), for event names.
    std::string levelName()
    {
        std::string s;
        for (uint32_t i = 0; i < 32 && g_rdram; ++i)
        {
            const char c = static_cast<char>(g_rdram[kLevelInit + i]);
            if (!c)
                break;
            const char l = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            s += (std::isalnum(static_cast<unsigned char>(l)) ? l : '_');
        }
        return s;
    }

    const char *arenaTitle(const std::string &level)
    {
        static const struct { const char *level, *title; } kArenas[] = {
            {"raw", "RAW"}, {"smack_down", "SmackDown"}, {"ironman", "Iron Man"}, {"survivor_series", "Survivor Series"},
            {"cage_match", "Cage Match"}, {"lumberjack", "Lumberjack"}, {"running_gauntlet", "Running the Gauntlet"},
            {"hardcore_arena", "Hardcore"}, {"battle_royal", "Battle Royal"}, {"royal_rumble", "Royal Rumble"},
            {"hell_inthe_cell", "Hell in a Cell"}, {"kotr", "King of the Ring"}, {"art_test", "Bottom Line"},
            {"ladder", "Ladder"}};
        for (const auto &a : kArenas)
            if (level == a.level)
                return a.title;
        return nullptr;
    }

    // The match type, from the referee object's class (its vtable). Metrowerks keeps the vtable pointer after the
    // base class's members, so the object's first words are searched for a known one.
    const char *refereeType(uint32_t referee)
    {
        static const struct { uint32_t vt; const char *type; } kTypes[] = {
            {0x47A200u, "boss"}, {0x47A2E0u, "cagematch"}, {0x47A3C0u, "collect"}, {0x47A4A0u, "crowns"},
            {0x47A580u, "deathmatch"}, {0x47A660u, "elimination"}, {0x47A740u, "hellinthecell"}, {0x47A820u, "hold"},
            {0x47A900u, "ladder"}, {0x47A9E0u, "livesdeathmatch"}, {0x47AAC0u, "return"}, {0x47ABA0u, "rotation"},
            {0x47AC80u, "tagteam"}, {0x483DC0u, "default"}};
        for (uint32_t off = 0; referee && off < 0x400u; off += 4u)
        {
            const uint32_t v = rd32(referee + off);
            for (const auto &t : kTypes)
                if (v == t.vt)
                    return t.type;
        }
        return "unknown";
    }

    // The match's type: gLevelInitData + 0x2E4 holds the number of the game's gLevelTypeLookupTable (0x3F9AF0),
    // -1 for an arena's own match (RAW, SmackDown, Iron Man, Survivor Series, Bottom Line); Demolition Derby is
    // the deathmatch type with the flag at + 0x2EC.
    const char *gameplay()
    {
        if (rd32(kLevelInit + 0x2ECu) != 0)
            return "demolition";
        static const char *const kTypes[] = {"deathmatch", "hellinthecell", "elimination", "capture", "rotation",
                                             "ladder", "collect", "getandhold", "livesdeathmatch", "crowns",
                                             "cagematch", "tagteam", "boss"};
        const int32_t t = static_cast<int32_t>(rd32(kGameplay));
        if (t == -1)
            return "default";
        return t >= 0 && t < static_cast<int32_t>(sizeof(kTypes) / sizeof(kTypes[0])) ? kTypes[t] : "unknown";
    }

    void event(const std::string &name)
    {
        std::printf("[ach] event %s\n", name.c_str());
        rl_ach_event(name.c_str());
    }
}

extern "C" void ps2x_ach_frame(uint8_t *rdram)
{
    g_rdram = rdram;
    if (!g_started)
    {
        g_started = true;
        rl_ach_set_info("wwe-crush-hour-pc", nullptr);
        const int connected = rl_ach_init("ps2", readRam, nullptr);
        std::printf("[ach] Recomp Achievements %s\n", connected ? "connected to RecompLauncher" : "not connected (no launcher)");
    }
    // Cheats make unlocks Casual: the game's own cheat flags (its cheat codes; the mod menu's Unlimited Turbo and
    // Power Hungry set them every frame) and Unlock Everything.
    if (!g_casual)
    {
        const uint32_t options = rd32(kOptions);
        const uint32_t flags = rd32(kCheatFlags);
        const uint8_t unlockAll = options && options < kRamSize - 0x558u ? rdram[options + 0x558u] : 0; // one byte
        if (flags != 0 || unlockAll != 0)
        {
            g_casual = true;
            std::printf("[ach] a cheat is on (cheat flags 0x%x, Unlock Everything %u): unlocks from now on are Casual\n",
                        flags, unlockAll);
            rl_ach_casual("cheats");
        }
    }
    // "Now playing" for profiles (sent only when it changes).
    if (rd32(kReferee) != 0)
    {
        const std::string level = levelName();
        const char *title = arenaTitle(level);
        std::string text = std::string(g_rdram[kSeasonMode] ? "Season match: " : "Match: ") + (title ? title : level.c_str());
        rl_ach_presence(text.c_str());
    }
    else
        rl_ach_presence("In the menus");
    rl_ach_frame();
}

// Referee::Win(player): the match is decided. Only a human winner counts.
extern "C" void ps2x_ach_win(uint8_t *rdram, uint32_t referee, uint32_t player)
{
    g_rdram = rdram;
    const uint32_t humans = rd32(kHumans);
    const std::string level = levelName();
    const char *type = refereeType(referee);
    const bool season = rdram[kSeasonMode] != 0;
    const char *mode = gameplay();
    std::printf("[ach] win: player %u (%u human), level %s, gameplay %s (%u), referee %s%s\n", player, humans,
                level.c_str(), mode, rd32(kGameplay), type, season ? ", season" : "");
    if (std::getenv("PS2X_ACH_DUMP")) // finding fields: gLevelInitData's words and strings
    {
        for (uint32_t o = 0; o < 0x308u; o += 4u)
            if (const uint32_t v = rd32(kLevelInit + o))
                std::printf("[ach] init+0x%03x = 0x%08x\n", o, v);
    }
    // PS2X_ACH_ANY_WINNER=1 (tests): a computer winner fires the events too, so a hidden run can check the list.
    static const bool s_anyWinner = []
    {
        const char *v = std::getenv("PS2X_ACH_ANY_WINNER");
        return v && *v == '1';
    }();
    if (player >= humans && !s_anyWinner)
        return;
    event("win");
    event("win_" + level);
    event(std::string("win_mode_") + mode);
    if (season)
        event("season_win");
    if (humans >= 2)
        event("win_2p");
}

// Season::CompleteThisEvent(this) entry. The function then moves the season's progress (the byte at
// [this + 4] + 8) past the current event (this + 0xEC) and, if that reaches the event count (this + 0xF0),
// marks the season finished. Season::SeasonDone is not hooked: it only asks "is the season over?" (the season
// menu calls it each time it opens), so hooking it fired season_done in the middle of a season.
extern "C" void ps2x_ach_season(uint8_t *rdram, uint32_t season)
{
    g_rdram = rdram;
    event("season_event");
    if (!season)
        return;
    const uint32_t data = rd32(season + 4u);
    const int32_t current = static_cast<int32_t>(rd32(season + 0xECu));
    const int32_t count = static_cast<int32_t>(rd32(season + 0xF0u));
    if (!data || count <= 0)
        return;
    int32_t progress = rdram[(data + 8u) & 0x1FFFFFFu];
    if (current >= progress)
        progress = current + 1;
    std::printf("[ach] season event %d of %d (progress %d)\n", current + 1, count, progress);
    if (progress >= count)
        event("season_done");
}

extern "C" void ps2x_ach_save_loaded()
{
    std::printf("[ach] save loaded\n");
    rl_ach_save_loaded();
}
