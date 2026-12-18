// The GBA games: mGBA's core with FullDex's widescreen renderer (gba/), played until the pause menu's
// ROM list is chosen or the window is closed. The same pause menu and messages as the DS games.
#pragma once
#include <cstdint>
#include <string>

namespace GbaPlayer
{
struct Options
{
    std::string rom;
    std::string save;       // "": in saves/ beside the settings file, by the game
    std::string config;
    bool noSave = false;
    // Tests:
    std::string script;     // input.h's
    std::string shotDir;    // pictures of the screen here (gba-<frame>.bmp) ...
    uint32_t shotEvery = 0; // ... every so many frames
    uint32_t frames = 0;    // and stop after these
};

// The program's exit code. toList: the pause menu's ROM list was chosen.
int Play(const Options& options, bool& toList);
}
