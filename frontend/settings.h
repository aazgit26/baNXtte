#pragma once
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include "achievements.h"

// How the game is shown. All of it is fixed but the frame rate, the 3D resolution and the RetroAchievements account,
// which the pause menu changes and the settings file keeps.
struct Settings
{
    // One widescreen picture (MERGED), as large as the screen, its pixels sharp; nothing over it.
    std::string layout = "merged";
    int focusMode = 0;        // large screen: automatic
    bool fullscreen = true;
    bool smooth = false;
    int aspect = 0;           // the screen's own shape
    int battleButtons = 1;    // the battle menu as a strip on the message box
    bool showFps = false;
    bool wide = true;         // the 3D world out to the sides of the screen
    bool wideMap = true;      // the Black and White games: more of the map loaded around the player
    bool autoDetail = false;  // never lowered while busy
    bool ffLowRes = false;    // nor while fast forwarding
    int fastSpeed = 4;
    bool padTouch = true;     // the right stick is a touch cursor, ZL touches, its click swaps the screens
    bool cgearOff = true;     // Black 2 and White 2: the C-Gear question at the start answered
    bool cpuBoost = true;     // Switch: the processor at 1785 MHz while a game runs
    bool pipeline = true;     // each frame shown while the next one is emulated (emuthread.h)
    bool frameAhead = true;   // and one frame further ahead, at even times (`ahead`)
    bool gpu3d = false;
#if defined(SSR_DEKO3D)
    bool wideGpu = true;      // the 3D world drawn by the graphics chip (GPU3D_WideGpu.h)
#else
    bool wideGpu = false;
#endif
    bool ds3dGpu = true;

    static constexpr int Resolutions[] = { 192, 288, 384, 540, 720 }; // (720: the Switch's whole picture)
    int wideLines = 288;      // the height the 3D world is drawn at: one of those
    // One step sharper or softer, round from one end to the other.
    void StepResolution(int by)
    {
        const int n = (int)std::size(Resolutions);
        int i = 0;
        while (i + 1 < n && Resolutions[i + 1] <= wideLines) i++;
        wideLines = Resolutions[(i + by + n) % n];
    }
    bool fps60 = true;        // 3D at 60 frames a second, or the games' own 30
    Achievements::Account ra; // on or off, the user name and the server's token (never the password)

    // The frame rate and the resolution are each game's own, kept under its save's name ("fps60.black2=1",
    // "resolution.hack-renegade-platinum=384"); the other games' lines are kept as they are.
    std::string game;
    bool ds = true; // (a GBA game has neither: nothing of its own is kept)
    std::vector<std::string> otherGames;

    void Load(const std::string& path, const std::string& save)
    {
        game = std::filesystem::u8path(save).stem().u8string();
        otherGames.clear();
        std::ifstream f(path);
        std::string line;
        while (std::getline(f, line))
        {
            while (!line.empty() && line.back() == '\r') line.pop_back();
            const size_t eq = line.find('=');
            const std::string key = line.substr(0, eq);
            const size_t dot = key.find('.');
            const std::string what = key.substr(0, dot);
            if (eq == std::string::npos || (what != "fps60" && what != "resolution")) Apply(line);
            else if (dot == std::string::npos) {} // (one for all the games, from an older version)
            else if (key.substr(dot + 1) == game) Apply(what + line.substr(eq));
            else otherGames.push_back(line);
        }
    }
    void Apply(const std::string& line)
    {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) return;
        const std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        while (!v.empty() && (v.back() == '\r' || v.back() == '\n')) v.pop_back();
        if (k == "fps60") fps60 = v == "1";
        else if (k == "resolution")
        {
            for (int r : Resolutions)
                if (atoi(v.c_str()) == r) wideLines = r; // (anything else: left as it was)
        }
        else if (k == "ra") ra.on = v == "1";
        else if (k == "ra_user") ra.user = v;
        else if (k == "ra_token") ra.token = v;
    }

    bool readOnly = false; // a test run's own settings (--set): the file is left as it was

    void Save(const std::string& path) const
    {
        if (readOnly) return;
        std::ofstream f(path);
        for (const std::string& line : otherGames) f << line << "\n";
        if (ds) f << "fps60." << game << "=" << (fps60 ? 1 : 0) << "\n" << "resolution." << game << "=" << wideLines << "\n";
        f << "ra=" << (ra.on ? 1 : 0) << "\n";
        if (!ra.user.empty()) f << "ra_user=" << ra.user << "\n";
        if (!ra.token.empty()) f << "ra_token=" << ra.token << "\n";
    }
};
