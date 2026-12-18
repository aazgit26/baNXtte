// ssrecomp frontend: boots the game on the melonDS core with an SDL2 window,
// or headless with scripted input, screenshots and state hashes for testing.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <fstream>
#include <memory>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <chrono>
#include <thread>
#include "sampler.h"
#include "ssr_os.h"
#include "achievements.h"
#include "game_music.h"
#include "gba_player.h"
#include "romhacks.h"
#include "save_backups.h"
#ifndef SSR_RA_VERSION
#define SSR_RA_VERSION "0.0.0" // (CMakeLists.txt sets it: SSR_VERSION)
#endif
#include <vector>
#include <tuple>
#include <deque>

#include <SDL2/SDL.h>
#if defined(__linux__) || defined(__SWITCH__) // (Android too)
#include <unistd.h>
#include <fcntl.h>
#endif
#ifndef SSR_NO_PNG
#include <png.h>
#endif

#include "NDS.h"
#include "NDSCart.h"
#include "Args.h"
#include "GPU.h"
#include "GPU2D_Soft.h"
#include "SPU.h"
#include "RTC.h"
#include "Savestate.h"
#include "host.h"
#include "layout.h"
#include "canvas.h"
#include "pause_menu.h"
#include "input.h"
#include "messages.h"
#include "settings.h"
#include <bitset>
#include "merged.h"
#include "audiostretch.h"
#include "fast_forward_audio.h"
#include "ff_music.h"
#include "gpucompose.h"
#include "emuthread.h"

// WORLD ON GPU, the widescreen world drawn by the graphics chip (melonDS/src/GPU3D_WideGpu.h):
// deko3D on the Switch, OpenGL on a PC (EGL on Linux, WGL on Windows).
#if defined(SSR_DEKO3D) || (defined(SSR_GPU3D) && !defined(__SWITCH__))
#define SSR_WORLD_ON_GPU 1
#else
#define SSR_WORLD_ON_GPU 0
#endif
// 3D ON GPU, melonDS's OpenGL renderer for the whole 3D scene (GPU3D_GLThread.h): a PC test;
// not offered in the PC all-games program, which has WORLD ON GPU for the same purpose.
#if defined(SSR_GPU3D) && !defined(__SWITCH__) && !defined(SSR_PC_LAUNCHER)
#define SSR_MENU_GPU3D 1
#else
#define SSR_MENU_GPU3D 0
#endif
#ifdef SSR_GPU3D
#include "GPU3D_GLThread.h"
#include "glcontext.h"
#endif
#include "battlewide.h"
#include "platinum.h" // Pokemon Platinum: which of its screens is up
#include "belowscreen.h"
#include "recomp_rt.h"
#include "recomp_api.h"
#include "GPU3D_Wide.h"
#include "GPU3D_WideGpu.h"
#include "SsrThreads.h"
#include "SsrProf.h"
#include "switch_platform.h"
#include "funcwatch.h"
#if __has_include("portable_images.h")
#include "portable_images.h"
#else
static unsigned PortableOverlayBase(int) { return 0; }
static unsigned PortableOverlaySize(int) { return 0; }
#endif
#include "bw1.h" // Pokemon Black and White's own layouts
#include "gen5strip.h" // the Gen 5 battles' buttons on the message box (BATTLE BUTTONS: STRIP)
#include "bw2map.h" // Black 2 and White 2: more of the map loaded beside the player
#if defined(__SWITCH__) && defined(SSR_DEKO3D)
#include "dekoprobe.h"
#endif

// Waits `seconds` and wakes on time. On Windows std::this_thread::sleep_for wakes on the system's
// timer tick, which can be up to 15.6 ms apart: a wait of 14 ms before a frame then came back
// over 10 ms late every dozen frames or so, and the frames after it were hurried to catch up
// (28, 7, 25, 7 ms instead of four frames of 16.7 on a 240 Hz screen; issue #17). A
// high-resolution waitable timer (Windows 10 1803 on) wakes within a fraction of a millisecond
// whatever that tick is. FULLDEX_COARSE_WAIT=1 keeps the old wait, for comparing.
static void SleepPrecise(double seconds)
{
    if (seconds <= 0) return;
    std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
}


// With --log-sections and a shot directory, a screenshot is taken around every change of merged scene.
static std::set<uint32_t> g_sceneShots;

// The Pokedex's closed cover in HeartGold and SoulSilver (both screens), kept while it is shown:
// the wide view slides it further than the screens do, so it needs the parts the game has
// already scrolled off them (pickScene). Drawn as screens 2 and 3.
static uint32_t g_dexCover[2][256 * 192];
static bool g_dexCoverKept = false;
// Its list page as last shown (both screens), with its paper and ruling: what the cover uncovers
// as it slides away is laid out as the list page, and the screens only show the part of it that
// has come onto them. Drawn as screens 4 and 5.
static uint32_t g_dexPages[2][256 * 192];
static bool g_dexPagesKept = false;
static bool g_ptDexBtns = false; // Platinum list showing SEARCH / SWITCH / CHECK (controller taps)
static uint32_t g_dexPaper = 0xFBFBFB;
static std::vector<uint32_t> g_dexRuling;
// What of it the view shows (pickScene), for the touch screen's swipes: 1 the cover, closed and
// still, 2 the list page, 0 neither.
static int g_dexShown = 0;

// Black 2 and White 2's Pokedex list in a wide view: beside the column of both screens, their
// background continued to the view's edges. The rows that are plain across (the title bar, the
// band with the picture, the button bar) are their edge column stretched; the grid (cells of 8
// pixels, the same on both screens) is copies of an empty stretch of it, 32 pixels from the top
// screen's left edge, which the list never reaches.
static void Bw2DexSides(Scene& sc, float viewWidth)
{
    if (sc.items.size() < 2) return;
    const Element& top = sc.items[0];
    const float k = top.scale, x0 = top.dx, x1 = x0 + 256 * k, L = 128 - viewWidth / 2, R = 128 + viewWidth / 2;
    const float topY = top.dy, botY = sc.items[1].dy;
    const bool crisp = top.crisp;
    struct Band
    {
        int screen, y, h, gridY; // gridY < 0: plain rows
    };
    static const Band bands[] = {
        { 0, 0, 49, -1 }, { 0, 49, 127, 49 }, { 0, 176, 16, 176 },
        { 1, 0, 16, 176 }, { 1, 16, 80, -1 }, { 1, 96, 72, 56 }, { 1, 168, 24, -1 },
    };
    auto put = [&](Element e, float x, float y, float stretch) {
        e.dx = x;
        e.dy = y;
        e.scale = k;
        e.stretchX = stretch;
        e.crisp = crisp;
        sc.items.push_back(e);
    };
    for (const Band& b : bands)
    {
        const float y = (b.screen ? botY : topY) + b.y * k;
        if (b.gridY < 0)
        {
            put(Crop(b.screen, 0, b.y, 1, b.h), L - 1, y, (x0 - L + 1) / k);
            put(Crop(b.screen, 255, b.y, 1, b.h), x1, y, (R + 1 - x1) / k);
            continue;
        }
        const float tw = 32 * k;
        for (float x = x0 - tw; x > L - tw; x -= tw) put(Crop(0, 0, b.gridY, 32, b.h), x, y, 1);
        for (float x = x1; x < R; x += tw) put(Crop(0, 0, b.gridY, 32, b.h), x, y, 1);
    }
}

// Their Pokedex cover: only the Poke Ball on the touch screen. In a wide view it is
// scaled so the red that met the DS's left and right edges meets the view's edges
// (a little of the top and bottom is cropped). Gaps stay the grey around it, not
// the white flash that ends the opening.
static void Bw2DexCover(Scene& sc, float viewWidth, const ScreenImage* screens)
{
    sc.name = "pokedex-open";
    const float L = 128 - viewWidth / 2;
    const float k = viewWidth > 256 ? viewWidth / 256.0f : 1.0f;
    Element ball = FullScreen(1);
    ball.dx = L;
    ball.dy = 96 - 192 * k / 2;
    ball.scale = k;
    sc.items = { ball };
    if (viewWidth <= 256 || !screens || !screens[1].pixels) return;
    const uint32_t c = screens[1].pixels[1 * 256 + 1] & 0xFFFFFF;
    const int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
    static uint32_t side = 0x495151;
    if (r <= 90 && g <= 100 && b <= 100) side = c;
    sc.items.insert(sc.items.begin(), FillRect(L - 1, -1, (int)std::ceil(viewWidth) + 3, 194, side));
}

// Defined in the 2D renderer: layers not to draw, per engine (see GPU2D_Soft.cpp).
extern unsigned rc_hide_layers[2];
extern bool rc_frame_hidden, rc_wide_render_skip, rc_wide_draw_skip, rc_3d_render_skip; // melonDS/src/GPU.cpp

using namespace melonDS;

namespace Host
{
bool StopRequested = false;
int LogLevel = 2;

static std::vector<uint8_t> SaveData;
static bool SaveIsDirty = false;

void SaveDirty(const uint8_t* data, uint32_t len)
{
    SaveData.assign(data, data + len);
    SaveIsDirty = true;
}
}

static std::vector<int> g_touchOnlyFuncs; // functions of screens played only by touch (see their lookup)
static std::vector<int> g_touchLargeFuncs; // of those, the ones shown with the touch screen large (MERGED and HYBRID)
static int g_contestDressFunc = -1; // Diamond, Pearl, Platinum: the contests' dressing up (VisualCompetition_Main)
static int g_musicalDressFunc = -1; // Black and White: the Musical's dressing up (MUSICAL_DRESSUP_SYS_Main)

static uint32_t TopChanges = 0;
static int AudioPeak = 0;
static double AudioSumSq = 0;
static uint64_t AudioSamples = 0;

static uint64_t Fnv1a(const void* data, size_t len, uint64_t h = 0xcbf29ce484222325ull)
{
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < len; i++)
    {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

static bool WritePNG(const std::string& path, const uint32_t* pixels, int w, int h)
{
    std::vector<uint8_t> rgb((size_t)w * h * 3);
    for (int i = 0; i < w * h; i++)
    {
        rgb[i * 3 + 0] = (pixels[i] >> 16) & 0xFF;
        rgb[i * 3 + 1] = (pixels[i] >> 8) & 0xFF;
        rgb[i * 3 + 2] = pixels[i] & 0xFF;
    }
#ifdef SSR_NO_PNG
    // No libpng in this build (the Switch): a 24-bit BMP of the same name instead.
    std::string bmp = path;
    if (bmp.size() > 4 && bmp.compare(bmp.size() - 4, 4, ".png") == 0) bmp.replace(bmp.size() - 4, 4, ".bmp");
    FILE* f = fopen(bmp.c_str(), "wb");
    if (!f) return false;
    const int stride = (w * 3 + 3) & ~3;
    const uint32_t dataSize = (uint32_t)stride * h, fileSize = 54 + dataSize;
    uint8_t hdr[54] = { 'B', 'M' };
    auto put32 = [&](int at, uint32_t v) { for (int i = 0; i < 4; i++) hdr[at + i] = (uint8_t)(v >> (8 * i)); };
    put32(2, fileSize);
    put32(10, 54);
    put32(14, 40);
    put32(18, (uint32_t)w);
    put32(22, (uint32_t)h);
    hdr[26] = 1;
    hdr[28] = 24;
    put32(34, dataSize);
    // (In one write: the SD card is slow with many small ones.)
    std::vector<uint8_t> file(54 + (size_t)dataSize, 0);
    memcpy(file.data(), hdr, 54);
    for (int y = h - 1; y >= 0; y--) // bottom row first, blue green red
    {
        const uint8_t* src = &rgb[(size_t)y * w * 3];
        uint8_t* row = &file[54 + (size_t)(h - 1 - y) * stride];
        for (int x = 0; x < w; x++)
        {
            row[x * 3 + 0] = src[x * 3 + 2];
            row[x * 3 + 1] = src[x * 3 + 1];
            row[x * 3 + 2] = src[x * 3 + 0];
        }
    }
    const bool ok = fwrite(file.data(), 1, file.size(), f) == file.size();
    fclose(f);
    return ok;
#else
    png_image img;
    memset(&img, 0, sizeof(img));
    img.version = PNG_IMAGE_VERSION;
    img.width = w;
    img.height = h;
    img.format = PNG_FORMAT_RGB;
    return png_image_write_to_file(&img, path.c_str(), 0, rgb.data(), 0, nullptr) != 0;
#endif
}

static std::vector<uint8_t> ReadFile(const std::string& path)
{
    std::vector<uint8_t> data;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return data;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return data; }
    const long len = ftell(f);
    if (len < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return data; }
    data.resize((size_t)len);
    if (fread(data.data(), 1, len, f) != (size_t)len) data.clear();
    fclose(f);
    return data;
}

static bool FlushSave(const std::string& path)
{
    if (!Host::SaveIsDirty) return true;
    if (path.empty()) return false;
    std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) { fprintf(stderr, "cannot open save temporary file %s\n", tmp.c_str()); return false; }
    bool ok = fwrite(Host::SaveData.data(), 1, Host::SaveData.size(), f) == Host::SaveData.size();
    // A completed stdio write alone does not ask Linux to persist the data to storage.
#if defined(__linux__)
    if (ok) ok = fflush(f) == 0;
    if (ok) ok = fsync(fileno(f)) == 0;
#endif
    ok = fclose(f) == 0 && ok;
    if (!ok) { fprintf(stderr, "cannot finish writing save %s\n", tmp.c_str()); return false; }
#ifdef __SWITCH__
    // The Switch's file system will not rename onto an existing file, so the old save steps
    // aside first, and comes back if the new one cannot take its place.
    const std::string old = path + ".old";
    remove(old.c_str());
    const bool hadOld = rename(path.c_str(), old.c_str()) == 0;
    if (rename(tmp.c_str(), path.c_str()) != 0)
    {
        if (hadOld) rename(old.c_str(), path.c_str());
        fprintf(stderr, "cannot write save %s\n", path.c_str());
        return false;
    }
    if (hadOld) remove(old.c_str());
#else
    // std::filesystem::rename replaces an existing file on Windows too (plain rename()
    // fails there when the target exists, which kept every save after the first).
    std::error_code err;
    std::filesystem::rename(tmp, path, err);
    if (err)
    {
        fprintf(stderr, "cannot write save %s: %s\n", path.c_str(), err.message().c_str());
        return false;
    }
#endif
#if defined(__linux__)
    // Persist the directory entry after replacing the file. Leave the save dirty on error
    // so the next periodic flush retries instead of silently accepting an uncertain write.
    const std::string parent = std::filesystem::path(path).parent_path().empty()
        ? "." : std::filesystem::path(path).parent_path().string();
    const int dir = open(parent.c_str(), O_RDONLY | O_DIRECTORY);
    bool synced = dir >= 0;
    if (synced) { synced = fsync(dir) == 0; if (close(dir) != 0) synced = false; }
    if (!synced) { fprintf(stderr, "cannot sync save directory %s\n", parent.c_str()); return false; }
#endif
    fprintf(stderr, "[save] persisted %zu bytes to %s\n", Host::SaveData.size(), path.c_str());
    fflush(stderr);
    Host::SaveIsDirty = false;
    return true;
}

// Copies of the save in a backups folder beside it (backups/soulsilver-20261101-164500.sav), the
// last few that differ, so that a save that went back (#33) can be put back by hand. The one
// .prelaunch.bak is replaced at every start, by then already with the save that went back.

struct Options
{
    std::string rom;
    std::string save;
    std::string script;
    std::string shotDir;
    std::set<uint32_t> shotAt;
    uint32_t shotEvery = 0;
    uint32_t hashEvery = 0;
    std::string nav;                     // test aid: walk to these tiles, "x,z;x,z;...", holding the script meanwhile
    bool navStopOnBattle = false;        // end --nav when a battle starts, so the script can play it
    uint32_t stopAt = 0;                 // real frame at which to quit, whatever the script clock says
    uint32_t navAfter = 0;               // script frame at which --nav starts
    std::vector<std::pair<int, std::string>> navMapIds; // grids of single interior maps
    std::string navMap;                  // permission grid from tools/navmap.py for --nav
    uint32_t posEvery = 0;               // test aid: print map and player tile every N frames
    uint32_t frames = 0;
    bool headless = false;
    bool noSave = false;
    bool recomp = true;
    bool lockstep = false;
    bool fullscreen = false;
    bool swapped = false;
    bool logSections = false;
    bool noWide = false;                 // turn the widescreen 3D renderer off
    bool romHack = false;                // a ROM hack (the game list's romhacks.h): said once as it starts
    std::string funcs;                   // function table for a game that is not recompiled (tools/bw2/funcmap.py); with --interp or --jit
    bool jit = false;                    // melonDS's JIT (a game that is not recompiled, built with SSR_JIT)
    bool forceField = false;             // test aid: treat every frame as the overworld (for games other than SoulSilver)
    bool benchCompose = false;           // headless: compose the merged picture every frame, to time it
    bool autoFocus = true;
    bool layoutGiven = false;
    bool audioStats = false;
    int interp60 = -1;                   // 3D frame interpolation: -1 = from settings (off when headless)
    int gpu3d = -1;                      // 3D on the graphics chip: -1 = from settings (off when headless)
    bool battleMash = false;             // test aid: tap A through battles, pausing the script meanwhile
    bool countChanges = false;           // report how many frames changed the top screen
    bool shotLayers = false;             // also write a per-pixel layer map with each screenshot
    std::set<uint32_t> traceFuncsAt;     // frames at which to list the functions that just ran
    std::string symbols = "gen/symbols.txt";
    std::string config;          // settings file
    std::string stateLoad;       // snapshot to resume from
    std::string stateSave;       // snapshot to write
    uint32_t stateSaveAt = 0;    // frame at which to write it
    bool rawShots = false;       // also capture unmodified DS screens beside composed screenshots
    int composeW = 0, composeH = 0; // screenshots use the single-display layout at this size
    int scale = 3;
    std::string layout = "merged";
    // Test runs (on the Switch from test.txt, see switch_platform.cpp):
    bool relative = false;       // --frames, --shot-at, --stop-at and the input script count from the snapshot's frame
    std::string timing;          // a line per frame with where its time went (CSV)
    std::vector<std::string> sets; // settings for this run only ("wide_lines=720"); the settings file is then not written
    bool keepSettings = false;   // never write the settings file
    bool dekoProbe = false;      // Switch: a test of deko3D when the window is up (frontend/dekoprobe.h)
    bool testRun = false;        // a run from test.txt: controllers and the pause menu ignored
    bool windowShots = true;     // in a window, screenshots also read back what was shown
    int wideGpu = -1;            // the widescreen world by the graphics chip: -1 = from settings
    int ds3dGpu = -1;            // with it, the DS-resolution 3D picture: -1 = from settings
};

static void Usage()
{
    fprintf(stderr,
        "usage: ssrecomp <rom.nds> [options]\n"
        "  --save <file>        save file (default: <rom>.sav)\n"
        "  --no-save            never write the save file\n"
        "  --layout <name>      merged | hybrid | side | vertical | top | bottom (default merged)\n"
        "  --config <file>      settings file (default: ssrecomp.cfg beside the save)\n"
        "  --scale <n>          window scale (default 3)\n"
        "  --fullscreen         start in fullscreen (F11 toggles)\n"
        "  --headless           no window or audio; run as fast as possible\n"
        "  --frames <n>         stop after n frames\n"
        "  --input <file>       scripted input\n"
        "  --swap               start with the bottom screen as the large one (hybrid)\n"
        "  --no-auto-focus      keep the top screen large instead of choosing automatically\n"
        "  --compose <WxH>      screenshots show the chosen layout at this size instead of\n"
        "                       the two raw screens stacked\n"
        "  --state-save <file> --state-at <frame>   write a snapshot at that frame\n"
        "  --state-load <file>  resume from a snapshot (frame numbering continues)\n"
        "  --relative           --frames, --shot-at, --stop-at and --input count from the snapshot's frame\n"
        "  --timing <file.csv>  a line per frame: where its time went (ms)\n"
        "  --set key=value      a setting for this run only (as in ssrecomp.cfg); settings are not saved\n"
        "  --keep-settings      never write the settings file\n"
        "  --deko-probe         Switch: test deko3D (the Switch's graphics API) at start, in the log\n"
        "  --test-run           ignore controllers and the pause menu (test runs from test.txt)\n"
        "  --no-window-shots    in a window, no window_*.png read back from the screen (only frame_*)\n"
        "  --env NAME=VALUE     set an environment variable (diagnostics such as SSR_WIDE_PROF=1)\n"
        "  --wide-gpu           the widescreen world drawn by the graphics chip (Switch: deko3D;\n"
        "                       elsewhere OpenGL, with --headless only, for tests; also SSR_WIDE_GPU=1)\n"
        "  --no-ds3d-gpu        with --wide-gpu, the DS-resolution 3D picture still by the processor\n"
        "  --shot-dir <dir>     where screenshots go\n"
        "  --shot-at <a,b,c>    screenshot these frames\n"
        "  --shot-raw           also save the unmodified DS screens for composed screenshots\n"
        "  --shot-every <n>     screenshot every n frames\n"
        "  --hash-every <n>     print a state hash every n frames\n"
        "  --log-sections       print which overlays run code and which merged scene is shown, on change\n"
        "  --interp60 / --no-interp60   force the 60 fps 3D interpolation on or off\n"
        "  --gpu3d / --no-gpu3d   draw the 3D scene on the graphics chip (OpenGL through EGL) or not\n"
        "  --battle-mash        while a battle is running, tap A and hold the input script (and the\n"
        "                       frame used by --state-at) still, so scripts can walk through grass\n"
        "  --count-changes      report on how many frames the top screen image changed\n"
        "  --audio-stats        print the peak and RMS level of the generated audio at exit\n"
        "  --shot-layers        with each screenshot, also write layers_<frame>.png colouring every\n"
        "                       pixel by the 2D layer it came from\n"

        "  --trace-funcs <a,b>  at these frames, write the names of all game functions entered in\n"
        "                       the last two frames to funcs_<frame>.txt in the screenshot directory\n"
        "  --symbols <file>     function list for --trace-funcs (default gen/symbols.txt)\n"
        "  --interp             run the ARM9 on the interpreter instead of recompiled code\n"
        "  --jit                run the ARM9 on melonDS's JIT (a game that is not recompiled;\n"
        "                       built with -DSSR_JIT=ON)\n"
        "  --funcs <file>       function table of a game that is not recompiled (Black 2:\n"
        "                       tools/bw2/funcmap.py); its layouts follow the functions that run\n"
        "  --lockstep           run interpreter and recompiled code side by side and compare\n"
        "                       every ARM9 instruction (headless only)\n"
        "  --log <0-3>          core log level (0 = everything)\n");
}

static bool ParseArgs(int argc, char** argv, Options& o)
{
    for (int i = 1; i < argc; i++)
    {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return (i + 1 < argc) ? argv[++i] : ""; };
        if (a == "--save") o.save = next();
        else if (a == "--no-save") o.noSave = true;
        else if (a == "--layout") { o.layout = next(); o.layoutGiven = true; }
        else if (a == "--config") o.config = next();
        else if (a == "--audio-stats") o.audioStats = true;
        else if (a == "--shot-layers") o.shotLayers = true;
        else if (a == "--count-changes") o.countChanges = true;
        else if (a == "--battle-mash") o.battleMash = true;
        else if (a == "--interp60") o.interp60 = 1;
        else if (a == "--no-interp60") o.interp60 = 0;
        else if (a == "--gpu3d") o.gpu3d = 1;
        else if (a == "--no-gpu3d") o.gpu3d = 0;

        else if (a == "--symbols") o.symbols = next();
        else if (a == "--trace-funcs")
        {
            std::istringstream ss(next());
            std::string tok;
            while (std::getline(ss, tok, ',')) o.traceFuncsAt.insert(strtoul(tok.c_str(), nullptr, 10));
        }
        else if (a == "--scale") o.scale = atoi(next().c_str());
        else if (a == "--headless") o.headless = true;
        else if (a == "--fullscreen") o.fullscreen = true;
        else if (a == "--swap") o.swapped = true;
        else if (a == "--log-sections") o.logSections = true;
        else if (a == "--no-wide") o.noWide = true;
        else if (a == "--rom-hack") o.romHack = true;
        else if (a == "--force-field") o.forceField = true;
        else if (a == "--funcs") o.funcs = next();
        else if (a == "--jit") o.jit = true;
        else if (a == "--bench-compose") o.benchCompose = true;
        else if (a == "--no-auto-focus") o.autoFocus = false;
        else if (a == "--shot-raw") o.rawShots = true;
        else if (a == "--state-save") o.stateSave = next();
        else if (a == "--state-at") o.stateSaveAt = strtoul(next().c_str(), nullptr, 10);
        else if (a == "--state-load") o.stateLoad = next();
        else if (a == "--relative") o.relative = true;
        else if (a == "--timing") o.timing = next();
        else if (a == "--set") o.sets.push_back(next());
        else if (a == "--keep-settings") o.keepSettings = true;
        else if (a == "--deko-probe") o.dekoProbe = true;
        else if (a == "--test-run") o.testRun = true;
        else if (a == "--no-window-shots") o.windowShots = false;
        else if (a == "--wide-gpu") o.wideGpu = 1;
        else if (a == "--env")
        {
            // (For test runs from test.txt on the Switch, which cannot set the environment.)
            const std::string kv = next();
            const size_t eq = kv.find('=');
            if (eq != std::string::npos)
            {
                setenv(kv.substr(0, eq).c_str(), kv.substr(eq + 1).c_str(), 1);
            }
        }
        else if (a == "--no-wide-gpu") o.wideGpu = 0;
        else if (a == "--no-ds3d-gpu") o.ds3dGpu = 0;
        else if (a == "--compose") sscanf(next().c_str(), "%dx%d", &o.composeW, &o.composeH);
        else if (a == "--interp") o.recomp = false;
        else if (a == "--lockstep") { o.lockstep = true; o.headless = true; o.noSave = true; }
        else if (a == "--frames") o.frames = strtoul(next().c_str(), nullptr, 10);
        else if (a == "--input") o.script = next();
        else if (a == "--shot-dir") o.shotDir = next();
        else if (a == "--shot-every") o.shotEvery = strtoul(next().c_str(), nullptr, 10);
        else if (a == "--nav") o.nav = next();
        else if (a == "--nav-stop-on-battle") o.navStopOnBattle = true;
        else if (a == "--stop-at") o.stopAt = strtoul(next().c_str(), nullptr, 10);
        else if (a == "--nav-after") o.navAfter = strtoul(next().c_str(), nullptr, 10);
        else if (a == "--nav-map") o.navMap = next();
        else if (a == "--nav-map-id")
        {
            std::string v = next();
            size_t eq = v.find('=');
            if (eq != std::string::npos) o.navMapIds.push_back({ atoi(v.c_str()), v.substr(eq + 1) });
        }
        else if (a == "--pos-every") o.posEvery = strtoul(next().c_str(), nullptr, 10);
        else if (a == "--hash-every") o.hashEvery = strtoul(next().c_str(), nullptr, 10);
        else if (a == "--log") Host::LogLevel = atoi(next().c_str());
        else if (a == "--shot-at")
        {
            std::istringstream ss(next());
            std::string tok;
            while (std::getline(ss, tok, ',')) o.shotAt.insert(strtoul(tok.c_str(), nullptr, 10));
        }
        else if (a[0] == '-') return false;
        else o.rom = a;
    }
    return !o.rom.empty();
}

// The DS clock. The game lights the overworld by the time of day (dark blue at night,
// orange in the evening), so it follows the computer's clock as on a real DS; the tests
// use a fixed noon so their pictures do not depend on when they run.
// SSR_CLOCK="YYYY-MM-DD HH:MM" overrides it.
static void SetClock(NDS& nds, bool fixed)
{
    int y = 2026, mo = 1, d = 1, h = 12, mi = 0, sec = 0;
    if (const char* c = getenv("SSR_CLOCK"))
        sscanf(c, "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi);
#ifdef __SWITCH__
    // (localtime() below gives UTC there: the console's own time zone is asked for instead.)
    else if (!fixed && SwitchPlatform::LocalTime(y, mo, d, h, mi, sec)) {}
#endif
    else if (!fixed)
    {
        time_t now = time(nullptr);
        struct tm t = *localtime(&now);
        y = t.tm_year + 1900; mo = t.tm_mon + 1; d = t.tm_mday;
        h = t.tm_hour; mi = t.tm_min; sec = t.tm_sec;
    }
    nds.RTC.SetDateTime(y, mo, d, h, mi, sec);
}

// SoulSilver's widened battle picture (battlewide.h) in two halves, where its BattleWide has
// them (ssrecomp-soulsilver.patch splits Build into Grab, a quick copy right after the frame, and
// Render, the slow part): with the pipeline, Render then runs beside the next frame's emulation
// instead of between frames. Without them (the shared code alone), Build as before. (Overloads
// chosen by whether the calls compile: the int one is preferred where it does.)
template <class B> static auto BattleGrab(B& bw, melonDS::NDS& nds, const ScreenImage& top, int extend, const WideImage* world,
    float viewWidth, int unitNum, int) -> decltype(bw.Grab(nds, top, extend, world, viewWidth, unitNum, true))
{
    return bw.Grab(nds, top, extend, world, viewWidth, unitNum, true); // (a copy of what it needs)
}
template <class B> static bool BattleGrab(B&, melonDS::NDS&, const ScreenImage&, int, const WideImage*, float, int, long)
{
    return false;
}
template <class B> static auto BattleRender(B& bw, WideImage& out, int) -> decltype(bw.Render(out), bool())
{
    bw.Render(out);
    return true;
}
template <class B> static bool BattleRender(B&, WideImage&, long) { return false; }
template <class B> static auto BattleSplit(B& bw, int) -> decltype(&B::Render, bool()) { return true; }
template <class B> static bool BattleSplit(B&, long) { return false; }

static bool UseJit = false;
static int WideLinesNow = 0; // the widescreen 3D's height this frame (see where it is set)
static bool UseFastMem = false; // the JIT's fast memory came on (MakeConsole)
// The pause menu's EMULATION row: on the Switch, in builds with melonDS's JIT (Black 2).
// (Not any more: FAST JIT is always used, with its automatic fallback for a start that fails
// and the interpreter when L is held. Set to 1 to bring the row back for testing.)
#define SSR_MENU_EMULATION 0

// Whether the 3D scene is drawn by the graphics chip (melonDS/src/GPU3D_GLThread.h) rather than
// by melonDS's software renderer on a thread of its own.
static bool UseGpu3D = false;
// A file that exists while the 3D on the graphics chip is on and has not yet drawn 600 frames:
// if it is there at the next start, that one hung or crashed (the whole Switch hung once), and
// the setting is turned off.
static std::string Gpu3DMarker;
// The same for the widescreen world on the graphics chip (GPU3D_WideGpu.h).
static std::string WideGpuMarker;
static uint32_t WideGpuFrames = 0;
// Whether the DS-resolution 3D picture is drawn by the graphics chip too (GPU3D_WideGpu.h's
// WideGpuDSRenderer), which goes with the widescreen world on it.
static bool UseDSGpu = false;
static void ApplyDSGpu(NDS& nds, bool on)
{
    if (on == UseDSGpu) return;
    melonDS::WideWait();
    if (on)
    {
        std::string info;
        auto r = melonDS::WideGpuMakeDS(info);
        if (!r)
        {
            fprintf(stderr, "[widegpu] the DS-resolution picture stays with the processor (%s)\n", info.c_str());
            return;
        }
        if (auto* soft = dynamic_cast<melonDS::SoftRenderer*>(&nds.GPU.GetRenderer3D())) soft->SetThreaded(false, nds.GPU);
        nds.GPU.GPU3D.SetCurrentRenderer(std::move(r));
        UseDSGpu = true;
        fprintf(stderr, "[widegpu] the DS-resolution 3D picture is drawn by the graphics chip too\n");
    }
    else
    {
        nds.GPU.GPU3D.SetCurrentRenderer(std::make_unique<melonDS::SoftRenderer>());
        UseDSGpu = false;
        if (!getenv("SSR_NO_RENDER_THREAD"))
            if (auto* soft = dynamic_cast<melonDS::SoftRenderer*>(&nds.GPU.GetRenderer3D())) soft->SetThreaded(true, nds.GPU);
        fprintf(stderr, "[widegpu] the DS-resolution 3D picture is drawn by the processor\n");
    }
}
// Whether the DS-resolution 3D picture goes to the graphics chip with the widescreen world.
static bool DSPictureOnGpu(bool headless)
{
#ifdef __SWITCH__
    return true;
#else
    return headless;
#endif
}
static bool StartWideGpu()
{
    if (!WideGpuMarker.empty())
        if (FILE* f = fopen(WideGpuMarker.c_str(), "wb"))
        {
            fclose(f);
            WideGpuFrames = 0;
        }
    std::string info;
    if (melonDS::WideGpuStart(info))
    {
        fprintf(stderr, "[widegpu] the widescreen world is drawn by the graphics chip (%s)%s%s\n",
            melonDS::WideGpuCurrent->Name(), info.empty() ? "" : ": ", info.c_str());
        return true;
    }
    fprintf(stderr, "[widegpu] the graphics chip could not be set up (%s); the processor draws the widescreen world\n",
        info.c_str());
    if (!WideGpuMarker.empty()) remove(WideGpuMarker.c_str());
    return false;
}
static uint32_t Gpu3DFrames = 0;

#ifdef SSR_GPU3D
// Each step of the 3D on the graphics chip's first frames, made to reach the log file at once.
static void Gpu3DTrace(const char* step)
{
    fprintf(stderr, "[gpu3d] %s\n", step);
    fflush(stderr);
#if defined(__SWITCH__) || defined(__linux__)
    fsync(fileno(stderr));
#endif
}
#endif

// Puts the chosen 3D renderer in place, between frames. The graphics chip's needs an OpenGL
// context (frontend/glcontext.cpp); without one the software renderer stays. The framebuffers
// stay as they are (GPU3D::SetCurrentRenderer, not GPU::SetRenderer3D, which makes new ones):
// the frame waiting to be shown points into them.
static void ApplyRenderer3D(NDS& nds, bool gpu)
{
#ifdef SSR_GPU3D
    if (gpu && !UseGpu3D)
    {
        melonDS::WideWait(); // (its threads read the software renderer's textures)
        melonDS::GLThreadRenderer::CreateContext = SsrCreateGLContext;
        melonDS::GLThreadRenderer::Enter = SsrEnterGLContext;
        melonDS::GLThreadRenderer::Leave = SsrLeaveGLContext;
        melonDS::GLThreadRenderer::Trace = Gpu3DTrace;
        if (!Gpu3DMarker.empty())
            if (FILE* f = fopen(Gpu3DMarker.c_str(), "wb"))
            {
                fclose(f);
                Gpu3DFrames = 0;
            }
        std::string info;
        auto r = melonDS::GLThreadRenderer::Start(info);
        if (r)
        {
            if (auto* soft = dynamic_cast<melonDS::SoftRenderer*>(&nds.GPU.GetRenderer3D()))
                soft->SetThreaded(false, nds.GPU);
            nds.GPU.GPU3D.SetCurrentRenderer(std::move(r));
            UseGpu3D = true;
            fprintf(stderr, "[gpu3d] on: %s\n", info.c_str());
            return;
        }
        fprintf(stderr, "[gpu3d] not available (%s): the 3D is drawn by the processor\n", info.c_str());
        if (!Gpu3DMarker.empty()) remove(Gpu3DMarker.c_str());
    }
    else if (!gpu && UseGpu3D)
    {
        melonDS::WideWait(); // (the graphics chip's thread may be drawing it)
        nds.GPU.GPU3D.SetCurrentRenderer(std::make_unique<melonDS::SoftRenderer>());
        UseGpu3D = false;
        if (!Gpu3DMarker.empty()) remove(Gpu3DMarker.c_str());
        fprintf(stderr, "[gpu3d] off\n");
    }
#else
    (void)gpu;
#endif
    // The DS-resolution 3D picture is drawn on its own thread, alongside the CPU emulation.
    if (!UseGpu3D && !getenv("SSR_NO_RENDER_THREAD"))
        if (auto* soft = dynamic_cast<melonDS::SoftRenderer*>(&nds.GPU.GetRenderer3D()))
            soft->SetThreaded(true, nds.GPU);
}

// RETROACHIEVEMENTS is on (read from the settings file before the console is made): WIDE MAP
// LOADING is left off, as it gives the console more memory and the game's map more of it, which
// can move what achievements read.
static bool AchievementsOn = false;

// Firmware has a fixed expected length. Reject incomplete or oversized files without reading
// an arbitrary amount into memory before discovering that they are not usable firmware.
static std::vector<uint8_t> ReadFirmwareFile(const std::string& path, size_t expected)
{
    FILE* file = fopen(path.c_str(), "rb");
    if (!file) return {};
    std::vector<uint8_t> data(expected);
    const bool complete = fread(data.data(), 1, data.size(), file) == data.size();
    const bool exact = complete && fgetc(file) == EOF && !ferror(file);
    const bool closed = fclose(file) == 0;
    if (!exact || !closed) data.clear();
    return data;
}

static std::unique_ptr<NDS> MakeConsole(const std::vector<uint8_t>& rom, const std::vector<uint8_t>& sav, bool fixedClock)
{
    // Black 2 and White 2 (US) get 8 MB of main RAM, for their wider map (frontend/bw2map.h).
    const bool largeMainRAM = !AchievementsOn && Bw2Map::WantsLargeRAM(rom);
    NDSCart::NDSCartArgs cartArgs;
    if (!sav.empty())
    {
        cartArgs.SRAM = std::make_unique<u8[]>(sav.size());
        memcpy(cartArgs.SRAM.get(), sav.data(), sav.size());
        cartArgs.SRAMLength = (u32)sav.size();
    }
    auto cart = NDSCart::ParseROM(rom.data(), (u32)rom.size(), nullptr, std::move(cartArgs));
    if (!cart)
    {
        fprintf(stderr, "ROM rejected by the core\n");
        return nullptr;
    }
    NDSArgs args;
    // melonDS's JIT only for a game that is not recompiled (--jit, Black 2).
    // SSR_JIT_NOFASTMEM=1: as on the Switch, where fast memory is not available, for testing.
    if (UseJit)
    {
        JITArgs jit;
        if (getenv("SSR_JIT_NOFASTMEM")) jit.FastMemory = false;
        args.JIT = jit;
    }
    else args.JIT = std::nullopt;
    // The firmware kept from before (firmware.bin, see Host::FirmwarePath), when it is one: the
    // same size as the firmware made fresh otherwise.
    if (!Host::FirmwarePath.empty())
    {
        const size_t expected = Firmware(0).Length();
#ifdef __SWITCH__
        // (A save of the settings that was cut short can leave them in the rollback copy alone.)
        {
            std::error_code missing;
            if (!std::filesystem::exists(Host::FirmwarePath, missing) && !missing)
                rename((Host::FirmwarePath + ".old").c_str(), Host::FirmwarePath.c_str());
        }
#endif
        const auto firmware = ReadFirmwareFile(Host::FirmwarePath, expected);
        if (!firmware.empty())
        {
            args.Firmware = Firmware(firmware.data(), (u32)firmware.size());
            fprintf(stderr, "[firmware] %s\n", Host::FirmwarePath.c_str());
        }
        else
        {
            std::error_code error;
            if (std::filesystem::exists(std::filesystem::u8path(Host::FirmwarePath), error))
                fprintf(stderr, "[firmware] cannot use %s; expected exactly %zu bytes; a fresh firmware is used\n", Host::FirmwarePath.c_str(), expected);
        }
    }
    auto nds = std::make_unique<NDS>(std::move(args));
#ifdef JIT_ENABLED
    UseFastMem = UseJit && nds->JIT.FastMemoryEnabled();
#endif
    nds->SetNDSCart(std::move(cart));
    nds->LargeMainRAM = largeMainRAM;
    nds->Reset();
    nds->SetupDirectBoot("game.nds");
    SetClock(*nds, fixedClock);
    nds->Start();
    return nds;
}

struct TraceState
{
    u32 r[16];
    u32 cpsr;
    s32 cycles;
    u64 ts;
};

static std::vector<TraceState> TraceLog;
static size_t TracePos = 0;
static uint32_t TraceFrame = 0;
static bool TraceFailed = false;
static u32 TracePrevR15 = 0, TracePrevCPSR = 0;

static void TraceCapture(ARMv5* cpu, TraceState& st)
{
    memcpy(st.r, cpu->R, sizeof(st.r));
    st.cpsr = cpu->CPSR;
    st.cycles = cpu->Cycles;
    st.ts = cpu->NDS.ARM9Timestamp;
}

static void TraceRecord(ARMv5* cpu, void*)
{
    TraceLog.emplace_back();
    TraceCapture(cpu, TraceLog.back());
}

static void TraceDump(const char* tag, const TraceState& st)
{
    fprintf(stderr, "  %s:", tag);
    for (int i = 0; i < 16; i++) fprintf(stderr, " r%d=%08x", i, st.r[i]);
    fprintf(stderr, " cpsr=%08x cycles=%d ts=%llu\n", st.cpsr, st.cycles, (unsigned long long)st.ts);
}

static void TraceCompare(ARMv5* cpu, void*)
{
    if (TraceFailed) return;
    TraceState now;
    memset(&now, 0, sizeof(now));
    TraceCapture(cpu, now);
    bool bad = TracePos >= TraceLog.size();
    if (!bad)
    {
        const TraceState& want = TraceLog[TracePos];
        bad = memcmp(want.r, now.r, sizeof(now.r)) != 0 || want.cpsr != now.cpsr ||
            want.cycles != now.cycles || want.ts != now.ts;
    }
    if (bad)
    {
        TraceFailed = true;
        bool thumb = (TracePrevCPSR & 0x20) != 0;
        fprintf(stderr, "LOCKSTEP MISMATCH frame %u instruction #%zu at %08x (%s) opcode %08x\n",
            TraceFrame, TracePos, TracePrevR15 - (thumb ? 2 : 4), thumb ? "thumb" : "arm", cpu->CurInstr);
        if (TracePos < TraceLog.size()) TraceDump("interp", TraceLog[TracePos]);
        else fprintf(stderr, "  interp: ran fewer instructions this frame (%zu)\n", TraceLog.size());
        TraceDump("recomp", now);
    }
    TracePos++;
    TracePrevR15 = cpu->R[15];
    TracePrevCPSR = cpu->CPSR;
}

// Decides which DS screen should be the large one on a single display.
//
// Two signals: a screen showing one flat colour has nothing to look at, and some
// applications (recognised by their per-frame function having just run) are driven
// from the bottom screen. A manual swap overrides the decision until it next changes.
struct AutoFocus
{
    int mode = 0;              // 0 automatic, 1 top screen large, 2 bottom screen large
    bool wantBottom = false;   // current automatic decision
    bool manualFlip = false;
    int pending = 0;           // frames the opposite decision has been stable
    std::vector<const RcApp*> bottomApps;
    std::vector<const RcApp*> athlonApps;
    std::vector<const RcApp*> touchOnlyApps; // played only by touch: the stick touch cursor comes on there

    void Init()
    {
        // Applications whose controls and content are on the bottom screen.
        static const char* names[] = {
            "Bag", "PartyMenu", "NamingScreen", "Pokegear", "GearConfigure", "GearMap", "GearPhone", "GearRadio",
            "TownMap", "PCBox", "EasyChat", "VoltorbFlip", "Pokedex", "ScratchOffCards", "AlphPuzzle",
            "TrainerCard", "TrainerCardSignature", "BugContestSwapMon", "WirelessTradeSelectMon", "OptionsMenu",
            "MainMenu", "CheckSave", "DeleteSave", "ApricornBox", "PalPad", "BerryPots",
        };
        for (unsigned i = 0; i < rc_num_apps; i++)
            for (const char* n : names)
                if (!strcmp(rc_apps[i].name, n)) bottomApps.push_back(&rc_apps[i]);
        // The Pokeathlon: choosing the Pokemon and the events are played on the touch screen,
        // but the announcer talks in a box on the top screen and each event's title card is
        // on the top screen alone (see AthlonBottom).
        for (unsigned i = 0; i < rc_num_apps; i++)
            if (!strcmp(rc_apps[i].name, "PokeathlonCourse") || !strcmp(rc_apps[i].name, "PokeathlonUnkApp"))
                athlonApps.push_back(&rc_apps[i]);
        // The Ruins of Alph's sliding puzzle takes no buttons at all, not even to quit (GitHub #108).
        for (unsigned i = 0; i < rc_num_apps; i++)
            if (!strcmp(rc_apps[i].name, "AlphPuzzle") || !strcmp(rc_apps[i].name, "TrainerCardSignature"))
                touchOnlyApps.push_back(&rc_apps[i]);
    }

    // A HeartGold/SoulSilver text box on the top screen: white across its middle rows and the
    // dark end with the arrow at the right. (The Pokemon chooser's medal panel is white in
    // the same place but runs to the edge.)
    static bool TopTextBox(const u32* top)
    {
        auto light = [](u32 c) { return ((c >> 16) & 0xFF) >= 0xD8 && ((c >> 8) & 0xFF) >= 0xD8 && (c & 0xFF) >= 0xD8; };
        auto dark = [](u32 c) { return ((c >> 16) & 0xFF) < 0x70 && ((c >> 8) & 0xFF) < 0x70 && (c & 0xFF) < 0x70; };
        int n = 0;
        for (int y : { 160, 168, 176 })
            for (int x = 16; x < 228; x++) n += light(top[y * 256 + x]);
        return n >= 3 * 212 * 6 / 10 && dark(top[168 * 256 + 244]) && dark(top[168 * 256 + 248]);
    }

    // The Pokeathlon on the touch screen, except while the announcer talks or the touch
    // screen is empty (an event's title card).
    bool AthlonBottom(bool active, const u32* top, const u32* bot) const
    {
        return active && top && bot && !Blank(bot) && !TopTextBox(top);
    }

    static bool Blank(const u32* fb)
    {
        u32 c = fb[0] & 0xFFFFFF;
        for (int i = 1; i < 256 * 192; i++)
            if ((fb[i] & 0xFFFFFF) != c) return false;
        return true;
    }

    // appBottom: one of bottomApps is starting, running or ending (its probes, which see
    // the start and end too, unlike the check below).
    void Update(const u32* top, const u32* bot, bool fieldNow = false, bool appBottom = false)
    {
        bool topBlank = Blank(top), botBlank = Blank(bot);
        bool want = wantBottom;
        int hold = 12;
        if (topBlank && botBlank)
            ; // fade or load: keep whatever is showing
        else if (appBottom && !fieldNow)
        {
            // Straight to the bottom screen, even while it is still dark and the other one
            // is not: an application loading draws one screen before the other, and
            // following that showed the top screen first and then switched.
            want = true;
            hold = 1;
        }
        else if (fieldNow && !topBlank)
        {
            // Back in the overworld: the application that was open is over, even though
            // its code ran a few frames ago.
            want = false;
            hold = 1;
        }
        else if (topBlank)
        {
            if (fieldNow)
            {
                // Overworld fade or a cave load: the top screen is one colour for a while.
                // Stay on the world. Treating that darkness as an application left Dark Cave
                // on the touch screen (GitHub #5).
                want = false;
                hold = 1;
            }
            else
            {
                // A top screen of one colour is also what a flash or fade looks like for a
                // moment, so this has to last before the bottom screen is shown instead.
                want = true;
                hold = 45;
            }
        }
        else if (botBlank)
            want = false;
        else
        {
            want = false;
            for (const RcApp* app : bottomApps)
                if (rc_ran_recently(app->section, app->execAddr, 6)) want = true;
        }
        if (want == wantBottom)
        {
            pending = 0;
            return;
        }
        // Require the new state to hold briefly so transitions do not flicker.
        if (++pending >= hold)
        {
            wantBottom = want;
            manualFlip = false;
            pending = 0;
        }
    }

    bool Swapped() const
    {
        bool base = mode == 0 ? wantBottom : mode == 2;
        return base != manualFlip;
    }
};

// Software version of what the window shows, for screenshots.
static void Compose(const Layout& layout, int w, int h, const u32* top, const u32* bot, std::vector<uint32_t>& out)
{
    out.assign((size_t)w * h, 0);
    SDL_Rect rects[2];
    LayoutRects(layout, w, h, rects);
    int first = LayoutDrawFirst(layout);
    for (int n = 0; n < 2; n++)
    {
        int i = n == 0 ? first : 1 - first;
        const SDL_Rect& r = rects[i];
        const u32* src = i == 0 ? top : bot;
        if (r.w <= 0 || r.h <= 0) continue;
        for (int y = 0; y < r.h; y++)
        {
            int dy = r.y + y;
            if (dy < 0 || dy >= h) continue;
            const u32* row = src + (y * 192 / r.h) * 256;
            for (int x = 0; x < r.w; x++)
            {
                int dx = r.x + x;
                if (dx >= 0 && dx < w) out[(size_t)dy * w + dx] = row[x * 256 / r.w];
            }
        }
    }
}

// DS buttons from the keyboard (the keys in CONTROLS, Controls::DefaultKey to start with).
static uint32_t KeyboardKeys()
{
    // (The Linux test build's keyboard: the DS's buttons, fixed.)
    const Uint8* st = SDL_GetKeyboardState(nullptr);
    static const std::pair<int, int> keys[12] = { { SDL_SCANCODE_X, KEY_A }, { SDL_SCANCODE_Z, KEY_B }, { SDL_SCANCODE_S, KEY_X },
        { SDL_SCANCODE_A, KEY_Y }, { SDL_SCANCODE_Q, KEY_L }, { SDL_SCANCODE_W, KEY_R }, { SDL_SCANCODE_RETURN, KEY_START },
        { SDL_SCANCODE_BACKSPACE, KEY_SELECT }, { SDL_SCANCODE_UP, KEY_UP }, { SDL_SCANCODE_DOWN, KEY_DOWN },
        { SDL_SCANCODE_LEFT, KEY_LEFT }, { SDL_SCANCODE_RIGHT, KEY_RIGHT } };
    uint32_t k = 0;
    for (const auto& key : keys)
        if (st[key.first]) k |= 1 << key.second;
    return k;
}

// Draws the overlay canvas over an ARGB image of the same size.
static void BlendCanvas(const Canvas& c, std::vector<uint32_t>& img, int width, int height)
{
    // A differently sized export omits the window-sized overlay rather than changing its row stride.
    if (width <= 0 || height <= 0 || c.w != width || c.h != height ||
        img.size() != (size_t)width * height || c.px.size() != img.size()) return;
    for (size_t i = 0; i < img.size(); i++)
    {
        uint32_t o = c.px[i];
        uint32_t a = o >> 24;
        if (!a) continue;
        if (a == 255)
        {
            img[i] = o;
            continue;
        }
        uint32_t d = img[i];
        uint32_t r = (((o >> 16) & 0xFF) * a + ((d >> 16) & 0xFF) * (255 - a)) / 255;
        uint32_t g = (((o >> 8) & 0xFF) * a + ((d >> 8) & 0xFF) * (255 - a)) / 255;
        uint32_t b2 = ((o & 0xFF) * a + (d & 0xFF) * (255 - a)) / 255;
        img[i] = 0xFF000000 | (r << 16) | (g << 8) | b2;
    }
}

static bool WriteSnapshot(NDS& nds, const std::string& path, uint32_t frame)
{
    Savestate st;
    if (!nds.DoSavestate(&st) || st.Error) return false;
    st.Finish();
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool wrote = fwrite(&frame, 4, 1, f)==1 && fwrite(st.Buffer(), 1, st.Length(), f)==st.Length();
    const bool closed = fclose(f)==0;
    return wrote && closed;
}

// Snapshot file: 4-byte frame number, then the core's savestate.
// *touched is set once the core has started to take the state in: a failure after that
// leaves the console half-loaded (and its save replaced by the state's).
static bool ReadSnapshot(NDS& nds, const std::string& path, uint32_t* frame, bool* touched = nullptr)
{
    if (touched) *touched = false;
    std::vector<uint8_t> blob = ReadFile(path);
    if (blob.size() <= 4) return false;
    Savestate st(blob.data() + 4, (u32)blob.size() - 4, false);
    if (st.Error) return false;
    if (touched) *touched = true;
    if (!nds.DoSavestate(&st) || st.Error) return false;
    if (frame) memcpy(frame, blob.data(), 4);
    rc_reset();
    return true;
}

int main(int argc, char** argv)
{
#if defined(__linux__) && !defined(__ANDROID__)
    // (#250: Linux at 120 Hz or more holds each picture for 2 or 4 refreshes (the swap interval); on a
    // variable refresh screen (G-Sync, FreeSync) a refresh lasts as long as the screen waits, about 100 ms
    // a picture. FullDex's window keeps the screen's fixed rate: NVIDIA's and Mesa's switches for that,
    // set before the first window unless they are set already. The pacing also falls back by itself.)
    setenv("__GL_GSYNC_ALLOWED", "0", 0);
    setenv("__GL_VRR_ALLOWED", "0", 0);
    setenv("adaptive_sync", "false", 0);
#endif
    Options opt;
#ifdef __SWITCH__
    // Started from the Homebrew Menu: the ROM, save and settings are in the app's folder
    // on the SD card (sdmc:/switch/ssrecomp), and the log goes there too.
    if (!SwitchPlatform::Start(argc, argv)) return 1;
#endif
    if (!ParseArgs(argc, argv, opt))
    {
        Usage();
        return 2;
    }
    if (RomHacks::EndsWithCi(opt.rom, ".gba"))
    {
        GbaPlayer::Options gba;
        gba.rom = opt.rom;
        gba.save = opt.save;
        gba.config = opt.config;
        gba.noSave = opt.noSave;
        gba.script = opt.script;
        gba.shotDir = opt.shotDir;
        gba.shotEvery = opt.shotEvery;
        gba.frames = opt.frames;
        bool toList = false;
        const int code = GbaPlayer::Play(gba, toList);
#ifdef __SWITCH__
        if (toList) SwitchPlatform::BackToList();
        SwitchPlatform::Finish();
#endif
        return code;
    }
    if (opt.jit)
    {
        UseJit = true;
        opt.recomp = false;
    }
#ifdef __SWITCH__
    fprintf(stderr, "[switch] emulation: %s\n", UseJit ? "JIT" : opt.recomp ? "recompiled code" : "interpreter");
#endif
    if (opt.save.empty()) opt.save = opt.rom + ".sav";
#ifdef __SWITCH__
    {
        // A save left aside by FlushSave when the console went off between its two renames.
        const std::string old = opt.save + ".old";
        FILE* f = fopen(opt.save.c_str(), "rb");
        if (f) fclose(f);
        else if (rename(old.c_str(), opt.save.c_str()) == 0) fprintf(stderr, "[switch] save restored from %s\n", old.c_str());
    }
#endif

    std::vector<uint8_t> rom = ReadFile(opt.rom);
    FuncWatch::RomPath = opt.rom; // (for a function table that reads its first bytes from it)
    // Pokemon SoulSilver (US): its new game's first menu is skipped (see where keys are sent).
    // (HeartGold too: the same game where it matters here.)
    const bool soulSilverRom = rom.size() > 0x10 && (IsGame(std::string((const char*)&rom[0x0C], 4), "IPGE") || IsGame(std::string((const char*)&rom[0x0C], 4), "IPKE"));
    if (rom.empty())
    {
        fprintf(stderr, "cannot read ROM: %s\n", opt.rom.c_str());
        return 1;
    }

    // Clean regional releases must match their validated profile. Recognised ROM hacks
    // deliberately change its bytes, revision or size; they use normal emulation instead.
    if (const char* problem = RegionalProfiles::Check(rom.data(),rom.size()))
    {
        if (!opt.romHack)
        {
            fprintf(stderr,"[regional] %s ROM unchanged; no save was loaded.\n",problem);
            return 1;
        }
        opt.recomp = false;
        fprintf(stderr,"[regional] ROM hack: %s Continuing with normal emulation.\n",problem);
    }

    std::vector<uint8_t> sav = ReadFile(opt.save);
    fprintf(stderr, "ROM %s: %zu bytes; save %s: %zu bytes\n", opt.rom.c_str(), rom.size(), opt.save.c_str(), sav.size());
    // A save that is there but cannot be read (permissions, a failing drive) is not an empty one:
    // starting fresh would write over it at the first in-game save, and the backup at start
    // could not copy it either.
    if (!opt.noSave && sav.empty())
    {
        std::error_code ec;
        const auto size = std::filesystem::file_size(std::filesystem::u8path(opt.save), ec);
        if (!ec && size > 0)
        {
            char msg[1024];
            snprintf(msg, sizeof msg, "The save %s (%ju bytes) cannot be read, so the game was not started: a new game would write over it. Check the file's permissions.", opt.save.c_str(), (uintmax_t)size);
            fprintf(stderr, "%s\n", msg);
            if (!opt.headless && !opt.testRun) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Save could not be read", msg, nullptr);
            return 1;
        }
    }
    // (RETROACHIEVEMENTS from the settings file now: the console is made differently with it on.)
    if (!opt.headless && !opt.lockstep && Achievements::Available())
    {
        std::ifstream f(opt.config);
        std::string line;
        while (std::getline(f, line))
            if (line == "ra=1" || line == "ra=1\r") AchievementsOn = true;
    }
    // The DS firmware (the console's own settings: the Nintendo Wi-Fi Connection setup, its DNS
    // among them) in firmware.bin beside the saves, one for all the games as on a DS. Before,
    // every start made fresh firmware and those settings were lost (GitHub #39). Not in tests,
    // unless SSR_FIRMWARE names a file.
    if (const char* e = getenv("SSR_FIRMWARE")) Host::FirmwarePath = e;
    else if (!opt.noSave && !opt.headless)
    {
        const size_t fwSlash = opt.save.find_last_of("/\\");
        Host::FirmwarePath = (fwSlash == std::string::npos ? std::string(".") : opt.save.substr(0, fwSlash)) + "/firmware.bin";
    }
    auto nds = MakeConsole(rom, sav, opt.headless);
    if (!nds) return 1;
    const std::string gameCode = rom.size() >= 0x200 ? std::string((const char*)&rom[0x0C], 4) : std::string();
#ifdef __SWITCH__
    if (UseJit) fprintf(stderr, "[switch] fast memory: %s\n", UseFastMem ? "on" : "off");
#endif
    nds->ARM9.RecompEnable = opt.recomp;

    // Lockstep: a second console on the plain interpreter runs each frame first and
    // records the CPU state after every instruction; the recompiled console must match.
    std::unique_ptr<NDS> ref;
    if (opt.lockstep)
    {
        ref = MakeConsole(rom, sav, true);
        if (!ref) return 1;
        nds->ARM9.RecompEnable = true;
        rc_single = true;
        ref->ARM9.TraceHook = TraceRecord;
        nds->ARM9.TraceHook = TraceCompare;
    }
    // (RETROACHIEVEMENTS finds the game's set by the ROM's fingerprint: taken while the ROM is here.)
    const std::string romFingerprint = !opt.headless && !opt.lockstep ? Achievements::Fingerprint(rom) : std::string();
    // The cartridge has its own copy now; Black 2's ROM is about 300 MB, which counts on the Switch.
    rom.clear();
    rom.shrink_to_fit();

    std::vector<ScriptEvent> script;
    if (!opt.script.empty()) script = LoadScript(opt.script);

    // Function tracing: a probe on every known function.
    std::vector<std::pair<int, std::string>> traceProbes;
    // A game that is not recompiled: which of its functions run comes from a table and a hook
    // on the interpreter instead of recompiled-code probes.
    static FuncWatch funcWatch;
    const bool funcWatchOn = !opt.funcs.empty() && funcWatch.Load(opt.funcs);
    // A SoulSilver build without the recompiled code (tools/soulsilver/tables_only.py) started
    // without --jit or --interp: the interpreter, rather than calling code that is not there.
    if (nds->ARM9.RecompEnable && !ref && rc_num_chunks && !rc_chunks[0].fn)
    {
        fprintf(stderr, "[recomp] this build has no recompiled code: running on the interpreter\n");
        nds->ARM9.RecompEnable = opt.recomp = false;
    }
    // SoulSilver without its recompiled code (--interp, --jit): which of its functions and
    // overlays run, for the layouts, comes from the core's watch instead (runtime/recomp_rt.cpp).
    // With tables that hold no code of the game (tools/soulsilver/tables_only.py), the overlays'
    // code it compares is read from this ROM first, which tells SoulSilver from HeartGold too.
    if (!nds->ARM9.RecompEnable && !funcWatchOn && rc_num_chunks && rc_portable_needed())
    {
        struct PortableRom {
            NdsOverlays overlays;
            std::map<int, std::vector<unsigned char>> images;
            const unsigned char* Read(int id, unsigned* size, unsigned* ram) {
                const auto* ov = overlays.Get((uint32_t)id);
                if (!ov) return nullptr;
                const unsigned base = PortableOverlayBase(id);
                *ram = base ? base : ov->ram;
                if (!base || ov->ram < base) {
                    *ram = ov->ram;
                    *size = (unsigned)ov->data.size();
                    return ov->data.data();
                }
                // Sections may move between languages. Images start at the
                // lowest supported base, just as the address-only watch tables do.
                if (ov->ram - base > 0x400000) return nullptr;
                auto& image = images[id];
                image.assign(std::max<size_t>(PortableOverlaySize(id), ov->ram - base + ov->data.size()), 0);
                std::copy(ov->data.begin(), ov->data.end(), image.begin() + (ov->ram - base));
                *size = (unsigned)image.size();
                return image.data();
            }
        } portableRom;
        char code[4] = {};
        if (FILE* f = fopen(opt.rom.c_str(), "rb"))
        {
            if (fseek(f, 0x0C, SEEK_SET) != 0 || fread(code, 1, 4, f) != 4) memset(code, 0, 4);
            fclose(f);
        }
        if (portableRom.overlays.Open(opt.rom))
            rc_portable_load(code, [](void* user, int id, unsigned* size, unsigned* ram) -> const unsigned char* {
                return static_cast<PortableRom*>(user)->Read(id, size, ram);
            }, &portableRom);
        else
            fprintf(stderr, "[recomp] cannot read the overlays of %s\n", opt.rom.c_str());
    }
    if (!nds->ARM9.RecompEnable && !funcWatchOn && rc_num_chunks) rc_watch_attach(*nds);
    static GameMusic gameMusic;
    gameMusic.Attach(*nds);
    // (Attached once the layouts' functions are known, below.)
    if (!opt.traceFuncsAt.empty() && !funcWatchOn)
    {
        std::ifstream f(opt.symbols);
        std::string sec, name;
        unsigned addr, size;
        while (f >> sec >> std::hex >> addr >> size >> name)
        {
            int p = rc_add_probe(sec.c_str(), addr);
            if (p >= 0) traceProbes.emplace_back(p, sec + ":" + name);
        }
        fprintf(stderr, "[trace] %zu function probes\n", traceProbes.size());
    }

    uint32_t frame = 0;
    if (!opt.stateLoad.empty())
    {
        for (NDS* n : { ref.get(), nds.get() })
        {
            if (n && !ReadSnapshot(*n, opt.stateLoad, &frame))
            {
                fprintf(stderr, "cannot load snapshot: %s\n", opt.stateLoad.c_str());
                return 1;
            }
        }
    }
    if (opt.relative && frame)
    {
        // (Test runs written without knowing which frame the snapshot was made at.)
        std::set<uint32_t> at;
        for (uint32_t f : opt.shotAt) at.insert(f + frame);
        opt.shotAt = at;
        if (opt.frames) opt.frames += frame;
        if (opt.stopAt) opt.stopAt += frame;
        if (opt.stateSaveAt) opt.stateSaveAt += frame;
        for (ScriptEvent& ev : script)
        {
            ev.start += frame;
            ev.end += frame;
        }
        fprintf(stderr, "[test] the snapshot is at frame %u; the run's frames count from there\n", frame);
    }
    // A snapshot carries the clock of when it was made; play goes on at the current time.
    if (!opt.headless || getenv("SSR_CLOCK")) SetClock(*nds, opt.headless);

    const size_t slash = opt.save.find_last_of("/\\");
    std::string dir = slash == std::string::npos ? "." : opt.save.substr(0, slash);
    if (opt.config.empty()) opt.config = dir + "/ssrecomp.cfg";
    bool lastFieldForSpeed=false;
    if (!opt.noSave) BackupSave(opt.save);

    Settings cfg;
    if (!opt.headless) cfg.Load(opt.config, opt.save);
    // RETROACHIEVEMENTS (achievements.h): the account logs in (when it is on) and this game's
    // achievements load as the game starts. Not in a test run (headless, lockstep).
    if (!opt.headless && !opt.lockstep && Achievements::Available())
    {
        const std::string cfgPath = opt.config;
        {
            // (The achievements' badges, kept beside the settings file once they have come.)
            const size_t cs = cfgPath.find_last_of("/\\");
            Achievements::SetBadgeFolder((cs == std::string::npos ? std::string(".") : cfgPath.substr(0, cs)) + "/ra-badges");
        }
        Achievements::Start(&cfg.ra, std::string("baNXtte/") + SSR_RA_VERSION, [&cfg, cfgPath]() { cfg.Save(cfgPath); });
        Achievements::SetGame(nds.get(), romFingerprint);
    }
    for (const std::string& kv : opt.sets) cfg.Apply(kv);
    if (!opt.sets.empty() || opt.keepSettings) cfg.readOnly = true;
    if (opt.layoutGiven || opt.headless) cfg.layout = opt.layout;
#ifndef __SWITCH__
    cfg.fullscreen = opt.fullscreen;
#endif
    if (!opt.autoFocus) cfg.focusMode = 1;
    if (opt.headless) cfg.fps60 = false; // tests compare images with the plain renderer unless asked
    if (opt.interp60 >= 0) cfg.fps60 = opt.interp60 == 1;
    nds->GPU.GPU3D.InterpolationEnabled = cfg.fps60 && !opt.lockstep;
    // The 3D scene: by the graphics chip where chosen (not in headless tests unless asked),
    // otherwise by the processor on a thread of its own. If the graphics chip was on last time
    // and the game never got 600 frames into it (see Gpu3DMarker), it is turned off.
    bool gpu3dWanted = opt.gpu3d >= 0 ? opt.gpu3d == 1 : (cfg.gpu3d && !opt.headless && !opt.lockstep);
#ifdef SSR_GPU3D
    if (opt.gpu3d < 0 && !opt.headless)
    {
        Gpu3DMarker = opt.config + ".gpu3d-starting";
        if (FILE* f = fopen(Gpu3DMarker.c_str(), "rb"))
        {
            fclose(f);
            remove(Gpu3DMarker.c_str());
            gpu3dWanted = cfg.gpu3d = false;
            cfg.Save(opt.config);
            fprintf(stderr, "[gpu3d] the 3D on the graphics chip did not keep going last time: "
                "turned off (3D ON GPU in the pause menu turns it back on)\n");
        }
    }
#endif
    ApplyRenderer3D(*nds, gpu3dWanted);

    // The widescreen world by the graphics chip (GPU3D_WideGpu.h): deko3D on the Switch;
    // elsewhere OpenGL, for comparing with the software rasteriser in headless tests (its
    // context is then current on this thread, which is the one that draws).
    {
        if (opt.wideGpu < 0 && getenv("SSR_WIDE_GPU")) opt.wideGpu = atoi(getenv("SSR_WIDE_GPU")) ? 1 : 0;
        bool want = opt.wideGpu >= 0 ? opt.wideGpu == 1 : cfg.wideGpu;
#if !defined(__SWITCH__) && !SSR_WORLD_ON_GPU
        want = want && opt.headless;
#endif
#ifdef SSR_GPU3D
        if (want && UseGpu3D) want = false; // (the 3D on the graphics chip draws the wide view itself)
        melonDS::GLThreadRenderer::CreateContext = SsrCreateGLContext;
        melonDS::WideGpuGLGetProc = SsrGLGetProc;
#ifndef __SWITCH__
        // In play its drawing goes on a thread of its own (the headless tests keep everything on
        // their one thread).
        melonDS::WideGpuGLThreaded = !opt.headless;
        melonDS::WideGpuGLRelease = SsrReleaseGLContext;
#endif
#endif
        // If it was on last time and the game never got 600 frames into it (a file made when it
        // starts and removed after that says so), it is turned off.
        if (opt.wideGpu < 0 && !opt.headless && !opt.testRun)
        {
            WideGpuMarker = opt.config + ".widegpu-starting";
            if (FILE* f = fopen(WideGpuMarker.c_str(), "rb"))
            {
                fclose(f);
                remove(WideGpuMarker.c_str());
                if (cfg.wideGpu)
                {
#ifdef __SWITCH__
                    // (For this start only: there is no menu row to turn it back on, and the
                    // next start tries again.)
                    want = false;
                    fprintf(stderr, "[widegpu] the world on the graphics chip did not keep going last time: "
                        "the processor draws it this time\n");
#else
                    want = cfg.wideGpu = false;
                    cfg.Save(opt.config);
                    fprintf(stderr, "[widegpu] the world on the graphics chip did not keep going last time: turned off "
                        "(WORLD ON GPU in the pause menu turns it back on)\n");
#endif
                }
            }
        }
        // (The DS-resolution picture too, on the Switch and in the tests; a PC's processor draws
        // that small picture in no time.)
        if (want && StartWideGpu() && cfg.ds3dGpu && opt.ds3dGpu != 0 && DSPictureOnGpu(opt.headless)) ApplyDSGpu(*nds, true);
    }

    // SSR_PERF=1 prints where the time of a frame goes, averaged over 300 frames.
    const bool perfOn = getenv("SSR_PERF") != nullptr;
    // SSR_EMU_PROF=1 (--env SSR_EMU_PROF=1 in a test run) adds where the emulation's time went
    // (melonDS/src/SsrProf.h).
    SsrProf::On = perfOn && getenv("SSR_EMU_PROF") != nullptr;
    SDL_Window* window = nullptr;
    // When the screen is near 60 Hz (or 120, 240), pictures follow its refresh instead of the
    // DS clock. Set where the renderer is created; the frame loop reads them.
    bool syncToDisplay = false;
    int refreshesPerFrame = 1;
    bool swapPaced = false; // (Linux, 120 Hz and up: the driver holds each picture refreshesPerFrame refreshes)
    int swapQuick = 0;      // (pictures in a row the driver handed back at once: it said it paces them, but does not)
    int swapSlow = 0;       // (pictures in a row it held far longer than its refreshes: a variable refresh screen, #250)
    double refreshPeriod = 1001.0 / 60000.0;
    double screenPace = 0; // Android: seconds a picture when the frames keep the screen's rate (0: the DS's own)
    SDL_Renderer* renderer = nullptr;
    SDL_Texture* tex[2] = { nullptr, nullptr };
    SDL_Texture* overlayTex = nullptr;
    int overlayTexW = 0, overlayTexH = 0;
    bool canvasStale = true; // (the canvas drawn again since its texture was filled: see menuKeep)
    SDL_AudioDeviceID audio = 0;
    Pads pads;
    Layout layout = LayoutFromName(cfg.layout);
    const uint8_t* singleScreenFlag = nullptr; // set by the ROM: nonzero while a scene needs both screens
    LayoutMode preSingleLayout = LayoutMode::Merged;
    uint32_t singleFieldFrame = 0; // the last frame the overworld ran in a single-screen build
    bool singleScreenRom = false; // a SINGLE_SCREEN build of the decompilation (see the main loop)
    AutoFocus focus;
    focus.mode = cfg.focusMode;
    focus.manualFlip = opt.swapped;
    focus.Init();
    layout.swapped = focus.Swapped();

    auto applySmooth = [&]() {
        for (int i = 0; i < 2; i++)
            if (tex[i]) SDL_SetTextureScaleMode(tex[i], cfg.smooth ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
    };

    if (!opt.headless)
    {
#ifdef __SWITCH__
        // The touch screen is read from its finger events (see switchFinger), not as a mouse.
        SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
#endif
        // The controller keeps working while another window has the focus (on Windows SDL
        // otherwise ignores it then, as when the game was started from the setup window).
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0)
        {
            fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
            return 1;
        }
        int w, h;
        LayoutNativeSize(layout, w, h);
        w *= opt.scale;
        h *= opt.scale;
        const char* windowTitle = "baNXtte";
        window = SDL_CreateWindow(windowTitle, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
            w, h,
            SDL_WINDOW_RESIZABLE |
            (cfg.fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0));
        // Started from the game list, this window comes after the list's has closed, and Windows
        // left it behind without the focus: the keyboard and controllers did nothing until it was
        // clicked. The list's window was this program's, so it may take the focus.
        if (window) SDL_RaiseWindow(window);
        // The OpenGL ES renderer uploads the picture several times faster than SDL's default
        // (desktop OpenGL) on the machines this was measured on. SDL_RENDER_DRIVER overrides.
        // Not on Windows: there OpenGL ES can come with a framebuffer that converts to sRGB,
        // which washes the colours out (seen on AMD). SDL's default on Windows is Direct3D 9,
        // which in a borderless window does not wait for the display's refresh (the desktop
        // samples the picture on its own clock). Direct3D 11 does wait. The widescreen world
        // keeps its own OpenGL context on a hidden window (glcontext_wgl.cpp), so this does
        // not touch it.
        if (!getenv("SDL_RENDER_DRIVER")) SDL_SetHint(SDL_HINT_RENDER_DRIVER, "opengles2");
        Uint32 rendererFlags = SDL_RENDERER_ACCELERATED;
#if   !defined(__SWITCH__) && !defined(__ANDROID__)
        // Windows and Linux: in step with the screen (vsync) when it shows 60 pictures a
        // second or a multiple of that (59.94 or 60, 120, 240 Hz). The pictures then follow
        // that refresh, not the DS's own 59.8 a second. Keeping both, the two walk past each
        // other: Windows reports a 59.94 Hz 4K screen as 59, and for seconds at a time a
        // picture was shown twice and the next one left out (a jolt on a patterned floor or
        // the edges of trees as the camera moved, Black 2's stairs at Aspertia). A 120 Hz or
        // 240 Hz screen shows each picture across two or four refreshes, so the game stays
        // near 60 rather than running at the screen's rate. SSR_VSYNC=0 or 1 decides it instead.
        {
            SDL_DisplayMode mode;
            const int display = SDL_GetWindowDisplayIndex(window);
            int hz = display >= 0 && SDL_GetCurrentDisplayMode(display, &mode) == 0 ? mode.refresh_rate : 0;
            const int near60 = hz > 0 ? (hz + 30) / 60 * 60 : 0;
            bool vsync = near60 > 0 && std::abs(hz - near60) <= 1;
            if (const char* v = getenv("SSR_VSYNC")) vsync = v[0] == '1';
            fprintf(stderr, "[display] %d Hz: pictures handed over %s\n", hz, vsync ? "in step with the screen (vsync)" : "at their own times");
            if (vsync)
            {
                rendererFlags |= SDL_RENDERER_PRESENTVSYNC;
                // Windows rounds 59.94 down to 59, and 119.88 down to 119 (the same for 23.976,
                // 29.97 and the other rates one under a round number of thousands).
                const bool pulledDown = hz == 23 || hz == 29 || hz == 47 || hz == 59 || hz == 71 || hz == 95 || hz == 119 || hz == 143 || hz == 239;
                refreshPeriod = hz <= 0 ? 1001.0 / 60000.0 : pulledDown ? 1001.0 / ((hz + 1) * 1000.0) : 1.0 / hz;
                refreshesPerFrame = hz > 0 ? std::max(1, (hz + 30) / 60) : 1;
                syncToDisplay = true;
                if (syncToDisplay)
                    fprintf(stderr, "[display] one picture every %d refresh%s\n", refreshesPerFrame, refreshesPerFrame == 1 ? "" : "es");
                else fprintf(stderr, "[display] stable DS frame clock (experimental display pacing disabled)\n");
            }
        }
#endif
        renderer = SDL_CreateRenderer(window, -1, rendererFlags);
#ifdef SSR_GPU3D
        // (Its OpenGL context, which the 3D on the graphics chip hands back after each turn.)
        if (renderer) SsrSetSdlContext(window, SDL_GL_GetCurrentContext());
#endif
        if (!renderer)
        {
            fprintf(stderr, "SDL accelerated renderer failed: %s; trying fallback\n", SDL_GetError());
            SDL_SetHint(SDL_HINT_RENDER_DRIVER, "");
            renderer = SDL_CreateRenderer(window, -1, rendererFlags);
        }
        if (!renderer)
        {
            fprintf(stderr, "SDL renderer failed: %s; trying without vsync\n", SDL_GetError());
            syncToDisplay = false;
            renderer = SDL_CreateRenderer(window, -1, 0);
        }
        if (!window || !renderer)
        {
            fprintf(stderr, "cannot create window: %s\n", SDL_GetError());
            return 1;
        }
        {
            // In every log: bug reports about the picture need to know this.
            SDL_RendererInfo info;
            if (SDL_GetRendererInfo(renderer, &info) == 0)
                fprintf(stderr, "SDL renderer %s, video driver %s\n", info.name, SDL_GetCurrentVideoDriver());
        }
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__ANDROID__) && !defined(__SWITCH__)
        // Linux at 120 Hz or more (a Steam Deck docked at 120, #173): the driver holds each picture
        // for refreshesPerFrame refreshes (swap interval 2 at 120 Hz), counted from the refresh it was
        // shown on. Timing it here from when Present came back lost a whole refresh whenever the
        // compositor handed it back late: three refreshes a picture, 40 a second. A 60 Hz screen is as
        // before. SSR_SWAP_PACE=0 keeps the old way.
        if (syncToDisplay && refreshesPerFrame > 1 && !(getenv("SSR_SWAP_PACE") && getenv("SSR_SWAP_PACE")[0] == '0'))
        {
            swapPaced = SDL_GL_SetSwapInterval(refreshesPerFrame) == 0;
            fprintf(stderr, "[display] swap interval %d: %s\n", refreshesPerFrame, swapPaced ? "the driver paces the pictures" : SDL_GetError());
        }
#endif
#ifdef __SWITCH__
        // The OpenGL ES swapchain starts uninitialised (often white). Show black at once so
        // opening a ROM does not sit on a white screen until the first pipelined present
        // (GitHub #20).
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        SDL_RenderPresent(renderer);
#endif
        if (opt.dekoProbe)
        {
#if defined(__SWITCH__) && defined(SSR_DEKO3D)
            // (Beside SDL's OpenGL, which has drawn a frame by now.)
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
            SDL_RenderClear(renderer);
            SDL_RenderPresent(renderer);
            DekoProbe::Run(1280, 720);
            DekoProbe::Run(960, 540);
#else
            fprintf(stderr, "[deko] not in this build (Switch builds with deko3d and uam only)\n");
#endif
        }
        for (int i = 0; i < 2; i++)
            tex[i] = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, 256, 192);
        applySmooth();
        SDL_ShowCursor(cfg.fullscreen ? SDL_DISABLE : SDL_ENABLE);

        SDL_AudioSpec want;
        SDL_zero(want);
        want.freq = 48000;
        want.format = AUDIO_S16SYS;
        want.channels = 2;
        want.samples = 1024;
        audio = SDL_OpenAudioDevice(nullptr, 0, &want, nullptr, 0);
        if (audio) SDL_PauseAudioDevice(audio, 0);

        // For bug reports about controllers: what SDL sees, and what may hide a device from it
        // (Steam sets these variables for the games it starts; a container may lack udev).
        SDL_version sdlv;
        SDL_GetVersion(&sdlv);
        fprintf(stderr, "SDL %d.%d.%d, %d joystick device(s)\n", sdlv.major, sdlv.minor, sdlv.patch, SDL_NumJoysticks());
#ifdef __linux__
        if (access("/run/.containerenv", F_OK) == 0 || access("/.dockerenv", F_OK) == 0)
            fprintf(stderr, "running in a container\n");
#endif
        for (const char* var : {"SteamGameId", "SDL_GAMECONTROLLER_IGNORE_DEVICES", "SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT",
                                "SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD", "SDL_JOYSTICK_DISABLE_UDEV", "SDL_GAMECONTROLLERCONFIG"})
            if (const char* v = getenv(var))
                fprintf(stderr, "  %s=%.200s\n", var, v);
        for (int i = 0; i < SDL_NumJoysticks(); i++)
        {
            const char* name = SDL_JoystickNameForIndex(i);
            fprintf(stderr, "  device %d: %s, %04x:%04x, %s\n", i, name ? name : "?", SDL_JoystickGetDeviceVendor(i),
                SDL_JoystickGetDeviceProduct(i), SDL_IsGameController(i) ? "known layout" : "no known layout");
            pads.Open(i);
        }
    }

    // Functions whose activity selects the merged scene.
    auto focusProbe = [&](const char* name) {
        for (unsigned i = 0; i < rc_num_focus_syms; i++)
            if (!strcmp(rc_focus_syms[i].name, name))
                return rc_add_probe(rc_focus_syms[i].section, rc_focus_syms[i].execAddr);
        return -1;
    };
    const int probeStartMenu = focusProbe("Task_StartMenu");
    const int probeStartMenuWait = focusProbe("Task_StartMenu_WaitApp");
    const int probeBattleInput = focusProbe("BattleInput_CheckTouch");
    const int probeSave[] = { focusProbe("sub_0203D264"), focusProbe("sub_0203D288"), focusProbe("sub_0203D2CC"),
        focusProbe("sub_0203D2EC"), focusProbe("sub_0203D304"), focusProbe("TouchSaveApp_HandleSaveConfirmation") };
    const int probeChoice[] = { focusProbe("ov27_0225C434") };
    const int probeMart = focusProbe("ov31_0225D7A0");
    const int probeTouch[] = { focusProbe("TouchscreenHitbox_FindRectAtTouchHeld"), focusProbe("TouchscreenHitbox_FindRectAtTouchNew"),
        focusProbe("TouchscreenHitbox_FindHitboxAtTouchNew"), focusProbe("TouchscreenHitbox_FindHitboxAtTouchHeld"),
        focusProbe("TouchscreenHitbox_TouchHeldIsIn"), focusProbe("TouchscreenHitbox_TouchNewIsIn") };
    const int probeFieldMap = focusProbe("FieldMap_Main");
    const int probeEvolution = focusProbe("EvolutionScene_Task");
    // HeartGold's falling leaves while the Kimono Girls dance for Ho-Oh (see Scene::weatherRepeat).
    const int probeLeaves = focusProbe("Task_LeavesEffect");
    // Writing the save: for the seconds this takes the game sits in its flash write loop
    // and the code of the screen it shows (the save question, the overworld) runs only now
    // and then, so nothing on screen changes but the probes go quiet.
    const int probeSaveWrite[] = { focusProbe("HandleWriteSaveAsync_NormalData"), focusProbe("HandleWriteSaveAsync_PCBoxes") };
    auto probeActive = [&](int probe) {
        unsigned last = rc_probe_last_frame(probe);
        return last && last + 3 >= rc_current_frame();
    };
    auto saveWriting = [&]() {
        for (int probe : probeSaveWrite)
        {
            unsigned last = rc_probe_last_frame(probe);
            if (last && last + 8 >= rc_current_frame()) return true;
        }
        return false;
    };
    // Whether the overworld was running when the save write began: it counts as running
    // until the write ends, so the widescreen picture does not drop out meanwhile.
    bool fieldHeldBySave = false;
    // Door and cave warps pause FieldMap_Main while both screens fade. Keep the overworld
    // layout for that fade so the view does not stick on the X menu (GitHub #5).
    bool fieldHeldByFade = false;
    // The overworld's main function is not entered for stretches of about ten frames while
    // some scripts run (a nurse bowing, for one), so it gets a longer memory than the rest:
    // otherwise the widescreen picture and the menu layout drop out for those frames.
    // A single-screen build of the game shows one screen, the bottom one, and the merged pipeline
    // treats it as the "top" screen, so the widescreen 3D and the battle widening apply to it.
    auto singleView = [&]() { return singleScreenRom && !opt.layoutGiven && singleScreenFlag && *singleScreenFlag == 0; };
    auto topUnitOf = [&]() {
        const int normal = (nds->PowerControl9 & (1 << 15)) ? 0 : 1;
        return singleView() ? 1 - normal : normal;
    };
    auto fieldActive = [&]() {
        if (opt.forceField) return true; // test aid for other games: treat every frame as the overworld
        unsigned last = rc_probe_last_frame(probeFieldMap);
        return (last && last + 16 >= rc_current_frame()) || fieldHeldBySave || fieldHeldByFade;
    };
    // Coming back from the Bag, the Pokegear and so on, the game fades the overworld in with
    // the X menu already drawn, a little before the menu's task runs again. The strip it
    // puts along the bottom of the top screen gives that away; while this counts down, the
    // menu layout is used although the task's probe is still silent.
    int menuReturn = 0;
    unsigned lastMenuishFrame = 0;
    // SoulSilver and HeartGold: the Running Shoes button. The game has it on the touch screen
    // beside its menu (x 182-255, y 89-130), but greys it out while the X menu is open, and the
    // single-screen view shows the touch screen only then. So its picture is kept from the last
    // frame it was seen (shoesPix, shoesOn: running on) and drawn under the X menu, where Y or
    // a touch on it toggles it: the menu is closed (B), the button touched, and the menu opened
    // again (X), one step after another (shoesStep, from shoesStepAt).
    static const int SHOES_X = 182, SHOES_Y = 89, SHOES_W = 74, SHOES_H = 42;
    // (As a bar under the menu's panel: from the panel to the bar, and the bar's outline below it
    // with the button's name under that, in the view's units.)
    static const float SHOES_GAP = 4.5f, SHOES_LABEL = 8;
    std::vector<uint32_t> shoesPix(SHOES_W * SHOES_H);
    bool shoesSeen = false, shoesOn = false;
    int shoesStep = 0;
    uint32_t shoesStepAt = 0;
    float shoesRect[4] = {}; // where it was last drawn, in the view's units (x, y, w, h); w 0: not shown
    // Frames in a row in which the battle's touch screen showed something that is neither
    // of the menus with a layout of their own nor the idle backdrop.
    int battleUnknown = 0;
    // The frame until which the battle strip stays up while its buttons are not recognised:
    // between the commands and the moves the game slides one set out and the other in, and
    // the strip would otherwise vanish for those frames, uncovering the message box.
    uint32_t battleStripUntil = 0;
    // The button chosen in a battle strip (see the input handling before the frame runs).
    int battleSel = 0;
    bool battleFightOnly = false; // the command panel has FIGHT alone (gen4BattleInput)
    // The move panel has HG-Engine's Mega Evolution button beside the moves (gen4BattleInput):
    // battleSel 4 chooses it.
    bool battleMega = false;
    // Per application, the overlay that holds its code when no other application's code is
    // there (-1 otherwise), and per section the frames on which it has run since it started
    // running (see where it is counted).
    std::vector<int> appOwnSection(rc_num_apps, -1);
    std::vector<unsigned> sectionStreak(rc_num_sections, 0);
    // The last frame overlay 8 (the in-battle Bag and party screens) ran without overlay 6 or 7 (the
    // battle's own effects; 7 runs with 8 while a Pokemon is sent out after a switch). Some battle effects (a wild Pokemon breaking out of a ball, an
    // enemy's Vine Whip) call into overlay 8 in passing, and the Bag layout flashed up at 4:3
    // for about ten frames each time.
    unsigned battleSubmenuLast = 0;
    for (unsigned i = 0; i < rc_num_apps; i++)
    {
        if (!strcmp(rc_apps[i].section, "main") || !strcmp(rc_apps[i].section, "field")) continue;
        unsigned sharing = 0;
        for (unsigned j = 0; j < rc_num_apps; j++)
            if (!strcmp(rc_apps[j].section, rc_apps[i].section)) sharing++;
        if (sharing != 1) continue;
        for (u32 sec = 0; sec < rc_num_sections; sec++)
            if (!strcmp(rc_sections[sec].name, rc_apps[i].section)) appOwnSection[i] = (int)sec;
    }
    // Probes per game application, to know which one is running: on its per-frame function
    // and on the functions that start and end it, which run every frame while it loads and
    // fades in and while it fades out. Its layout then stays from the first frame to the
    // last instead of other layouts showing in between.
    std::vector<std::pair<const char*, int>> appProbes;
    std::vector<std::pair<const char*, int>> appMainProbes; // the per-frame functions alone
    for (unsigned i = 0; i < rc_num_apps; i++)
    {
        appProbes.emplace_back(rc_apps[i].name, rc_add_probe(rc_apps[i].section, rc_apps[i].execAddr));
        appMainProbes.push_back(appProbes.back());
        if (rc_apps[i].initAddr)
            appProbes.emplace_back(rc_apps[i].name, rc_add_probe(rc_apps[i].initSection, rc_apps[i].initAddr));
        if (rc_apps[i].exitAddr)
            appProbes.emplace_back(rc_apps[i].name, rc_add_probe(rc_apps[i].exitSection, rc_apps[i].exitAddr));
    }
    // The application's per-frame function alone, without its start and end: what the test
    // options that wait for a battle (--battle-mash, --nav-stop-on-battle) go by.
    auto appRunning = [&](const char* name) {
        for (auto& ap : appMainProbes)
            if (!strcmp(ap.first, name))
            {
                unsigned last = rc_probe_last_frame(ap.second);
                if (last && last + 6 >= rc_current_frame()) return true;
            }
        return false;
    };
    auto appActive = [&](const char* name) {
        for (auto& ap : appProbes)
            if (!strcmp(ap.first, name))
            {
                unsigned last = rc_probe_last_frame(ap.second);
                if (last && last + 6 >= rc_current_frame()) return true;
            }
        // Opened from the start menu, an application is prepared by the field with code of
        // its own overlay for a while before its start function runs: that counts too, when
        // the overlay is that application's alone and has kept running for a while
        // (the start menu calls into some overlays once in passing).
        const unsigned waitLast = rc_probe_last_frame(probeStartMenuWait);
        if (waitLast && waitLast + 3 >= rc_current_frame())
            for (unsigned i = 0; i < rc_num_apps; i++)
                if (!strcmp(rc_apps[i].name, name) && appOwnSection[i] >= 0 && sectionStreak[appOwnSection[i]] >= 8)
                    return true;
        return false;
    };

    auto sectionWithin = [&](const char* name, unsigned frames) {
        for (u32 i = 0; i < rc_num_sections; i++)
            if (!strcmp(rc_sections[i].name, name))
                return rc_section_last_frame[i] && rc_section_last_frame[i] + frames >= rc_current_frame();
        return false;
    };
    auto sectionActive = [&](const char* name) { return sectionWithin(name, 3); };

    // Whether an application driven from the bottom screen is starting, running or ending
    // (worked out each frame before the scene is chosen).
    bool appBottomNow = false;
    bool athlonNow = false;   // a Pokeathlon course or its Pokemon chooser is running
    bool touchLargeNow = false; // one shown with its touch screen large (g_touchLargeFuncs)
    // The command strip's own cursor: d-pad presses seen by the frontend this frame, and the
    // selection they have moved it to (reset whenever the ROM's published selection changes).
    std::string stripNav; int stripSel = 0, stripPubSel = -1, stripPubMenu = 0;
    // Chooses what the single merged view shows this frame.
    // Pokemon Black 2 / White 2 (a game that is not recompiled): the layout follows which of the
    // game's own functions ran in the last few frames (FuncWatch, from the pokebw2
    // decompilation's names). A first set of screens; anything not recognised shows both screens
    // side by side, so nothing is ever hidden.
    struct Bw2Funcs
    {
        int field = -1, fieldMenu = -1, bag = -1, battle = -1;
        int battleCommand = -1, battleMove = -1, party = -1, trainerCard = -1, townMap = -1;
        int options = -1, summary = -1, dexList = -1, dexEntry = -1, box = -1;
        // The Pokedex's opening (Black 2 and White 2); Black and White's has no function of its
        // own, so it is their Pokedex running with neither the list nor an entry up.
        int dexOpen = -1, dexApp = -1;
        int startContinue = -1, confirmDialog = -1, startMain = -1, intro = -1, nameEntry = -1;
        int battleList = -1, battleBag = -1, battleChoice = -1, battleYesNo = -1;
        int battleYesNoPoll = -1;
        int setupSingle = -1, setupDouble = -1, setupTriple = -1, setupRotation = -1;
        std::vector<int> setupOther; // the other kinds of battle (multi, link), where named
        int fieldmap = -1;           // the overworld, every frame
        int save = -1, saveWrite = -1;
        std::vector<int> levelUpWin; // the level-up window in a battle (BtlvCore_Wait*LevelUp*)
        int battleTarget = -1;       // choosing a move's target (double, triple, rotation battles)
        int evolution = -1;          // the evolution scene, which the battle fades out into
        // The bar of Poke Balls (each side's party) that slides in as a trainer battle starts,
        // across the places of the HP boxes: made, its task each frame, removed.
        int ballBarCreate = -1, ballBarTask = -1, ballBarDelete = -1;
        std::vector<int> weatherObj; // the weathers with particles (see Scene::weatherObj)
    } bw2;
    // Black 2's question on every start, whether to launch the C-Gear (see where keys are sent).
    int cgearStep = 0;
    bool cgearAsked = false;  // its YES / NO was up in the last frame
    bool cgearHidden = false; // the question is being answered unseen this frame
    Bw1Layouts bw1; // Pokemon Black and White's own layouts (frontend/bw1.h; nothing for other games)
    Bw2Map bw2map;  // Black 2: more of the map loaded beside the player (frontend/bw2map.h)
    PtFuncs pt;     // Pokemon Platinum's functions (frontend/platinum.h; nothing for other games)
    if (funcWatchOn)
    {
        std::vector<std::string> bw2Names;
        auto bw2Find = [&](const char* name) {
            bw2Names.push_back(name);
            return funcWatch.Find(name);
        };
        bw2.field = bw2Find("FieldmapProc_Update");     // the overworld, every frame
        bw2.fieldMenu = bw2Find("EventFieldMenu_Callback"); // the X menu over the overworld
        bw2.bag = bw2Find("ItemMenuProc_Main");         // the Bag
        bw2.battle = bw2Find("BtlMain_ProcMain");       // any battle
        bw2.battleCommand = bw2Find("BtlvCore_WaitCommandSelect"); // FIGHT / BAG / POKEMON / RUN
        bw2.battleMove = bw2Find("BtlvCore_WaitMoveSelect");       // the four moves
        bw2.party = bw2Find("PokeListProc_Main");       // the party
        bw2.trainerCard = bw2Find("TrainerCard_Main");
        bw2.townMap = bw2Find("TownMap_ProcMain");      // the town map and Fly
        bw2.options = bw2Find("ConfigPanel_Main");      // Options
        bw2.summary = bw2Find("PStatus_ProcMain");      // a Pokemon's summary
        bw2.dexList = bw2Find("ZknListSeq_Main");       // the Pokedex list
        bw2.dexEntry = bw2Find("ZukanDetail_Main");     // a Pokedex entry
        bw2.dexOpen = bw2Find("ZukanOpen_Main");        // the Pokedex's opening
        bw2.dexApp = bw2Find("ZUKAN_Update");           // Black and White's Pokedex, all of it
        bw2.box = bw2Find("Box2Proc_Main");             // the PC's boxes
        bw2.startContinue = bw2Find("StartMenu_Continue"); // CONTINUE chosen on the start menu
        bw2.startMain = bw2Find("StartMenu_Main");      // the start menu (CONTINUE, NEW GAME, ...)
        bw2.intro = bw2Find("IntroProc_Main");          // a new game's introduction (the professor)
        bw2.nameEntry = bw2Find("NameEntry_ProcMain");  // entering a name (the keyboard)
        bw2.confirmDialog = bw2Find("ConfirmDialog_Update"); // a YES / NO question
        bw2.battleList = bw2Find("BPlistMain_Task");    // the party in a battle (POKEMON, or after fainting)
        bw2.battleBag = bw2Find("BBagMain_Task");       // the Bag in a battle
        bw2.battleChoice = bw2Find("BChoiceMain_Task"); // a choice on the touch screen in a battle
        bw2.battleYesNo = bw2Find("BtlvInput_YesNoTask"); // YES / NO in a battle ("Use next Pokemon?")
        // The opening task ends before the player answers. The poll lasts for the question.
        bw2.battleYesNoPoll = bw2Find("BtlvCore_PollYesNo");
        bw2.setupSingle = bw2Find("BtlMain_SetupAloneSingle"); // which kind of battle starts
        bw2.setupDouble = bw2Find("BtlMain_SetupAloneDouble");
        bw2.setupTriple = bw2Find("BtlMain_SetupAloneTriple");
        bw2.setupRotation = bw2Find("BtlMain_SetupAloneRotation");
        for (const char* f : { "BtlMain_SetupAloneMulti", "BtlMain_SetupCommSingle", "BtlMain_SetupCommDouble",
                               "BtlMain_SetupCommTriple", "BtlMain_SetupCommRotation" })
            bw2.setupOther.push_back(bw2Find(f));
        bw2.fieldmap = bw2Find("FieldmapProc_Update");
        bw2.save = bw2Find("EventSave_Callback");       // SAVE from the X menu, until it is done
        // Waits for the save memory: while the game writes its save it does nothing else, for
        // over a second, not even the overworld (see the save layout).
        bw2.saveWrite = bw2Find("CARD_WaitBackupAsync");
        bw2.battleTarget = bw2Find("BtlvCore_WaitTargetSelect");
        bw2.evolution = bw2Find("ShinkaDemo_Main");
        bw2.ballBarCreate = bw2Find("BtlvBGauge_Create");
        bw2.ballBarTask = bw2Find("BtlvBGauge_SlideTask");
        bw2.ballBarDelete = bw2Find("BtlvBGauge_Delete");
        for (const char* f : { "BtlvCore_WaitLevelUpWin", "BtlvCore_WaitLevelUpStats", "BtlvCore_WaitCloseLevelUpWin" })
            bw2.levelUpWin.push_back(bw2Find(f));
        // The weathers with particles, each running in its own overlay (75: snow, 76: rain, 77:
        // sandstorm; pokebw2's include/field/weather_*.h) while it fades in, lasts and fades out.
        for (const char* w : { "Flake", "Blizzard", "Flutter", "Speck", "Rain", "Thunder", "GustyRain", "Sandstorm" })
            for (const char* phase : { "_Main", "_FadeIn", "_FadeOut" })
                bw2.weatherObj.push_back(bw2Find((std::string(w) + phase).c_str()));
        bw1.Init(opt.rom, funcWatch, bw2Names, opt.config); // Pokemon Black and White: their own functions too
        pt.Init(opt.rom, funcWatch, bw2Names);              // Pokemon Platinum: its own functions
        // Screens played only by touch, with no buttons at all: there the stick touch cursor comes
        // on by itself (GitHub #108). Diamond, Pearl and Platinum: cooking Poffins, digging in the
        // Underground, the contests' dressing up, the Ball Capsules' seals and the Trainer Card's
        // signature; Black and White: the Musical's dressing up (Nimbasa City, in the story) and
        // the signature. (HeartGold and SoulSilver's are applications: AutoFocus::touchOnlyApps.)
        g_touchOnlyFuncs.clear();
        g_touchLargeFuncs.clear();
        for (const char* n : { "PoffinBerrySelection_RunPoffinCookingApp", "Mining_GameTask", "VisualCompetition_Main",
                               "CapsuleMenu_Main", "SignatureApp_Main", "MUSICAL_DRESSUP_SYS_Main",
                               "TRCARD_SYS_StateWaitEditProc",
                               // (Black and White sign on the card itself: its whole screen, whose
                               // buttons are on the touch screen too.)
                               "TrainerCard_Main" })
        {
            const int f = funcWatch.Find(n);
            if (f >= 0) g_touchOnlyFuncs.push_back(f);
            // (Watched too: only the functions named to Attach below are seen running.)
            bw2Names.push_back(n);
        }
        // Shown with the touch screen large: Poffin cooking, whose top screen only shows the pot
        // from the side (and the other cooks), and the Musical's dressing up (the curtain and a
        // line of text). The rest keep both screens side by side for now.
        for (const char* n : { "PoffinBerrySelection_RunPoffinCookingApp", "MUSICAL_DRESSUP_SYS_Main" })
        {
            const int f = funcWatch.Find(n);
            if (f >= 0) g_touchLargeFuncs.push_back(f);
        }
        g_contestDressFunc = funcWatch.Find("VisualCompetition_Main");
        g_musicalDressFunc = funcWatch.Find("MUSICAL_DRESSUP_SYS_Main");
        // (Platinum has functions with Black 2's names, StartMenu_Main and CARD_WaitBackupAsync
        // among them: Black 2's layouts must not pick them up.)
        if (pt.on) bw2 = Bw2Funcs();
        bw1.battleButtons = cfg.battleButtons;
        {
            char code[5] = {};
            if (FILE* rf = fopen(opt.rom.c_str(), "rb"))
            {
                if (fseek(rf, 0x0C, SEEK_SET) != 0 || fread(code, 1, 4, rf) != 4) code[0] = 0;
                fclose(rf);
            }
            // These modifications use the original game's heap and encounter layouts. A hack
            // keeping the same game code may have repurposed either, so do not attach them.
            if (!opt.romHack) bw2map.Init(code, funcWatch, bw2Names, *nds, cfg.wide && cfg.wideMap && !AchievementsOn);
            else fprintf(stderr, "[romhacks] base-game map and encounter modifications disabled\n");
        }
        // Only these are watched (all functions for --trace-funcs).
        funcWatch.Attach(*nds, opt.traceFuncsAt.empty() ? bw2Names : std::vector<std::string>());
        fprintf(stderr, "[bw2] field %d, menu %d, bag %d, battle %d\n", bw2.field, bw2.fieldMenu, bw2.bag, bw2.battle);
    }
    Scene lastKnownBw2;
    uint32_t lastKnownBw2Frame = 0;
    // The top screen darkened or whitened (master brightness, or a brightness effect on its 3D
    // layer, as the frame drawing reads it too): the wide arena, drawn apart from the screen,
    // would show at full brightness through any hole cut in it.
    auto topScreenFaded = [&]() {
        const auto& topGpu = topUnitOf() == 0 ? nds->GPU.GPU2D_A : nds->GPU.GPU2D_B;
        const int brightMode = (topGpu.MasterBrightness >> 14) & 3;
        return ((brightMode == 1 || brightMode == 2) && (topGpu.MasterBrightness & 0x1F) != 0)
            || ((topGpu.BlendCnt & 1) && ((topGpu.BlendCnt >> 6) & 3) >= 2 && topGpu.EVY != 0);
    };
    // Black 2 and White 2's battle on a wide view: its top piece (with the holes where the HP
    // boxes were) and the boxes' pieces as the battle placed them last, and when. A choice in the
    // battle and the party or the Bag fading in are laid out without them, and keep them there
    // (Gen5Strip::KeepBoxes) rather than the boxes jumping back to the screen's places and out
    // again. (Black and White keep their own: frontend/bw1.h.)
    Element bw2BoxesTop = {};
    std::vector<Element> bw2Boxes;
    uint32_t bw2BoxesFrame = 0;
    int bw2ChoiceMissing = 0; // frames a battle's choice has not had its bars in their places
    auto weatherParticles = [&]() {
        for (int f : bw2.weatherObj)
            if (funcWatch.Ran(f, 4)) return true;
        return false;
    };
    // A Gen 4 battle (SoulSilver, HeartGold, Platinum) choosing a command or a move: the scene
    // (see where pickScene calls it). The two games' touch screens are drawn alike there.
    auto gen4BattleInput = [&](float viewWidth, const ScreenImage* screens) {
        Scene sc;
        sc.name = "battle";
        sc.items = { FullScreen(0) };
        sc.edgeFill = true;
        const uint32_t* b = screens[1].pixels;
        auto rgb = [&](int x, int y, int& r, int& g, int& bl) {
            uint32_t c = b[y * 256 + x];
            r = (c >> 16) & 0xFF; g = (c >> 8) & 0xFF; bl = c & 0xFF;
        };
        auto blue = [&](int x, int y) { int r, g, bl; rgb(x, y, r, g, bl); return bl > 150 && r < 110 && g > 90 && g < 200 && bl > r + 60; };
        auto red = [&](int x, int y) { int r, g, bl; rgb(x, y, r, g, bl); return r > 180 && g < 120 && bl < 120; };
        auto orange = [&](int x, int y) { int r, g, bl; rgb(x, y, r, g, bl); return r > 180 && g > 110 && g < 200 && bl < 110; };
        // A button's outline: dark grey (65), or mid grey (178, then 138) for the few frames a press
        // flashes the button white and then a pale tint. (Never the touch screen's background:
        // white, or light green in grass.)
        auto edge = [&](int x, int y) {
            int r, g, bl;
            rgb(x, y, r, g, bl);
            return std::max({ r, g, bl }) - std::min({ r, g, bl }) < 16 && r < 200;
        };
        // (Platinum's first battle has FIGHT alone: no Bag, no running, no party yet.)
        // (Platinum: which panel the battle drew last, when known. Its "Use next Pokemon?" is a
        // red bar on top like the first battle's FIGHT, with RUN below it in neither colour.)
        const int ptPanel = pt.on ? pt.BattlePanel(funcWatch) : 0;
        // (Diamond and Pearl: the panel drawn last alone, their colours unchecked against these.)
        const bool dpShown = pt.dp && !AutoFocus::Blank(screens[1].pixels);
        battleFightOnly = pt.dp ? dpShown && ptPanel == 2
                                : pt.on && (ptPanel == 0 || ptPanel == 2) &&
                                  red(128, 60) && !orange(40, 160) && !blue(128, 166) && !blue(40, 166);
        const bool cmd = pt.dp ? (dpShown && ptPanel == 1) || battleFightOnly
                               : (red(128, 60) && orange(40, 160) && blue(128, 166) && ptPanel != 4) || battleFightOnly;
        // HG-Engine (Heartfelt Gold and the other HeartGold and SoulSilver hacks built on it): when
        // the Pokemon can Mega Evolve, the move list's CANCEL bar is shorter (it ends at x 174) and
        // a button with the Mega Evolution symbol takes the rest of its row (x 177-246, y 153-191;
        // touched at x 176-247, y 152-191). It is CANCEL's blue, but its middle, where (216, 166)
        // was read, is the symbol (a sprite, in greys): the move list was not recognised and the
        // whole touch screen was pasted over the battle instead (battle-menu). For a few frames
        // after a press the button flashes white, then pale blue, while the move list stays up.
        // Between the two buttons are their outlines (edge), CANCEL's at x 173-174 and the
        // button's at 177-178, round two pixels of the touch screen's background (x 175-176):
        // those outlines tell this row from a whole CANCEL bar, blue there (or flashing white or
        // pale blue, never grey). (The background itself did not: light green in grass, it is
        // white in a building's battles, the Gyms' among them, the white the button flashes, so
        // the move list went unrecognised there.)
        auto megaFace = [&](int x, int y) {
            int r, g, bl;
            rgb(x, y, r, g, bl);
            return blue(x, y) || (bl > 230 && g > 190 && r > 100);
        };
        const bool megaButton = !pt.on && blue(40, 166) && blue(128, 166) && edge(174, 166) && edge(177, 166) &&
                                megaFace(186, 166) && megaFace(238, 166);
        const bool moves = pt.dp ? dpShown && ptPanel == 3
                                 : !cmd && ptPanel != 4 && blue(40, 166) && blue(128, 166) && (blue(216, 166) || megaButton);
        battleMega = moves && megaButton;
        // The Yes / No panel (battle-yesno, below): red above blue. It is read above the labels,
        // whose letters can be where it was read before ("Switch Pokemon" has one at (128, 64): in
        // the Switch battle style that question went unrecognised, and the whole touch screen was
        // pasted over the battle). A press flashes its button white and then a pale tint for a few
        // frames, in a grey outline, the other unchanged.
        auto lit = [&](int x, int y) { int r, g, bl; rgb(x, y, r, g, bl); return r > 160 && g > 160 && bl > 160; };
        const bool yes = red(128, 50) || red(128, 64), no = blue(128, 124) || blue(128, 136);
        const bool yesNo = !pt.dp && !blue(128, 166) && !orange(40, 160) &&
                           ((yes && no) || (yes && lit(128, 124) && edge(128, 112)) || (no && lit(128, 50) && edge(128, 40)));
        const bool idle = AutoFocus::Blank(screens[1].pixels) || (!blue(128, 166) && !red(128, 60));
        battleUnknown = (cmd || moves || idle || yesNo) ? 0 : battleUnknown + 1;
        // (Another of Platinum's panels, known for what it is: the touch screen shown at once.)
        if (ptPanel == 4 && !cmd && !moves && !AutoFocus::Blank(screens[1].pixels)) battleUnknown = std::max(battleUnknown, 20);
        // Only after the commands (FIGHT): after a move is chosen the battle goes on and
        // its messages must not be covered.
        if (cmd) battleStripUntil = frame + 20;
        else if (moves || idle) battleStripUntil = 0;
        const float L = 128 - viewWidth / 2;
        auto put = [&](int sx, int sy, int sw, int sh, float x, float y, float scale) {
            sc.items.push_back({ 1, sx, sy, sw, sh, x, y, scale, 0, 255, false });
        };
        if (cmd || moves || frame < battleStripUntil)
        {
            // (Neither: the panel without buttons, while the next ones slide in.)
            sc.name = cmd ? "battle-cmd" : moves ? "battle-moves" : "battle-strip";
            // The bottom band of the view (y 144-191, the message box's rows, below the
            // player's HP box which the wide battle moves to the right edge and which ends
            // at y 139) in two halves: the message box ("What will X do?") in the left half,
            // the buttons in the right half, so that the player's Pokemon and the message
            // stay in sight. The box is its left part (the text ends by x 146 with the
            // longest name) closed with a mirrored copy of its left edge; the buttons keep
            // the touch screen's arrangement: FIGHT above BAG, RUN and POKeMON; the four
            // moves two by two.
            const float bandY = 144, bandH = 48, viewL = 128 - viewWidth / 2, viewR = 128 + viewWidth / 2;
            // (Another language's message is longer: "¿Qué debería hacer CHIMCHAR?" ends near x 232, so
            // its box takes up to 60% of the view and the buttons the rest.)
            const bool translated = BaseGameCode(gameCode) != gameCode;
            // A narrow view (4:3, 3:2: under 300 wide) has no room for the message beside the
            // buttons: the buttons take the whole band, the message (the question they answer)
            // left out. Both Pokemon and both HP boxes stay in sight, which the touch screen's
            // panel over the lower left covered there (GitHub #54, #67).
            // BATTLE BUTTONS: SUN AND MOON: the command buttons in Sun and Moon's proportions (1025
            // wide to 375 high) at the band's right end, the message box in the rest of it (on a
            // narrow view too, where there is room for it beside them).
            // (The message keeps at least 150, where the longest "What will ... do?" ends; the buttons
            // are made smaller to fit beside it, and where that leaves them under 80 wide the message
            // goes, as on STRIP's narrow view.)
            const bool sunMoon = cmd && SmButtons::S().on;
            const float smWant = (bandH - 6) * 1025.0f / 375;
            const int smRest = std::max(150, (int)(viewWidth - smWant - 18));
            const bool narrow = sunMoon ? viewWidth - smRest - 18 < 80 : viewWidth < 300;
            const int edgeW = narrow ? 0 : 10, half = (int)(viewWidth / 2) - edgeW;
            const int boxW = narrow ? 0 : sunMoon ? std::min(246, smRest)
                : std::min(246, translated ? std::max(half, std::min(240, (int)(viewWidth * 0.6f) - edgeW)) : half);
            if (!narrow)
            {
                sc.items.push_back({ 0, 0, 144, boxW, 48, viewL, bandY, 1.0f, 0, 255, false });
                Element boxEdge = { 0, 0, 144, edgeW, 48, viewL + boxW, bandY, 1.0f, 0, 255, false };
                boxEdge.flipX = true;
                sc.items.push_back(boxEdge);
            }
            const float panelX = viewL + boxW + edgeW, panelY = bandY, panelR = viewR, panelB = bandY + bandH;
            // (The margins leave room for the outlines, which are drawn outside each button: the
            // chosen one's red outline stays inside the half, clear of the scene above.)
            const float panelW = panelR - panelX, panelH = panelB - panelY, pad = 3, gap = 4;
            // (The band's own colour around the message box.)
            sc.items.push_back(FillRect(panelX, panelY, (int)std::ceil(panelW) + 1, (int)panelH, 0x202020));
            // Each button's outline is drawn around the item listed here for it (in the order
            // of battleSel).
            std::vector<size_t> outlined;
            // The buttons fill the half: FIGHT, BAG and RUN from its left (after the message
            // box) and POKeMON to the right edge of the view, the chosen one's outline on it;
            // the moves the same width.
            const float innerX = panelX + pad, innerW = panelW - pad - 16 / 8.0f;
            const float rowH = (panelH - 2 * pad - gap) / 2, rowY = panelY + pad, row2Y = rowY + rowH + gap;
            // A button cut from the touch screen (sx, sy, sw x sh) drawn dw wide and rowH
            // high: its label (lx0..lx1, everything that is not plain) stays as it is, and
            // the plain columns tileX..tileX+tileW (the button is one colour across there)
            // are repeated on both sides of it to fill the width. A dark rectangle under it
            // carries its outline.
            struct Cut { int sx, sy, sw, sh, lx0, lx1, tileX, tileW; };
            // (Beside the Mega Evolution button a move can have less room than its button: it is
            // drawn narrower to fit, rather than over its neighbours.)
            bool narrowToFit = false;
            // (FIGHT: its label is drawn in the middle of the button's width whatever the width; see below.)
            bool centreLabel = false;
            auto button = [&](const Cut& c, float dx, float dy, float dw, uint8_t drop) {
                const float scl = rowH / c.sh;
                // (Sized exactly, not to whole base pixels, so that the edges of buttons
                // above one another line up.)
                Element backing = FillRect(dx, dy, 1000, (int)std::lround(1000 * rowH / dw), 0x101218);
                backing.scale = dw / 1000;
                outlined.push_back(sc.items.size());
                sc.items.push_back(backing);
                auto piece = [&](int sx, int sw, float x) {
                    put(sx, c.sy, sw, c.sh, x, dy, scl);
                    sc.items.back().drop = drop;
                };
                // (A button narrower than its cut: beside the wider message box of a translated game, as
                // in Spanish Platinum, where FIGHT was drawn at its full width, over the buttons beside
                // it, its unshaded ends showing past its outline. It is drawn as a wide one is, its
                // colours across its width and its label in the middle, without the plain ends, the
                // label narrowed only if it is wider still.)
                const bool tight = dw < c.sw * scl - 0.5f;
                if (!centreLabel && dw <= c.sw * scl + 0.5f && (!tight || narrowToFit))
                {
                    piece(c.sx, c.sw, dx + (dw - c.sw * scl) / 2);
                    if (narrowToFit && dw < c.sw * scl)
                    {
                        sc.items.back().dx = dx;
                        sc.items.back().stretchX = dw / (c.sw * scl);
                    }
                    return;
                }
                // The plain columns are one colour. Widening those pixels themselves stretched any
                // single pixel that was not (a shade at the edge of the column, one pixel of the
                // picture beside it) into a line, and the bit of that line the label did not
                // cover showed as a dark dot on the red FIGHT button, just left of its icon.
                // The same columns in Platinum, SoulSilver and HeartGold. One flat colour fills
                // the button instead; the ends and the label are drawn over it.
                // (Worked out row by row: the buttons are lighter at the top and darker in a
                // band at the bottom, which the ends and the label keep, so one colour for all
                // of it left dark streaks beside them. Rows of the same colour are one fill.)
                auto rowColour = [&](int y) {
                    uint32_t flat = 0;
                    int bestN = 0;
                    for (int x = c.tileX; x < c.tileX + c.tileW; x++)
                    {
                        const uint32_t col = b[y * 256 + x] & 0xFFFFFF;
                        int n = 0;
                        for (int x2 = c.tileX; x2 < c.tileX + c.tileW; x2++)
                            if ((b[y * 256 + x2] & 0xFFFFFF) == col) n++;
                        if (n > bestN) { bestN = n; flat = col; }
                    }
                    return flat;
                };
                // The label as drawn, in whatever language the game is: from the first column after
                // the plain ones that is not plain to the last before the plain columns at the right
                // end, measured on the button itself each time. The cuts were measured on one
                // language's labels; a wider label in another was split, its ends drawn at the ends
                // of the button. The cut's own range is kept as the least, so a label that fits it
                // is drawn as before.
                int lx0 = c.lx0, lx1 = c.lx1;
                {
                    uint32_t flatRow[64];
                    const int rows = std::min(c.sh, 64);
                    for (int y = 0; y < rows; y++) flatRow[y] = rowColour(c.sy + y);
                    auto plain = [&](int x) {
                        for (int y = 0; y < rows; y++)
                            if ((b[(c.sy + y) * 256 + x] & 0xFFFFFF) != flatRow[y]) return false;
                        return true;
                    };
                    const int end = c.sx + c.sw;
                    int a = c.tileX + c.tileW;
                    while (a < end && plain(a)) a++;
                    int r = end - 1;
                    while (r > a && !plain(r)) r--; // (past the right end's rounded edge)
                    int e = r;
                    while (e > a && plain(e)) e--;
                    if (a < end && r > a && e >= a && e < r)
                    {
                        lx0 = std::min(lx0, a);
                        lx1 = std::max(lx1, e + 1);
                    }
                }
                for (int y0 = c.sy; y0 < c.sy + c.sh;)
                {
                    const uint32_t col = rowColour(y0);
                    int y1 = y0 + 1;
                    while (y1 < c.sy + c.sh && rowColour(y1) == col) y1++;
                    const float top = (y0 - c.sy) * scl;
                    const float bottom = y1 < c.sy + c.sh ? (y1 - c.sy) * scl + 0.5f : rowH;
                    Element body = FillRect(dx, dy + top, 1000, (int)std::lround(1000 * (bottom - top) / dw), col);
                    body.scale = dw / 1000;
                    sc.items.push_back(body);
                    y0 = y1;
                }
                if (!centreLabel && !tight)
                {
                    piece(c.sx, lx0 - c.sx, dx);
                    piece(lx1, c.sx + c.sw - lx1, dx + dw - (c.sx + c.sw - lx1) * scl);
                }
                piece(lx0, lx1 - lx0, dx + (dw - (lx1 - lx0) * scl) / 2);
                if (tight && (lx1 - lx0) * scl > dw)
                {
                    sc.items.back().dx = dx;
                    sc.items.back().stretchX = dw / ((lx1 - lx0) * scl);
                }
            };
            if (cmd && SmButtons::S().on)
            {
                // BATTLE BUTTONS: SUN AND MOON (sm_buttons.h): FIGHT across the top, POKeMON, BAG
                // and RUN under it, in the room the buttons and the party take; each over its game
                // button (FIGHT's the whole upper part of the touch screen). Platinum's first battle:
                // FIGHT alone.
                static const int hgTouch[SmButtons::COUNT][4] = { { 30, 40, 196, 90 }, { 182, 151, 68, 34 }, { 6, 152, 66, 34 }, { 94, 158, 68, 34 } };
                static const int ptTouch[SmButtons::COUNT][4] = { { 39, 40, 178, 90 }, { 188, 154, 56, 33 }, { 12, 154, 56, 33 }, { 100, 162, 56, 30 } };
                // (Sun and Moon's proportions: lower, in the band's middle, where the room is narrower.)
                const float bandRoom = 2 * rowH + gap, smWide = std::min(innerW, bandRoom * 1025.0f / 375), smH = smWide * 375 / 1025;
                SmButtons::Draw(sc, innerX + innerW - smWide, rowY + (bandRoom - smH) / 2, smWide, smH, pt.on ? ptTouch : hgTouch, battleFightOnly);
            }
            else if (cmd)
            {
                // FIGHT above BAG and RUN, as wide as the two; the party beside it, above
                // POKeMON. Each button is the coloured inside of the touch screen's button
                // with its label, cut to the same height (the buttons are one colour across,
                // apart from the label).
                static const Cut cuts[4] = { { 30, 60, 196, 34, 80, 147, 33, 4 }, { 6, 152, 66, 34, 30, 51, 9, 4 },
                                             { 182, 151, 68, 34, 192, 241, 185, 4 }, { 94, 158, 68, 34, 118, 139, 97, 4 } };
                // (Platinum's buttons are shaded towards their edges: their flat insides only. The
                // label is all of it but the plain columns at each end, as "BOLSA" and "HUIR" in
                // Spanish Diamond are wider than "BAG" and "RUN" and were split across the button.)
                static const Cut ptCuts[4] = { { 39, 64, 178, 34, 54, 202, 50, 4 }, { 12, 154, 56, 33, 18, 62, 14, 4 },
                                               { 188, 154, 56, 33, 192, 240, 188, 4 }, { 100, 162, 56, 30, 106, 150, 102, 4 } };
                const Cut* cut = pt.on ? ptCuts : cuts;
                const float cellW = (innerW - 2 * gap) / 3;
                // FIGHT's label, the Pokemon's icon and the word, in the middle of the button. The
                // game puts the word in the middle of its tall button and the icon left of it, so
                // the two together are left of the middle and above it: cut to the strip's height
                // the label stood left of centre and against the top edge, which the outline round
                // the chosen button made plain. The cut's rows are centred on the label (wherever
                // the icon reaches: everything on the button that is not its colour of that row)
                // and the label is drawn in the middle of the button's width, over its colours.
                Cut fight = cut[0];
                if (!pt.on)
                {
                    int x0 = 256, x1 = -1, y0 = 192, y1 = -1;
                    for (int y = 48; y < 121; y++)
                    {
                        const uint32_t face = b[y * 256 + 40] & 0xFFFFFF;
                        for (int x = 41; x < 216; x++)
                            if ((b[y * 256 + x] & 0xFFFFFF) != face)
                            {
                                x0 = std::min(x0, x);
                                x1 = std::max(x1, x);
                                y0 = std::min(y0, y);
                                y1 = std::max(y1, y);
                            }
                    }
                    if (x1 >= x0 && x1 - x0 < 140 && y1 - y0 < fight.sh - 2)
                    {
                        fight.lx0 = x0 - 2;
                        fight.lx1 = x1 + 3;
                        fight.sy = std::clamp((y0 + y1 + 1) / 2 - fight.sh / 2, 45, 124 - fight.sh);
                    }
                    centreLabel = true;
                }
                button(fight, innerX, rowY, 2 * cellW + gap, 0);                            // FIGHT
                centreLabel = false;
                if (!battleFightOnly)
                {
                    button(cut[1], innerX, row2Y, cellW, 0);                                    // BAG
                    button(cut[2], innerX + 2 * (cellW + gap), row2Y, innerW - 2 * (cellW + gap), 0); // POKeMON
                    button(cut[3], innerX + cellW + gap, row2Y, cellW, 0);                      // RUN
                }
                // The party: the balls on the touch screen's top row (a ball for each
                // Pokemon, a grey dot for an empty place; sprites, taken without their
                // background), three over three with room between them. Each is cut on its
                // own, 19 pixels apart from x 3 (both games; cutting three at a time put the
                // second three a pixel off and clipped their tops; the outer pixel all round is
                // left out, part of the outline anyway), and drawn without its dark
                // outline (0x383030 in Platinum, 0x414141 in SoulSilver), which showed as a
                // grey ring on the panel: the panel shows through it instead.
                const float partyX = innerX + 2 * (cellW + gap), partyW = innerW - 2 * (cellW + gap);
                const uint8_t drop = LAYER_BG0 | LAYER_BG1 | LAYER_BG2 | LAYER_BG3 | LAYER_BACKDROP;
                const float ball = 17, ballGapX = 4, ballGapY = 4; // (source pixels)
                const float ps = std::min(partyW / (3 * ball + 2 * ballGapX), (rowH - 1) / (2 * ball + ballGapY));
                const float px = partyX + (partyW - (3 * ball + 2 * ballGapX) * ps) / 2;
                const float py = rowY + (rowH - (2 * ball + ballGapY) * ps) / 2;
                for (int i = 0; i < 6; i++)
                {
                    put(4 + 19 * i, 5, (int)ball, (int)ball, px + (i % 3) * (ball + ballGapX) * ps, py + (i / 3) * (ball + ballGapY) * ps, ps);
                    sc.items.back().drop = drop;
                    sc.items.back().keys[0] = 0x383030;
                    sc.items.back().keys[1] = 0x414141;
                }
            }
            else if (moves)
            {
                // The four moves two by two, each its button's rows 9-46 of 54 (name, type
                // and PP, between the frame's rounded corners), widened with the plain
                // columns just inside its sides. There is no room for the CANCEL bar; B
                // cancels.
                // HG-Engine's Mega Evolution button, where the touch screen has it (see
                // megaButton above), is the panel's right end, as tall as both rows, as it is
                // the right end of the touch screen's bottom row: the moves keep the room their
                // buttons need (at 16:9) and the button the rest, from 26 to 40 wide (where that
                // leaves the moves less than their buttons' width, at 16:10, they are narrowed).
                const float natural = 126 * rowH / 38;
                const float megaW = battleMega ? std::clamp(innerW - 2 * natural - 3 * gap, 26.0f, 40.0f) : 0;
                const float movesW = battleMega ? innerW - megaW - gap : innerW;
                const float cellW = (movesW - gap) / 2;
                static const int slotX[4] = { 1, 129, 1, 129 }, slotY[4] = { 25, 25, 89, 89 };
                narrowToFit = battleMega;
                for (int i = 0; i < 4; i++)
                {
                    // (Platinum's: the button inside its outline, its pale middle kept, the dark
                    // band just inside its sides repeated.)
                    const Cut c = pt.on ? Cut{ slotX[i] + 2, slotY[i] + 10, 122, 40, slotX[i] + 14, slotX[i] + 112, slotX[i] + 5, 4 }
                                        : Cut{ slotX[i], slotY[i] + 9, 126, 38, slotX[i] + 15, slotX[i] + 109, slotX[i] + 12, 3 };
                    button(c, innerX + (i & 1) * (cellW + gap), (i >> 1) ? row2Y : rowY, (i & 1) ? movesW - cellW - gap : cellW, LAYER_BG2);
                }
                narrowToFit = false;
                if (battleMega)
                {
                    // The Mega Evolution button (battleSel 4): its colours top to bottom over the
                    // height of the cell (a plain column of its inside, x 185, y 157-191: blue,
                    // darker towards the bottom, as the moves are; white, then pale blue, for a
                    // moment after it is pressed), with its symbol in the middle. The symbol is a
                    // sprite (x 204-221, y 164-181, its outline included), taken without the button
                    // under it; pressing the button changes it to the coloured one that says the
                    // Pokemon will Mega Evolve.
                    const float mx = innerX + movesW + gap, mw = innerX + innerW - mx, my = rowY, mh = 2 * rowH + gap;
                    Element backing = FillRect(mx, my, 1000, (int)std::lround(1000 * mh / mw), 0x101218);
                    backing.scale = mw / 1000;
                    outlined.push_back(sc.items.size());
                    sc.items.push_back(backing);
                    const int top = 157, bottom = 192, colX = 185;
                    const float k = mh / (bottom - top);
                    for (int y0 = top; y0 < bottom;)
                    {
                        const uint32_t col = b[y0 * 256 + colX] & 0xFFFFFF;
                        int y1 = y0 + 1;
                        while (y1 < bottom && (b[y1 * 256 + colX] & 0xFFFFFF) == col) y1++;
                        const float t = (y0 - top) * k, end = y1 < bottom ? (y1 - top) * k + 0.5f : mh;
                        Element body = FillRect(mx, my + t, 1000, (int)std::lround(1000 * (end - t) / mw), col);
                        body.scale = mw / 1000;
                        sc.items.push_back(body);
                        y0 = y1;
                    }
                    // (Touched anywhere in the cell: the button's inside, x 181-242, y 157-191,
                    // laid over it and not drawn, so a click beside the symbol presses it too.)
                    Element touch = { 1, 181, 157, 62, 35, mx, my, mh / 35, 0, 0, false };
                    touch.stretchX = mw / 62 / touch.scale;
                    sc.items.push_back(touch);
                    const float s = std::min({ (mw - 6) / 22, (mh - 6) / 22, 1.5f });
                    put(202, 162, 22, 22, mx + (mw - 22 * s) / 2, my + (mh - 22 * s) / 2, s);
                    sc.items.back().drop = LAYER_BG0 | LAYER_BG1 | LAYER_BG2 | LAYER_BG3 | LAYER_BACKDROP;
                }
            }
            // The chosen button is outlined in white and the others are shaded, so that the
            // choice shows at a glance on any of the buttons (a red outline was lost around the
            // red FIGHT button, and a thin one was hard to see on a TV). (The game's own cursor
            // is not used by the panel; the keys that would bring up its red corners do not
            // reach the game.)
            std::vector<Element> shades;
            for (size_t k = 0; k < outlined.size(); k++)
            {
                const bool chosen = (int)k == battleSel;
                Element& el = sc.items[outlined[k]];
                el.border = true;
                el.borderColor = chosen ? 0xFFFFFF : 0x101218;
                // (Outlines are drawn outside the buttons: 2 base pixels fits in the gap of 4
                // between buttons and the panel's margins.)
                el.borderWidth = chosen ? 16 : 6;
                if (!chosen)
                {
                    // (A translucent black over the whole button, its backing's size: the
                    // pieces themselves overlap, and made translucent they would show stripes.)
                    Element shade = el;
                    shade.border = false;
                    shade.keys[0] = 0x000000;
                    shade.alpha = 120;
                    shades.push_back(shade);
                }
            }
            sc.items.insert(sc.items.end(), shades.begin(), shades.end());
        }
        else if (yesNo)
        {
            // The Yes / No panel ("Would you like to give a nickname?" after a catch, "Make it
            // forget another move?", and in the Switch battle style "Will you switch your
            // Pokemon?" before the other trainer's next comes out): only the two buttons, so the
            // Pokemon and the message stay in sight (the whole touch screen pasted at the lower
            // left covered them).
            sc.name = "battle-yesno";
            const float viewR = 128 + viewWidth / 2;
            const float scale = viewWidth < 300 ? 0.4f : 0.5f, gap = 4;
            // HeartGold and SoulSilver draw each button within x 8-247 (y 40-95 and 112-167),
            // its outline rounded at the corners, and the game's cursor (red corners) inside
            // that box too. Each is cut along it, the touch screen's background where the
            // outline rounds off not drawn (cut wider, with a dark frame drawn round them, each
            // had a band of the background round it: white in a building, light green in grass).
            const bool fitted = edge(8, 64) && edge(247, 64) && edge(128, 40) && edge(128, 167) &&
                                !edge(4, 64) && !edge(128, 37);
            if (fitted)
            {
                // Laid out as the commands are (battle-cmd, and as Black and White lay out their
                // own questions): in the band of the view below the battle (y 144-191, the message
                // box's rows), so that nothing of the battle is covered (above the message box
                // they covered the player's HP box). The two buttons are one above the other at
                // the band's right end, made smaller as they are (the game's cursor and a press's
                // flash with them), and the message box has the rest: its left part, closed with
                // a mirrored copy of its left edge. The box goes to x 206 at most: in these
                // questions the game draws two small boxes in the buttons' colours beyond that
                // (x 210-226), and its lines end before them.
                const float bandY = 144, bandH = 48, viewL = 128 - viewWidth / 2;
                const float s = 20.5f / 56, bw = 240 * s, bh = 56 * s, rowGap = 2, pad = 3;
                const int edgeW = 10;
                const float room = viewWidth - (bw + 2 * pad) - edgeW;
                // (The text's last column, its dark letters in the box's two lines. A line longer
                // than the room beside the buttons, on a narrow view, has the box drawn smaller to
                // fit rather than cut.)
                const uint32_t* t = screens[0].pixels;
                int textR = 0;
                for (int y = 150; y < 187; y++)
                    for (int x = 206; x > textR; x--)
                    {
                        const uint32_t c = t[y * 256 + x];
                        if (std::max({ (c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF }) < 140)
                        {
                            textR = x;
                            break;
                        }
                    }
                const float need = (float)std::max(textR + 6, 120);
                const float boxScale = need > room ? room / need : 1.0f;
                const int boxW = (int)std::min(206.0f, need > room ? need : room);
                const float boxY = bandY + bandH * (1 - boxScale) / 2;
                // (The band's own colour round the box and the buttons, as round the commands.)
                sc.items.push_back(FillRect(viewL, bandY, (int)std::ceil(viewWidth) + 1, (int)bandH, 0x202020));
                sc.items.push_back({ 0, 0, 144, boxW, 48, viewL, boxY, boxScale, 0, 255, false });
                // (On a wide view the box would end short of the buttons: a plain column of it,
                // after the text and before those small boxes, is drawn wider to reach them.)
                float boxR = viewL + boxW * boxScale;
                if (boxScale == 1.0f && room > boxW + 0.5f && textR < 200)
                {
                    Element fill = { 0, 202, 144, 2, 48, boxR, boxY, 1.0f, 0, 255, false };
                    fill.stretchX = (room - boxW) / 2;
                    sc.items.push_back(fill);
                    boxR = viewL + room;
                }
                Element boxEdge = { 0, 0, 144, edgeW, 48, boxR, boxY, boxScale, 0, 255, false };
                boxEdge.flipX = true;
                sc.items.push_back(boxEdge);
                const float x = viewR - pad - bw, y1 = bandY + (bandH - 2 * bh - rowGap) / 2;
                put(8, 40, 240, 56, x, y1, s);
                put(8, 112, 240, 56, x, y1 + bh + rowGap, s);
                for (size_t k = sc.items.size() - 2; k < sc.items.size(); k++)
                {
                    // (The background as left of the buttons. Only within 2 pixels of the cut:
                    // the outline's light inner line, 2 pixels in, is the same white.)
                    sc.items[k].keys[0] = b[64 * 256 + 4] & 0xFFFFFF;
                    sc.items[k].keyTolerance = 24;
                    sc.items[k].keyRing = 2;
                }
            }
            else
            {
                const float w = 244 * scale, h = 60 * scale, x = viewR - w - 4, y1 = 144 - 2 * h - gap - 4;
                put(6, 35, 244, 60, x, y1, scale);
                put(6, 107, 244, 60, x, y1 + h + gap, scale);
                for (size_t k = sc.items.size() - 2; k < sc.items.size(); k++) sc.items[k].border = true;
            }
        }
        else if (viewWidth < 300 || battleUnknown >= 20)
        {
            sc.name = "battle-menu";
            float scale = std::min((126 - L) / 256, 98.0f / 192);
            sc.items.push_back({ 1, 0, 0, 256, 192, L + 1, 144 - 192 * scale, scale, 0, 255, false });
            sc.items.back().border = !AutoFocus::Blank(screens[1].pixels);
        }
        return sc;
    };
    auto pickSceneBw2 = [&](float viewWidth, const ScreenImage* screens) {
        g_ptDexBtns = false;
        Scene sc;
        sc.smartEdges = true;
        auto only = [&](const char* name, int screen) {
            sc.name = name;
            sc.items = { FullScreen(screen) };
        };
        const bool wideView = viewWidth >= 300;
        // The world is widened on any view wider than the DS's own (3:2 screens showed it 4:3
        // with black bars beside it); wideView still decides where menus and buttons go, which
        // needs the room.
        const bool worldWide = viewWidth > 256.5f;
        // A panel of touch-screen controls in the lower right corner of the view, below the
        // player's HP box (whose numbers end at y 132), over the empty right part of the
        // message box, keeping the game's own arrangement so that the D-pad moves the
        // highlight where it looks like it should.
        auto cornerPanel = [&](Element crop, float scale) {
            const float pad = 2;
            const float w = crop.sw * scale, h = crop.sh * scale;
            const float x = (wideView ? 128 + viewWidth / 2 : 256.0f) - w - pad - 2;
            const float y = 192 - h - pad - 1;
            sc.items.push_back(FillRect(x - pad, y - pad, (int)(w + 2 * pad), (int)(h + 2 * pad), 0x14141C));
            sc.items.back().border = true;
            crop.dx = x;
            crop.dy = y;
            crop.scale = scale;
            sc.items.push_back(crop);
        };
        // The edges of the view the bottom screen fills when it stands against the right edge.
        const float viewLeft = 128 - viewWidth / 2, viewRight = 128 + viewWidth / 2;
        // Platinum's screens other than battles and the overworld (frontend/platinum.h). False
        // for a screen it has no layout for.
        auto ptApp = [&]() {
            auto ran = [&](int f) { return funcWatch.Ran(f, 2); };
            // One screen at full height, the bars beside it in colours from its edges.
            auto alone = [&](const char* name, int screen) {
                only(name, screen);
                sc.softBars = true;
            };
            if (ran(pt.party))
            {
                // The top screen; the touch screen only has Poke Balls. (Its edges are bands of
                // blue that would turn to streaks: one blue beside it instead.)
                only("party", 0);
                sc.bgScreen = 0;
                sc.bgX = 1;
                sc.bgY = 140;
                // (That blue is the band beside each Pokemon in the left column, but the chosen one's orange frame covers
                // its band: the first band that isn't orange, #245.)
                if (screens)
                    for (const int y : { 140, 92, 28 })
                    {
                        const uint32_t c = screens[0].pixels[y * 256 + 1];
                        if ((int)((c >> 16) & 0xFF) <= (int)(c & 0xFF) + 40) { sc.bgY = y; break; }
                    }
            }
            else if (ran(pt.bag)) alone("bag", 0);       // the touch screen: the pockets, which LEFT and RIGHT reach
            else if (ran(pt.summary)) alone("summary", 0);
            else if (ran(pt.options)) alone("options", 0);
            else if (ran(pt.journal)) alone("journal", 0);
            else if (ran(pt.moveReminder)) alone("move-reminder", 0);
            else if (ran(pt.townMap)) alone("map", 0);   // the touch screen: a zoom button
            else if (ran(pt.dex))
            {
                // The list beside its three buttons (SEARCH, SWITCH, CHECK), not the Poke Ball:
                // a click on the ball was turning it and scrolling the list. Y, X and A still
                // press those buttons. A page (no list buttons) keeps both screens.
                g_ptDexBtns = wideView && screens && PtFuncs::DexListButtons(screens[1].pixels);
                if (g_ptDexBtns)
                {
                    // List beside SEARCH / SWITCH / CHECK. B QUIT sits on the touch screen's
                    // top right (over the ball we dropped); a 140-wide crop clips it to "B Q",
                    // so it is cut out and placed in the empty header above SEARCH. The list
                    // is cropped to its scrollbar, its header grey continues across the button
                    // bar, and the buttons overlap by one pixel, so the join is not a hairline.
                    const int quitX = 114, quitW = 52, quitH = 16, btnW = 140, listW = 253;
                    Element list = Crop(0, 0, 0, listW, 192);
                    Element body = Crop(1, 0, quitH, btnW, 192 - quitH);
                    Element quit = Crop(1, quitX, 0, quitW, quitH);
                    Element bar = Crop(0, listW - 2, 0, 2, quitH);
                    const float k = std::min(1.0f, viewWidth / (float)(listW + btnW));
                    const float L = 128 - (listW + btnW) * k / 2;
                    const float dy = 96 - 192 * k / 2;
                    list.scale = body.scale = quit.scale = bar.scale = k;
                    list.dx = L;
                    body.dx = L + listW * k - k;
                    bar.dx = body.dx;
                    quit.dx = body.dx + 10 * k;
                    list.dy = bar.dy = quit.dy = dy;
                    body.dy = dy + quitH * k;
                    bar.stretchX = (btnW + 1) / 2.0f;
                    list.crisp = body.crisp = quit.crisp = bar.crisp = true;
                    sc.name = "pokedex";
                    sc.items = { list, bar, body, quit };
                }
                else
                    sc = Stack("pokedex", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
            }
            else if (ran(pt.trainerCard))
                // The card and its badges.
                sc = Stack("trainer-card", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
            else if (ran(pt.box))
                sc = Stack("pc-box", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
            else if (ran(pt.naming))
                // The question (the top screen's message box) above the name and the keyboard.
                sc = Stack("naming", { Crop(0, 0, 144, 256, 48), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
            else if (ran(pt.evolution) || ran(pt.eggHatch)) alone("evolution", 0);
            else if (ran(pt.intro))
            {
                // A new game's introduction: Professor Rowan, his words and the pages on the
                // controls are all on the top screen; the touch screen only has a pattern, except
                // for his two questions answered by a touch (PtFuncs::IntroTouch). For those, the
                // YES / NO buttons or the Poke Ball are cut out of the touch screen and stand at
                // the right edge of the view, above the message box (y 144 on), touchable.
                alone("intro", 0);
                const int touch = screens ? PtFuncs::IntroTouch(screens[1].pixels) : 0;
                if (touch)
                {
                    Element crop = touch == PtFuncs::INTRO_YESNO ? Crop(1, 94, 64, 54, 74) : Crop(1, 56, 24, 146, 148);
                    const float scale = touch == PtFuncs::INTRO_YESNO ? 1.0f : 0.6f;
                    const float pad = 2, w = crop.sw * scale, h = crop.sh * scale;
                    const float x = (wideView ? viewRight : 256.0f) - w - pad - 2, y = 72 - h / 2;
                    sc.items.push_back(FillRect(x - pad, y - pad, (int)(w + 2 * pad), (int)(h + 2 * pad), 0x14141C));
                    sc.items.back().border = true;
                    crop.dx = x;
                    crop.dy = y;
                    crop.scale = scale;
                    sc.items.push_back(crop);
                    sc.name = "intro-touch";
                }
            }
            else if (ran(pt.starter))
            {
                // The briefcase on the grass, in 3D: widened like the world.
                only("starter", 0);
                sc.wide = worldWide;
            }
            else return false;
            return true;
        };
        if (cgearHidden)
        {
            // CONTINUE, while the C-Gear's question is answered unseen (see where keys are
            // sent to the game): black, as the fade out of the start menu ends.
            sc.name = "continue";
            sc.items = { FillRect(viewLeft - 1, 0, (int)viewWidth + 3, 192, 0x000000) };
            return sc;
        }
        if (focus.manualFlip)
            // The player asked for the other screen (right stick click, F1): an escape hatch
            // for whatever a layout leaves out.
            only("manual", focus.wantBottom ? 0 : 1);
        else if ((pt.on && funcWatch.Ran(pt.naming, 2)) || funcWatch.Ran(bw2.nameEntry, 2))
            // The keyboard, below the question it answers. Ahead of the battles: naming a
            // Pokemon just caught opens the keyboard while the battle still runs underneath,
            // and the battle's layout then hid the keyboard, leaving nothing to answer with
            // (GitHub #63).
            sc = Stack("naming", { Crop(0, 0, 144, 256, 48), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
        else if (pt.on && funcWatch.Ran(pt.battle, 2))
        {
            // Platinum: a battle. Its Bag and party are touch-screen pages; its commands and
            // moves are SoulSilver's, drawn alike (gen4BattleInput); otherwise the top screen,
            // its background continued to the view's edges (battlewide.h).
            const bool bottomBlank = !screens || AutoFocus::Blank(screens[1].pixels);
            if (funcWatch.Ran(pt.battleBag, 2) || funcWatch.Ran(pt.battleParty, 2))
                only("battle-submenu", 1);
            else if (screens && (funcWatch.Ran(pt.battleInput, 2) || (frame < battleStripUntil && !bottomBlank)))
                sc = gen4BattleInput(viewWidth, screens);
            else
            {
                only("battle", 0);
                sc.edgeFill = true;
            }
        }
        else if (pt.on && funcWatch.Ran(pt.saving, 8) && lastKnownBw2Frame)
            // Platinum writing its save: for a few seconds nothing else runs, not even the
            // overworld; the layout that was up stays.
            return lastKnownBw2;
        else if (pt.on && ptApp())
            ; // Platinum's other screens (ptApp, above)
        else if (pt.on && funcWatch.Ran(pt.field, 16) && !(nds->PowerControl9 & (1 << 15)))
        {
            // The Underground: the game swaps the screens there, the world on the touch screen
            // (tapped to send out the radar's ping, and its own messages and menus drawn over it)
            // and the radar on the top one: its map (x 55-200, y 4-141) over a grid. The world
            // widened across the view as the overworld is (the compositor goes by the first
            // piece's screen), and the radar's map over its top left corner.
            const float left = 128 - viewWidth / 2, gap = 4;
            sc.name = "underground";
            sc.items = { FullScreen(1) };
            sc.wide = worldWide;
            // (Its wireless signal icon in the top right corner, x 232-255, y 0-19, is left out of
            // the world's piece and drawn as a piece of its own: continued to the view's edge, as
            // the world piece's edges are, it would be drawn out as a line.)
            {
                Element& world = sc.items[0];
                world.holeCount = 1;
                const int icon[4] = { 232, 0, 256, 20 };
                std::copy(icon, icon + 4, world.holes[0]);
                Element ic = Crop(1, 232, 0, 24, 20);
                ic.dx = 232;
                ic.dy = 0;
                ic.drop = LAYER_3D | LAYER_BACKDROP;
                ic.crisp = true;
                sc.items.push_back(ic);
            }
            Element map = Crop(0, 55, 4, 146, 138);
            map.scale = 0.5f;
            map.dx = std::max(left + gap, -146 * map.scale / 2);
            map.dy = gap;
            sc.items.push_back(map);
            // (Without the widescreen picture, the bars beside the world in its earth colour.)
            sc.bgColor = 0xAE695D;
        }
        else if (pt.on && funcWatch.Ran(pt.field, 16))
        {
            // The overworld, the X menu and anything else over it on the top screen, the
            // world widened; the Poketch on the touch screen is left out (the right stick
            // click shows it).
            only("top", 0);
            sc.wide = worldWide;
            sc.weatherObj = pt.Weather(funcWatch, 4); // rain, snow, ...: repeated to the view's edges
            static const bool noWeatherFix = getenv("SSR_TEST_NO_WEATHER_FIX") != nullptr; // (tests: the before picture)
            sc.weatherBg = !noWeatherFix && pt.AnyRan(funcWatch, pt.dustBg, 4) ? LAYER_BG2 : 0;
            // (A weather's shade over the whole screen leaves the first and last columns unshaded: they take their
            // neighbours' colours, so no dark line runs down the edges of the 4:3 picture.)
            if (!noWeatherFix && screens && screens[0].pixels && pt.AnyRan(funcWatch, pt.shadeBg, 4))
            {
                uint32_t* px = const_cast<uint32_t*>(screens[0].pixels);
                for (int y = 0; y < 192; y++) { px[y * 256] = px[y * 256 + 1]; px[y * 256 + 255] = px[y * 256 + 254]; }
            }
            if (getenv("SSR_LAYER_HIST") && frame % 60 == 0 && screens && screens[0].flags)
            {
                int n[16] = {}, edge[16] = {};
                for (int i = 0; i < 256 * 192; i++) { const int c = LayerClass(screens[0].flags[i]) & 15; n[c]++; if ((i & 255) < 8 || (i & 255) > 247) edge[c]++; }
                fprintf(stderr, "[layers] frame %u weather %d:", (unsigned)frame, (int)sc.weatherObj);
                for (int i = 1; i < 16; i++) if (n[i]) fprintf(stderr, " bg%d=%d (edges %d)", i, n[i], edge[i]);
                fprintf(stderr, "\n");
            }
            if (wideView && funcWatch.Ran(pt.startMenu, 2))
            {
                // The X menu (its box x 154-253, y 0-181 of the top screen) stands against the
                // view's right edge, as the game has it against the screen's, with the world
                // where it was.
                sc.name = "start-menu";
                Element& top = sc.items[0];
                top.holeCount = 1;
                const int box[4] = { 152, 0, 256, 184 };
                std::copy(box, box + 4, top.holes[0]);
                Element m = Crop(0, box[0], box[1], box[2] - box[0], box[3] - box[1]);
                m.dx = viewRight - (box[2] - box[0]);
                m.dy = box[1];
                m.drop = LAYER_3D | LAYER_BACKDROP;
                m.crisp = true;
                m.wideOnly = true;
                sc.items.push_back(m);
            }
        }
        else if (funcWatch.Ran(bw2.battle, 2) && (funcWatch.Ran(bw2.battleList, 2) || funcWatch.Ran(bw2.battleBag, 2)))
        {
            // The party (after POKEMON, or to send out the next one after fainting) or the Bag:
            // a whole touch-screen page, shown as it is. As it fades in and out the touch screen
            // is one colour (black) for a few frames: the battle stays on screen for those, its HP
            // boxes where it had them, rather than the whole view going black.
            only("battle-list", 1);
            if (!bw1.on && screens && Gen5Strip::OneColour(screens[1]))
            {
                sc.items = { FullScreen(0) };
                sc.wide = worldWide;
                if (funcWatch.CurrentFrame() - bw2BoxesFrame < 600 && !topScreenFaded())
                    Gen5Strip::KeepBoxes(sc, bw2BoxesTop, bw2Boxes, 1);
            }
        }
        else if (funcWatch.Ran(bw2.battle, 2) && (funcWatch.Ran(bw2.battleChoice, 4) ||
            funcWatch.Ran(bw2.battleYesNo, 4) || funcWatch.Ran(bw2.battleYesNoPoll, 1)))
        {
            // A question in the battle ("Will you switch your Pokemon?"), its two answers on the
            // touch screen: the arena as wide as the battle's, its HP boxes where the battle had
            // them a moment ago, and with BATTLE BUTTONS at STRIP the answers on the message box's
            // band in their own shapes, as the moves are (Gen5Strip::ChoiceBars), once they are in
            // their places. A choice drawn some other way (its bars not in their places for half
            // a second) keeps the rectangular pieces cut here. (Black and White: frontend/bw1.h.)
            sc = BattleChoiceScene(viewWidth);
            sc.wide = worldWide;
            if (!bw1.on && screens)
            {
                if (funcWatch.CurrentFrame() - bw2BoxesFrame < 600 && !topScreenFaded())
                    Gen5Strip::KeepBoxes(sc, bw2BoxesTop, bw2Boxes, 1);
                if (cfg.battleButtons == 1 || cfg.battleButtons == 4)
                {
                    const Scene cut = sc;
                    if (Gen5Strip::ChoiceBars(sc, (wideView ? 128 + viewWidth / 2 : 256.0f) - 2, screens, 147, 42))
                        bw2ChoiceMissing = 0;
                    else if (++bw2ChoiceMissing > 30)
                        sc = cut;
                }
            }
        }
        else if (funcWatch.Ran(bw2.battle, 2))
        {
            // The battle is drawn in 3D on the top screen, so the widescreen renderer shows
            // more of the arena; the messages are 2D and stay where they are.
            only("battle", 0);
            sc.wide = worldWide;
            // A single battle on a wide view: the HP boxes keep the game's own places but against
            // the view's edges, as the game has them against the screen's: the enemy's in the
            // upper left, the player's in the lower right, above the touch-screen panel. Where
            // they were, the wide arena shows. A double, triple or rotation battle keeps the
            // game's own places.
            int kind = 0; // 1 single, 2 another kind, 0 not seen (a snapshot loaded mid-battle)
            uint32_t seen = 0;
            const int setups[4] = { bw2.setupSingle, bw2.setupDouble, bw2.setupTriple, bw2.setupRotation };
            for (int k = 0; k < 4; k++)
                if (funcWatch.LastFrame(setups[k]) > seen)
                {
                    seen = funcWatch.LastFrame(setups[k]);
                    kind = k == 0 ? 1 : 2;
                }
            for (int f : bw2.setupOther)
                if (funcWatch.LastFrame(f) > seen) { seen = funcWatch.LastFrame(f); kind = 2; }
            // A setup from before the overworld last ran was an earlier battle's: this one started
            // some other way (Black and White's multi battles, with a partner, have no named setup)
            // and is told by its boxes below, not taken for the last battle's kind (GitHub #112).
            if (kind && funcWatch.LastFrame(bw2.fieldmap) > seen) kind = 0;
            if (!kind && screens && screens[0].flags)
            {
                // Not seen: a single battle has one box at each of these places.
                auto height = [&](int x0, int y0, int x1, int y1) {
                    int top = 999, bottom = -1;
                    for (int y = y0; y < y1; y++)
                        for (int x = x0; x < x1; x++)
                        {
                            const uint8_t cl = LayerClass(screens[0].flags[y * 256 + x]);
                            if (cl != LAYER_3D && cl != LAYER_BACKDROP) { top = std::min(top, y); bottom = std::max(bottom, y); }
                        }
                    return bottom - top + 1;
                };
                const int enemyH = height(0, 0, 128, 100), mineH = height(128, 60, 256, 142);
                kind = enemyH > 0 && enemyH <= 32 && mineH > 0 && mineH <= 34 ? 1 : 2;
            }
            // (The compositor leaves the boxes where they are in any frame without the wide arena.)
            // The player's box is lifted this much, to clear the corner panel's frame (and, with
            // the buttons on the message box, STRIP, to make room for the row of the party's balls
            // under it, above the FIGHT! plate).
            const int BattleBoxLift = !bw1.on && (cfg.battleButtons == 1 || cfg.battleButtons == 4) ? 8 : 4;
            // How much of a part of the top screen is 2D, in tenths: where the HP boxes are, some
            // of it; none when the boxes are not shown (the screen going black into an evolution,
            // where the wide arena can still show the last picture through the holes); nearly all
            // under a layer over the whole screen. The boxes move while either side has some (a
            // side whose Pokemon have all fainted has none) and neither is covered.
            auto tenths2D = [&](int x0, int y0, int x1, int y1) {
                if (!screens || !screens[0].flags) return 5;
                int n = 0;
                for (int y = y0; y < y1; y++)
                    for (int x = x0; x < x1; x++)
                    {
                        const uint8_t cl = LayerClass(screens[0].flags[y * 256 + x]);
                        n += cl != LAYER_3D && cl != LAYER_BACKDROP;
                    }
                return n * 10 / ((x1 - x0) * (y1 - y0));
            };
            const int foes2D = tenths2D(0, 4, 124, 70), mine2D = tenths2D(136, 78, 256, 147);
            // (And not with the screen as it is shown black there: the battle fading out into an
            // evolution, with the boxes still in place underneath.)
            auto lit = [&](int x0, int y0, int x1, int y1) {
                if (!screens || !screens[0].pixels) return true;
                int n = 0;
                for (int y = y0; y < y1; y++)
                    for (int x = x0; x < x1; x++)
                    {
                        const uint32_t c = screens[0].pixels[y * 256 + x];
                        n += ((c >> 16) & 0xFF) + ((c >> 8) & 0xFF) + (c & 0xFF) > 48;
                    }
                return n * 20 > (x1 - x0) * (y1 - y0);
            };
            const bool boxesShown = (foes2D >= 1 || mine2D >= 1) && foes2D < 9 && mine2D < 9
                && (lit(0, 4, 124, 70) || lit(136, 78, 256, 147)) && !funcWatch.Ran(bw2.evolution, 2)
                // (Nor while the bars of Poke Balls are up as a trainer battle starts: they cross
                // the boxes' places, and moving those cut the bars into pieces. The battle keeps
                // the screen's own places then, before the boxes come in.)
                && !(funcWatch.Ran(bw2.ballBarTask, 3) || funcWatch.LastFrame(bw2.ballBarCreate) > funcWatch.LastFrame(bw2.ballBarDelete));
            // ... or the top screen darkened or whitened (master brightness): the holes would show
            // the wide arena at full brightness through it.
            const bool fading = topScreenFaded();
            if (wideView && (kind == 1 || kind == 2) && !fading && boxesShown)
            {
                // A single battle: the enemy's box covers x 4-109, y 30-51 of the top screen, the
                // player's x 142-255, y 110-138 (with room for them to shake when hit). A double,
                // triple or rotation battle: the foes' two or three boxes x 4-120, y 8-66, the
                // player's x 140-255, y 82-145 (measured in Black 2 and White 2).
                Element& top = sc.items[0];
                top.holeCount = 2;
                // While the level-up window is open (above the player's box, x 150-255, y 34-132,
                // its last rows over the box) the window moves with the box: the piece starts at
                // its top, or the box would cut through the list of stats.
                bool levelUp = false;
                for (int f : bw2.levelUpWin) levelUp |= funcWatch.Ran(f, 3);
                const bool one = kind == 1;
                const int enemy[4] = { 0, one ? 26 : 4, one ? 116 : 124, one ? 56 : 70 },
                          mine[4] = { one ? 138 : 136, levelUp ? 20 : one ? 106 : 78, 256, one ? 142 : 147 };
                std::copy(enemy, enemy + 4, top.holes[0]);
                std::copy(mine, mine + 4, top.holes[1]);
                // A side whose boxes are gone keeps its place: while a Poke Ball is thrown the
                // camera turns to the foe and the player's box is put away, and the ball, its
                // shadow and the shakes land inside that box's place, where a moved piece would cut
                // the ball in two and show its other half at the view's edge. (A box covers more
                // than a tenth of its side's area; the ball and its sparkles far less.) The piece
                // stays in the list with no size, so that the Black and White layouts
                // (frontend/bw1.h) still find each side's piece where they look for it.
                if (foes2D < 1) std::fill(top.holes[0], top.holes[0] + 4, 0);
                if (mine2D < 1 && !levelUp) std::fill(top.holes[1], top.holes[1] + 4, 0);
                // (The enemy's box starts 4 pixels in from the left edge of its piece, as from the
                // screen's; the player's runs to the right edge of its piece.)
                Element e = Crop(0, enemy[0], enemy[1], enemy[2] - enemy[0], enemy[3] - enemy[1]);
                e.dx = viewLeft;
                e.dy = enemy[1];
                e.drop = LAYER_3D | LAYER_BACKDROP;
                e.crisp = true;
                e.wideOnly = true;
                if (foes2D < 1) e.sw = e.sh = 0;
                sc.items.push_back(e);
                Element m = Crop(0, mine[0], mine[1], mine[2] - mine[0], mine[3] - mine[1]);
                m.dx = viewRight - (mine[2] - mine[0]);
                m.dy = mine[1] - BattleBoxLift;
                m.drop = LAYER_3D | LAYER_BACKDROP;
                m.crisp = true;
                m.wideOnly = true;
                if (mine2D < 1 && !levelUp) m.sw = m.sh = 0;
                sc.items.push_back(m);
            }
            bw2BoxesTop = sc.items[0];
            bw2Boxes.clear();
            for (const Element& e : sc.items)
                if (e.wideOnly) bw2Boxes.push_back(e);
            bw2BoxesFrame = funcWatch.CurrentFrame();
            const bool moves = funcWatch.Ran(bw2.battleMove, 1), command = !moves && funcWatch.Ran(bw2.battleCommand, 1);
            // Choosing the target of a move in a double, triple or rotation battle: the foes'
            // panels above, the player's side below (touch screen rows 22-131).
            const bool target = !moves && !command && funcWatch.Ran(bw2.battleTarget, 1);
            // The touch screen's buttons, as BATTLE BUTTONS in the pause menu says (Black's are
            // drawn differently: frontend/bw1.h changes the corner panel made here into its own):
            //   STRIP (the default): the buttons in their own shapes on the message box's band,
            //   right of its text (Gen5Strip::Black2, frontend/gen5strip.h), on any view. Drawn a
            //   few frames longer than the menus' functions run (as the command menu turns into
            //   the moves neither runs for a frame or two, which blinked the buttons away): the
            //   strip draws only buttons the touch screen shows in their places.
            //   PANEL: the touch screen's panel as tall as the message box, at its right end.
            //   CORNER: that panel in the lower right corner, larger, standing above the box. A
            //   battle with two or three Pokemon on each side has as many HP boxes down the right,
            //   the lowest one ending at row 145, which the corner panel would cover: there it is
            //   PANEL.
            int style = bw1.on || !screens ? 0 : cfg.battleButtons;
            // (CLASSIC, the earlier STRIP: Black 2 and White 2 had the corner panel with it.)
            if (style == 3) style = 0;
            // (SUN AND MOON: the strip, its command buttons Sun and Moon's: Gen5Strip::Commands.)
            if (style == 4) style = 1;
            const bool strip = style == 1 && (funcWatch.Ran(bw2.battleMove, 4) ||
                funcWatch.Ran(bw2.battleCommand, 4) || funcWatch.Ran(bw2.battleTarget, 4));
            if (!wideView && style != 1) style = 0;
            if (wideView && screens && !bw1.on && kind == 2 && style == 0) style = 2;
            if (strip)
            {
                // Where the parties' rows of balls go (Gen5Strip::PartyRows), where the boxes were
                // moved above: under the foes' boxes, right-aligned to their arrows' tips (x 109 of
                // their piece, 120 with two or three a side), their last rows 25 and 62 below its
                // top; in a single battle under the player's box, right-aligned to it, its last
                // row 32 below the piece's top.
                Gen5Strip::PartyPlaces party;
                const Element* piece[2] = {};
                for (const Element& e : sc.items)
                    if (e.wideOnly && !piece[1]) (piece[0] ? piece[1] : piece[0]) = &e;
                if (piece[1] && sc.items[0].holeCount == 2)
                {
                    const bool one = piece[0]->sy == 26;
                    if (piece[0]->sw > 0)
                    {
                        party.foeRight = piece[0]->dx + (one ? 109 : 120);
                        party.foeTop = piece[0]->dy + (one ? 27 : 63);
                    }
                    if (piece[1]->sw > 0 && one && piece[1]->sy == 106)
                    {
                        party.mineRight = piece[1]->dx + piece[1]->sw - 3;
                        party.mineTop = piece[1]->dy + 33;
                    }
                }
                Gen5Strip::Black2(sc, wideView ? viewRight : 256, screens, moves || target || !command, party);
            }
            else if ((moves || command || target) && style == 2)
            {
                // PANEL: the corner panel's piece as tall as the message box (rows 147-189),
                // against the view's right edge.
                Element c = moves ? Crop(1, 0, 30, 256, 98) : target ? Crop(1, 0, 22, 256, 110) : Crop(1, 0, 78, 256, 114);
                c.scale = 43.0f / c.sh;
                c.dx = viewRight - 2 - c.sw * c.scale;
                c.dy = 147;
                c.border = true;
                sc.items.push_back(c);
            }
            else if (style == 1) {} // (STRIP between two menus: nothing)
            else if (moves)
                cornerPanel(Crop(1, 0, 30, 256, 98), 0.5f);   // the four moves, two by two (49 high)
            else if (command)
                cornerPanel(Crop(1, 0, 78, 256, 114), 0.44f); // FIGHT above BAG, RUN and POKEMON (50 high)
            else if (target)
                cornerPanel(Crop(1, 0, 22, 256, 110), 0.45f); // the targets (50 high)
        }
        else if (funcWatch.Ran(bw2.save, 8) || (funcWatch.Ran(bw2.saveWrite, 8) && !strcmp(lastKnownBw2.name, "save")))
        {
            // Saving from the X menu: the question, YES / NO, the card of the saved game and
            // the progress of the save are all on the touch screen (the top one keeps the
            // overworld, with a save icon over the player, and the top of a message box with an
            // arrow pointing down). Shown as the overworld with the message box along its
            // bottom, where the game's other messages are, and the rest of the touch screen as a
            // panel in the upper right corner. (While the save is written the game runs nothing
            // else for more than a second: the layout stays, rather than the two screens side
            // by side popping up for that time, as they did.)
            only("save", 0);
            sc.wide = worldWide;
            sc.weatherObj = weatherParticles();
            if (worldWide) sc.items[0].drop = LAYER_BG1; // the strip pointing at the other screen (as in the X menu)
            SaveScreenPieces(sc, wideView, viewRight, screens);
        }
        else if (funcWatch.Ran(bw2.fieldMenu, 8)) // (it skips a few frames while the menu opens)
        {
            // The menu's buttons at the right edge, mostly beside the overworld, in the game's
            // own grid of two columns, so that the D-pad moves the highlight where it looks
            // like it should.
            only("start-menu", 0);
            sc.wide = worldWide;
            sc.weatherObj = weatherParticles();
            // The strip along the bottom of the top screen (BG1, with an arrow down) only says
            // to look at the other screen; without it the overworld shows there instead (only where
            // the world is widened: a 4:3 view has nothing under it, and showed a black band).
            if (worldWide) sc.items[0].drop = LAYER_BG1;
            // The touch screen holds up to six buttons, two to a row, in a fixed grid: 126 x 44
            // pixels each, rows 48 apart from y = 22. A slot is used when its button's left
            // edge (a light frame) is there; the menu fills the slots row by row.
            struct Slot { Element crop; int row, col; };
            std::vector<Slot> buttons;
            int rows = 0;
            for (int row = 0; row < 3; row++)
                for (int col = 0; col < 2; col++)
                {
                    const int bx = col ? 130 : 2, by = 22 + row * 48;
                    const uint32_t c = screens[1].pixels[(by + 20) * 256 + bx + 2];
                    const int lum = (((c >> 16) & 0xFF) + ((c >> 8) & 0xFF) + (c & 0xFF)) / 3;
                    if (lum > 100)
                    {
                        buttons.push_back({ Crop(1, bx, by, 126, 44), row, col });
                        rows = row + 1;
                    }
                }
            // (None drawn: the menu is opening or closing. The overworld alone then.)
            if (!buttons.empty())
            {
                const float scale = wideView ? 0.45f : 0.4f, gap = 2, pad = 3;
                const float bw = 126 * scale, bh = 44 * scale;
                const float w = 2 * bw + gap, h = rows * bh + (rows - 1) * gap;
                const float x = (wideView ? 128 + viewWidth / 2 : 256.0f) - w - pad - 2;
                const float y = (192 - h) / 2;
                sc.items.push_back(FillRect(x - pad, y - pad, (int)(w + 2 * pad), (int)(h + 2 * pad), 0x14141C));
                sc.items.back().border = true;
                for (Slot b : buttons)
                {
                    b.crop.dx = x + b.col * (bw + gap);
                    b.crop.dy = y + b.row * (bh + gap);
                    b.crop.scale = scale;
                    sc.items.push_back(b.crop);
                }
            }
        }
        else if (funcWatch.Ran(bw2.field, 16))
        {
            only("top", 0);
            sc.wide = worldWide;
            sc.weatherObj = weatherParticles();
        }
        else if (funcWatch.Ran(bw2.bag, 2))
            sc = BagScene(viewWidth, screens);
        else if (funcWatch.Ran(bw2.options, 2))
            // The explanation of the chosen option (a box near the bottom of the other screen)
            // above the list of options.
            sc = Stack("options", { Crop(0, 0, 146, 256, 44), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
        else if (funcWatch.Ran(bw2.summary, 2))
            // Both pages (memo and details; stats and moves) use both screens.
            sc = Stack("summary", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
        else if (funcWatch.Ran(bw2.box, 2))
            // The chosen Pokemon's card (moves, ability, item) beside the box.
            sc = Stack("pc-box", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
        else if (funcWatch.Ran(bw2.dexOpen, 2) ||
                 (funcWatch.Ran(bw2.dexApp, 2) && !funcWatch.Ran(bw2.dexList, 2) && !funcWatch.Ran(bw2.dexEntry, 2)))
            // The opening: only the Poke Ball, filling the view, until the list takes over.
            Bw2DexCover(sc, viewWidth, screens);
        else if (funcWatch.Ran(bw2.dexEntry, 2))
            only("pokedex-entry", 1); // the other screen is an empty grid
        else if (funcWatch.Ran(bw2.dexList, 2))
        {
            // The list runs on from the top screen into the bottom one: one column, as on the DS,
            // with the background carried on to the edges of a wide view.
            sc = Stack("pokedex-list", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
            if (viewWidth > 256) Bw2DexSides(sc, viewWidth);
        }
        else if (funcWatch.Ran(bw2.townMap, 2))
            // The map (the place's name is on its own banner); the other screen's card of
            // flavour text is one press away (the escape hatch above).
            only("town-map", 1);
        else if (funcWatch.Ran(bw2.party, 2))
            only("party", 1);         // the top screen only has a backdrop
        else if (funcWatch.Ran(bw2.trainerCard, 2))
            only("trainer-card", 1);  // likewise
        else if (funcWatch.Ran(bw2.startMain, 2) && !funcWatch.Ran(bw2.startContinue, 2))
        {
            // The start menu: its list (the top screen) beside the saved game's cards (the
            // bottom one), across the whole view on the dark grey of the menu's own background
            // (merged.h, CleanMenu): the list's buttons without the Poke Ball and stripes behind
            // them (BG3), the cards without the stripes (BG2). The list goes on below the screen
            // (the DS shows its eighth entry cut in half), and so does the lower card: both are
            // drawn on below the screens (belowscreen.h). (After CONTINUE, the screens with the
            // C-Gear's questions are shown whole, below.)
            // The list: eight entries 24 rows apart from row 16 (x 33-223), the last one below
            // the screen. The cards: the saved game's (rows 15-114) and the key system's (from
            // row 117), which runs off the bottom of the screen and is never drawn further: it
            // is cut below its text and closed with the saved game's card's bottom edge.
            const int extra = 16;
            const bool regionalMenu = RegionalProfiles::Find(gameCode.c_str()) != nullptr || gameCode == "IRBS" || gameCode == "IRES" || gameCode == "IRDS"; // (Spanish Gen 5: as when they had profiles)
            // Keep complete rows for the new profiles: German labels exceed the English crop.
            Element list = Crop(0, regionalMenu ? 0 : 32, 15, regionalMenu ? 256 : 194, 193);
            Element cards = Crop(1, regionalMenu ? 0 : 22, 14, regionalMenu ? 256 : 214, 166);
            Element closing = Crop(1, regionalMenu ? 0 : 22, 109, regionalMenu ? 256 : 214, 6);
            list.drop = cards.drop = closing.drop = LAYER_BACKDROP;
            sc = CleanMenu("launch-menu", { list, cards }, viewWidth, 0x1c1c1c);
            // The key system's card is only there once the game has it to show (not in a new
            // save): without it there is nothing to close, and the closing edge would stand
            // alone under the saved game's card. It is there when anything other than the
            // background's own stripes (each row's colour at the screen's left edge) is drawn
            // where the card would be.
            bool keyCard = false;
            if (screens)
                for (int y = 120; y < 166 && !keyCard; y += 2)
                    for (int x = 30; x < 226; x += 4)
                        if (screens[1].pixels[y * 256 + x] != screens[1].pixels[y * 256 + 4]) { keyCard = true; break; }
            if (keyCard)
            {
                const Element& c = sc.items.back();
                closing.scale = c.scale;
                closing.dx = c.dx;
                closing.dy = c.dy + c.sh * c.scale;
                closing.crisp = true;
                sc.items.push_back(closing);
            }
            sc.extraRows[0] = extra;
            sc.redrawSkip[0] = 1 << 3;   // the list without the Poke Ball and stripes (BG3)
            sc.redrawUnscroll[0] = 2;     // the list whole, also when the game has scrolled it
            sc.redrawSkip[1] = 1 << 2;   // the cards without the stripes (BG2)
        }
        else if (funcWatch.Ran(bw2.nameEntry, 2))
            // The keyboard, below the question it answers ("Your name?", in the message box at
            // the bottom of the other screen).
            sc = Stack("naming", { Crop(0, 0, 144, 256, 48), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
        else if (funcWatch.Ran(bw2.intro, 2))
        {
            // A new game's introduction: everything (the professor, the questions, the choice
            // between the two characters) is on the top screen; the other only has a pattern.
            only("intro", 0);
            sc.softBars = true;
        }
        else
        {
            // Nothing recognised. Mostly a moment between screens (a fade, a button pressed in
            // battle) in which none of the watched functions runs: the last layout stays for
            // up to 45 frames. After that this is a screen without a layout of its own, and
            // both screens are shown side by side, so nothing is hidden.
            // A screen played only on the touch screen (g_touchLargeFuncs): the touch screen at the
            // full height of the view on its right, the top screen smaller in the room left of it
            // (on a 4:3 view, the touch screen alone).
            // The contests' dressing up (Diamond, Pearl, Platinum): of the top screen only the theme
            // (its box along the top) and the countdown in the heart matter (its message box stays
            // empty while the clock runs). They are cut out: the theme at the top right over the
            // touch screen, as wide as it, and the heart large at the left. Only while the theme's
            // box is up (white inside, its dark edge at the left): the instructions before and the
            // stage after keep the layouts they had.
            if (wideView && screens && screens[0].pixels && g_contestDressFunc >= 0 && funcWatch.Ran(g_contestDressFunc, 2) &&
                !AutoFocus::Blank(screens[1].pixels))
            {
                auto lum = [&](int x, int y) {
                    const uint32_t c = screens[0].pixels[y * 256 + x];
                    return (((c >> 16) & 0xFF) + ((c >> 8) & 0xFF) + (c & 0xFF)) / 3;
                };
                if (lum(60, 12) > 235 && lum(120, 12) > 235 && lum(200, 12) > 235 && lum(4, 12) < 90)
                {
                    const float left = 128 - viewWidth / 2, right = 128 + viewWidth / 2, gap = 4;
                    const float ts = 192.0f / (192.0f + 26.0f * 256.0f / 250.0f); // touch screen's scale
                    const float tw = 256 * ts, themeScale = tw / 250;
                    Element theme = Crop(0, 2, 2, 250, 26);
                    theme.scale = themeScale;
                    theme.dx = right - tw;
                    theme.dy = 0;
                    Element touch = Crop(1, 0, 0, 256, 192);
                    touch.scale = ts;
                    touch.dx = right - tw;
                    touch.dy = 26 * themeScale;
                    Element heart = Crop(0, 56, 30, 144, 74);
                    const float room = right - tw - left - 2 * gap;
                    heart.scale = std::min({ 1.25f, room / 144, 192.0f / 74 });
                    heart.dx = left + gap + (room - 144 * heart.scale) / 2;
                    heart.dy = (192 - 74 * heart.scale) / 2;
                    sc.name = "contest-dressing";
                    sc.items = { heart, theme, touch };
                    // (The rest of the view in the top screen's pink, from a plain spot of it.)
                    sc.bgScreen = 0;
                    sc.bgX = 60;
                    sc.bgY = 40;
                    lastKnownBw2 = sc;
                    lastKnownBw2Frame = funcWatch.CurrentFrame();
                    return sc;
                }
            }
            // The Musical's dressing up (Black and White): of the top screen only its message box
            // (y 146-191: what to do, then the name and description of the prop picked up)
            // matters; the curtain above it is decoration. The box at the touch screen's width
            // over it, the two in the middle of the view, the rest in the curtain's pink.
            if (wideView && screens && g_musicalDressFunc >= 0 && funcWatch.Ran(g_musicalDressFunc, 2) &&
                !AutoFocus::Blank(screens[1].pixels))
            {
                const float ts = 192.0f / (192.0f + 46.0f);
                const float tw = 256 * ts;
                Element box = Crop(0, 0, 146, 256, 46);
                box.scale = ts;
                box.dx = 128 - tw / 2;
                box.dy = 0;
                Element touch = Crop(1, 0, 0, 256, 192);
                touch.scale = ts;
                touch.dx = 128 - tw / 2;
                touch.dy = 46 * ts;
                sc.name = "musical-dressing";
                sc.items = { box, touch };
                sc.bgScreen = 0;
                sc.bgX = 8;
                sc.bgY = 100;
                lastKnownBw2 = sc;
                lastKnownBw2Frame = funcWatch.CurrentFrame();
                return sc;
            }
            if (touchLargeNow && screens && !AutoFocus::Blank(screens[1].pixels))
            {
                sc = TouchLargeScene(viewWidth, "touch-large");
                lastKnownBw2 = sc;
                lastKnownBw2Frame = funcWatch.CurrentFrame();
                return sc;
            }
            if (lastKnownBw2Frame && funcWatch.CurrentFrame() - lastKnownBw2Frame <= 45)
                return lastKnownBw2;
            // Both screens one colour (a fade to black or white between two screens, however
            // long): the last layout stays, rather than the two screens side by side popping up.
            const bool topBlank = screens && AutoFocus::Blank(screens[0].pixels);
            const bool bottomBlank = screens && AutoFocus::Blank(screens[1].pixels);
            if (lastKnownBw2Frame && topBlank && bottomBlank)
                return lastKnownBw2;
            if (topBlank && bottomBlank)
            {
                // (Both one colour before any known screen, as the game starts: that colour
                // over the whole view.)
                only("one-screen", 0);
                sc.bgScreen = 0;
                return sc;
            }
            // One screen with nothing on it (one colour), as in the logos and the opening
            // before the title screen: the other one alone at full size, the bars beside it
            // in soft colours from its edges (white beside a white logo). A change between that and both screens waits until
            // it has lasted 6 frames, so that a screen fading out first does not flash a layout.
            static int shownAlone = -1, wantAlone = -1;
            static uint32_t wantSince = 0;
            const int alone = topBlank == bottomBlank ? -1 : topBlank ? 1 : 0;
            const uint32_t now = funcWatch.CurrentFrame();
            if (alone != wantAlone)
            {
                wantAlone = alone;
                wantSince = now;
            }
            if (wantAlone != shownAlone && now - wantSince >= 6) shownAlone = wantAlone;
            if (shownAlone >= 0)
            {
                only("one-screen", shownAlone);
                // Soft bars from its edges where those are plain (a logo on white or black);
                // beside a picture (the opening's painted movie) they would be streaks of its
                // edge colours: black bars there, as around any film.
                bool plainEdges = true;
                if (screens && screens[shownAlone].pixels)
                    for (int side = 0; side < 2 && plainEdges; side++)
                    {
                        int lo = 255 * 3, hi = 0;
                        for (int y = 0; y < 192; y++)
                        {
                            const uint32_t c = screens[shownAlone].pixels[y * 256 + (side ? 255 : 0)];
                            const int l = ((c >> 16) & 0xFF) + ((c >> 8) & 0xFF) + (c & 0xFF);
                            lo = std::min(lo, l);
                            hi = std::max(hi, l);
                        }
                        plainEdges = hi - lo <= 90;
                    }
                sc.bgScreen = plainEdges ? shownAlone : -1;
                sc.bgX = 0;
                sc.bgY = 0;
                sc.softBars = plainEdges;
                return sc;
            }
            // (Platinum: a moment of an event in the overworld in which its own function stops for
            // a little longer, a fade with only a message on the top screen: the last layout up
            // to 2 seconds after the overworld last ran.)
            if (pt.on && lastKnownBw2Frame && funcWatch.Ran(pt.field, 120))
                return lastKnownBw2;
            sc = Stack("spread", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
            return sc;
        }
        lastKnownBw2 = sc;
        lastKnownBw2Frame = funcWatch.CurrentFrame();
        return sc;
    };

    auto pickScene = [&](bool cursorInUse, float viewWidth, const ScreenImage* screens) {
        Scene sc;
        g_dexShown = 0;
        auto only = [&](const char* name, int screen) {
            sc.name = name;
            sc.items = { FullScreen(screen) };
        };
        if (singleView())
        {
            // The game has put everything on the visible screen: the world is widened on a wide
            // view, a battle's edges are continued, and any other screen's bars take its colours.
            only("single", 0);
            if (sectionActive("OVY_12"))
            {
                sc.name = "battle";
                // The bag and party screens are 4:3 pages: no scene to continue past their edges.
                sc.edgeFill = viewWidth >= 300 && !singleScreenFlag[3];
                // The ROM says which command panel is up (1 main, 2 fight only, 4 moves) and what
                // is chosen. On a wide view they stand as a strip along the bottom, as in the
                // recomp of the original game, with the scene above left alone.
                const int menu = singleScreenFlag[1], sel = singleScreenFlag[2];
                if (menu != stripPubMenu || sel != stripPubSel) { stripPubMenu = menu; stripPubSel = sel; stripSel = sel; }
                // Same moves as the ROM's main menu: left/right along the row, up/down between rows of 2.
                if (menu == 1 || menu == 2)
                    for (char k : stripNav)
                        stripSel = k == 'L' ? std::max(0, stripSel - 1) : k == 'R' ? std::min(3, stripSel + 1)
                                 : k == 'U' ? (stripSel >= 2 ? stripSel - 2 : stripSel)
                                            : (stripSel < 2 ? stripSel + 2 : stripSel);
                stripNav.clear();
                const int shown = (menu == 1 || menu == 2) ? stripSel : sel;
                if (viewWidth >= 300 && (menu == 1 || menu == 2 || menu == 4))
                {
                    const float L = 128 - viewWidth / 2;
                    sc.name = menu == 4 ? "battle-moves" : "battle-cmd";
                    sc.items.push_back(FillRect(L, 137, (int)viewWidth + 1, 55, 0x20242C));
                    sc.items.push_back(FillRect(L, 137, (int)viewWidth + 1, 1, 0x5A6270));
                    Element label = { 0, 16, 153, 62, 16, L + 4.5f, 139.5f, 1.0f, 0, 255, false };
                    Element label2 = { 0, 16, 169, 80, 16, L + 64.5f, 139.5f, 1.0f, 0, 255, false };
                    if (menu != 4) {
                        sc.items.push_back(FillRect(L + 4, 139, 141, 16, 0xFFFFFF));
                        sc.items.push_back(label);
                        sc.items.push_back(label2);
                    }
                    const size_t firstButton = sc.items.size();
                    const float gap = 6;
                    const bool moves = menu == 4;
                    const int bw = moves ? 78 : 50, bh = moves ? 22 : 18;
                    const float sb = std::min(33.0f / bh, (viewWidth - 8 - 3 * gap) / (4 * bw));
                    float x = 128 - (4 * bw * sb + 3 * gap) / 2;
                    const float y = 156.5f + (33 - bh * sb) / 2;
                    for (int i = 0; i < 4; i++)
                    {
                        const int sx = moves ? 5 + (i & 1) * 80 : 133 + (i & 1) * 52;
                        const int sy = moves ? 141 + (i >> 1) * 24 : 149 + (i >> 1) * 20;
                        Element b = { 0, sx, sy, bw, bh, x, y, sb, 0, 255, false };
                        b.border = true;
                        b.borderColor = i == shown ? 0xF04040 : 0x101218;
                        b.borderWidth = i == shown ? 16 : 6;
                        sc.items.push_back(b);
                        x += bw * sb + gap;
                    }
                    (void)firstButton;
                }
            }
            else
            {
                if (sectionActive("field")) singleFieldFrame = rc_current_frame();
                sc.wide = viewWidth > 256.5f && (fieldActive() || (singleFieldFrame && rc_current_frame() - singleFieldFrame < 20));
                if (sc.wide && screens) sc.weatherObj = MergedParticleWeather(screens[0]);
                if (sc.wide && probeActive(probeLeaves)) sc.weatherRepeat = LAYER_BG2 | LAYER_BG3; // (as below)
            }
            return sc;
        }
        auto startMenu = [&]() {
            // (SAVE chosen: its screen, the saved game's orange card, is up on the touch screen
            // while the start menu's task still runs, for a second or two before the save's own
            // functions do: that screen whole, not cut to the menu's panel.)
            if (screens && screens[1].pixels)
            {
                auto orange = [&](int x, int y) {
                    const uint32_t c = screens[1].pixels[y * 256 + x];
                    const int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
                    return r > 200 && g > 100 && g < 190 && b < 110;
                };
                if (orange(40, 20) && orange(20, 60) && orange(236, 20))
                {
                    only("save", 1);
                    return;
                }
            }
            only("start-menu", 0);
            // (Not while the touch screen is black, the menu closing into an application or
            // the save: it was a black box over the world for a few frames.)
            if (screens && screens[1].pixels && AutoFocus::Blank(screens[1].pixels)) return;
            // On a wide view the panel stands at the right edge, mostly beside the overworld.
            // On the touch screen the panel is x 3-164, y 0-187: a grey frame two pixels wide at
            // its sides and foot, rounded at the foot's corners, round a dark green edge, with the
            // screen's background beside and below it. It is cut inside the frame (x 5-162, y 0-185),
            // the outline standing in for the frame all round, on a backing of the edge's colour
            // that squares off the corners (the frame's grey in them left out): no background
            // under the panel and the same edge on all four sides.
            const uint32_t* tb = screens && screens[1].pixels ? screens[1].pixels : nullptr;
            const uint32_t edge = tb ? (tb[100 * 256 + 5] & 0xFFFFFF) : 0x188241;
            const uint32_t frame = tb ? (tb[100 * 256 + 3] & 0xFFFFFF) : 0x494949;
            const int px0 = 5, pw = 158, ph = 186;
            // Flush with the view's right edge. With the Running Shoes button (a bar as wide as the
            // panel under it, its key and state under that: see shoesPix) the two stand as one
            // column in the middle of the view's height, a little smaller to fit.
            const float menuScale = shoesSeen || viewWidth < 300 ? 0.75f : 0.8f;
            const float menuX = 128 + viewWidth / 2 - pw * menuScale;
            const float below = shoesSeen ? SHOES_GAP + (SHOES_H - 4) * menuScale + SHOES_LABEL : 0;
            const float menuY = (192 - ph * menuScale - below) / 2;
            // (The backing runs on past the view's edge, so the panel meets it whatever the
            // rounding to whole pixels, the outline there off the view.)
            Element back{ -1, 0, 0, pw + 2, ph, menuX, menuY, menuScale, 0, 255, false };
            back.keys[0] = edge;
            back.border = true;
            sc.items.push_back(back);
            Element panel{ 1, px0, 0, pw, ph, menuX, menuY, menuScale, 0, 255, false };
            panel.keys[0] = frame;
            panel.keyRing = 2;
            sc.items.push_back(panel);
            // Its heading (the X button's sign and MENU, on the bar along the top, rows 0-15) is
            // left of the panel's middle: moved to the middle, the bar's colour where it was.
            if (!tb) return;
            bool bar = true;
            for (int x = px0; x < px0 + pw && bar; x++) bar = (tb[x] & 0xFFFFFF) == edge && (tb[15 * 256 + x] & 0xFFFFFF) == edge;
            int x0 = 256, x1 = -1, y0 = 192, y1 = -1;
            for (int y = 1; y < 15 && bar; y++)
                for (int x = px0; x < px0 + pw; x++)
                    if ((tb[y * 256 + x] & 0xFFFFFF) != edge)
                    {
                        x0 = std::min(x0, x); x1 = std::max(x1, x);
                        y0 = std::min(y0, y); y1 = std::max(y1, y);
                    }
            if (!bar || x1 < x0 || x1 - x0 > pw - 20) return;
            x0--; x1++; y0--; y1++; // (a pixel of the bar round it)
            const float shift = px0 + pw / 2.0f - (x0 + x1 + 1) / 2.0f;
            if (std::fabs(shift) < 1) return;
            Element cover{ -1, 0, 0, x1 - x0 + 1, y1 - y0 + 1, menuX + (x0 - px0) * menuScale, menuY + y0 * menuScale, menuScale, 0, 255, false };
            cover.keys[0] = edge;
            sc.items.push_back(cover);
            sc.items.push_back({ 1, x0, y0, x1 - x0 + 1, y1 - y0 + 1, menuX + (x0 - px0 + shift) * menuScale, menuY + y0 * menuScale,
                menuScale, 0, 255, false });
        };

        // The safety net below must not flash up for the few frames in which the field map is
        // not running during a door transition, so its condition has to hold for a while.
        static int spreadFrames = 0;
        const bool topFading = screens && screens[0].pixels && AutoFocus::Blank(screens[0].pixels);
        // Fly lands with the X menu's task gone quiet and the field map not yet running for about a
        // second, the world already drawn on the top screen: that is not a screen without a layout
        // (the two screens joined at 4:3 flashed up for a second after every Fly).
        static unsigned lastMenuTask = 0;
        if (probeActive(probeStartMenu)) lastMenuTask = rc_current_frame();
        const bool worldAfterMenu = lastMenuTask && rc_current_frame() - lastMenuTask < 900 && screens && screens[0].flags &&
            LayerClass(screens[0].flags[60 * 256 + 128]) == LAYER_3D && LayerClass(screens[0].flags[100 * 256 + 20]) == LAYER_3D;
        if (std::any_of(std::begin(probeTouch), std::end(probeTouch), probeActive) && !fieldActive() && !topFading && !worldAfterMenu &&
            !appActive("Battle") && !appActive("TitleScreen") && !appActive("IntroMovie") && !appActive("Credits"))
            spreadFrames++;
        else
            spreadFrames = 0;
        if (focus.manualFlip)
            only("manual", focus.wantBottom ? 0 : 1);
        else if (appActive("MainMenu") && viewWidth >= 300)
        {
            // The start menu (CONTINUE with the saved game, NEW GAME, ...) is all on the touch
            // screen; the top one is black. That screen at full height, its plain blue continued
            // to the view's edges instead of black bars.
            only("launch-menu", 1);
            sc.bgScreen = 1;
            sc.bgX = 2;
            sc.bgY = 96;
        }
        else if (appActive("TitleScreen") && !AutoFocus::Blank(screens[0].pixels) && !AutoFocus::Blank(screens[1].pixels))
            // The title screen (the logo above, Ho-Oh or Lugia flying below): the two side by
            // side, as the other games show theirs, instead of the logo alone. (Not the opening
            // movie: its two screens are one tall picture, the sky above the sea.)
            sc = Stack("title", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
        else if (appActive("IntroMovie") && !AutoFocus::Blank(screens[1].pixels))
            // The opening movie: its two screens are one tall picture (the night sky above, the
            // sea with the moon and the legendary bird below, where most of it happens), shown
            // as on a DS, one above the other; the bottom one alone while the top is one colour.
            sc = AutoFocus::Blank(screens[0].pixels) ? Stack("movie", { Crop(1, 0, 0, 256, 192) }, false, viewWidth)
                                                      : Stack("movie", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
        else if (appActive("PokemonSummary") && AutoFocus::Blank(screens[0].pixels))
            // Fading in or out: black, not the card's empty frames on black.
            only("summary", 0);
        else if (appActive("PokemonSummary"))
        {
            // The page's card is one tall card split across the screens; its two halves stand
            // side by side after the column with the page's name and the Pokemon's name,
            // picture and item, on the page's colour. The page tabs and the party grid are
            // left out; the D-pad does both. The game frames the card on its right only (it
            // runs off the screen on the left), so the halves are cut from inside that frame
            // and each gets an even frame of its own, with what is drawn on it centred (the
            // moves list, for one, stands left of the middle).
            const uint32_t page = screens[0].pixels[100 * 256 + 1] & 0xFFFFFF;
            const uint32_t frame = 0x414141;
            Element side = Crop(0, 152, 8, 104, 184), upper = Crop(0, 0, 22, 147, 170), lower = Crop(1, 0, 0, 147, 160);
            // The lower half keeps the EXP bar, which overlaps the frame's bottom edge: the
            // edge's shading and its rounded corner are left out around it.
            lower.keys[0] = screens[1].pixels[158 * 256 + 1] & 0xFFFFFF;
            lower.keyRing = 2;
            lower.cutX = 143;
            lower.cutY = 154;
            // A move chosen on the moves page: its category, power, accuracy and description
            // come up beside the list on the lower screen, where the page tabs and the party
            // grid were (GitHub #11). They run off the screen at the right. The stats stay;
            // the details are a fourth panel. On a wide view the four sit in one row, shrunk
            // to fit. On a narrow view two rows are larger: the Pokemon and its stats above,
            // the moves and the details below.
            const uint32_t* lpx = screens[1].pixels;
            const bool moveDetails = (lpx[5 * 256 + 140] & 0xFFFFFF) == frame &&
                (lpx[6 * 256 + 200] & 0xFFFFFF) == frame && (lpx[161 * 256 + 140] & 0xFFFFFF) == frame;
            // Choosing a move to forget for a new one (a TM, a level-up): the new move has a
            // panel of its own below the list and the details have a Cancel button under them,
            // both beyond the card's usual bottom edge.
            const bool learning = moveDetails && (lpx[185 * 256 + 60] & 0xFFFFFF) == frame &&
                (lpx[185 * 256 + 10] & 0xFFFFFF) == frame;
            if (moveDetails)
                lower.sw = 130; // the list and its right edge, not the details beside it
            if (learning)
                lower.sh = 190;
            const float pad = 4, gap = 6, margin = 6, h = 189;
            const int cardW = upper.sw;
            const float card = cardW + 2 * pad;
            const int rowCards = moveDetails ? 3 : 2;
            const float rowW = side.sw + rowCards * card + rowCards * gap;
            const float rowScale = std::min((192 - 2 * margin) / h, (viewWidth - 2 * margin) / rowW);
            const float gridW = card + gap + card;
            const float gridH = h + gap + h;
            const float gridScale = std::min((192 - 2 * margin) / gridH, (viewWidth - 2 * margin) / gridW);
            const bool grid = moveDetails && gridScale > rowScale;
            const float scale = grid ? gridScale : rowScale;
            const float spanW = grid ? gridW : rowW;
            const float spanH = grid ? gridH : h;
            const float left = 128 - spanW * scale / 2;
            const float top = 96 - spanH * scale / 2;
            const float sideX = grid ? left + (card - side.sw) * scale / 2.0f : left;
            const float statsX = grid ? left + (card + gap) * scale : left + (side.sw + gap) * scale;
            const float movesX = grid ? left : statsX + (card + gap) * scale;
            const float detailsX = grid ? statsX : movesX + (card + gap) * scale;
            const float row2 = grid ? top + (h + gap) * scale : top;
            float x = sideX;
            float y = top;
            sc.name = "summary";
            {
                // The name and item boxes run off the screen at the right, and the item box
                // off its bottom too: they are closed with mirrored copies of their left and
                // top edges, and the column's shaded strip at the right is painted over
                // beside them, as is the header's shaded end.
                const uint32_t* px = screens[0].pixels;
                const uint32_t column = px[100 * 256 + 154] & 0xFFFFFF;
                Element back = FillRect(x, y, side.sw, (int)h, column);
                back.scale = scale;
                back.border = true;
                back.borderColor = frame;
                back.borderRadius = 3;
                sc.items.push_back(back);
                auto at = [&](Element e, int sx, int sy) {
                    e.scale = scale;
                    e.dx = x + (sx - 152) * scale;
                    e.dy = y + (sy - 8) * scale;
                    sc.items.push_back(e);
                };
                at(side, 152, 8);
                at(FillRect(0, 0, 10, 16, px[15 * 256 + 153] & 0xFFFFFF), 246, 8);
                auto inBox = [&](int sy) {
                    for (int sx = 156; sx <= 158; sx++)
                        if ((px[sy * 256 + sx] & 0xFFFFFF) == frame) return true;
                    return false;
                };
                for (int sy = 26; sy < 192;)
                {
                    int end = sy;
                    while (end < 192 && inBox(end) == inBox(sy)) end++;
                    if (!inBox(sy)) at(FillRect(0, 0, 4, end - sy, column), 246, sy);
                    sy = end;
                }
                Element right = Crop(0, 152, 26, 6, 166);
                right.flipX = true;
                at(right, 250, 26);
                Element bottom = Crop(0, 152, 156, 98, 2);
                bottom.flipY = true;
                at(bottom, 152, 192);
                Element corner = Crop(0, 152, 156, 6, 2);
                corner.flipX = corner.flipY = true;
                at(corner, 250, 192);
            }
            const float cardX[2] = { statsX, movesX };
            const float cardY[2] = { top, row2 };
            Element* halves[2] = { &upper, &lower };
            for (int half = 0; half < 2; half++)
            {
                Element* e = halves[half];
                x = cardX[half];
                y = cardY[half];
                Element back = FillRect(x, y, cardW + 2 * (int)pad, (int)h, page);
                back.scale = scale;
                back.border = true;
                back.borderColor = frame;
                back.borderRadius = 3;
                sc.items.push_back(back);
                // What is drawn on the card comes in blocks, one above the other with the page's
                // colour between them; each block is centred across the panel, and all of them
                // together top to bottom.
                const uint32_t* px = screens[e->screen].pixels;
                const uint32_t edge = e->keys[0];
                auto drawn = [&](int sx, int sy) {
                    const uint32_t c = px[sy * 256 + sx] & 0xFFFFFF;
                    return c != page && !(sy >= e->sy + e->sh - e->keyRing && c == edge) &&
                        !e->Skips(sx, sy);
                };
                struct Block { int y0, y1, x0, x1; };
                std::vector<Block> blocks;
                int blank = 2;
                for (int sy = e->sy; sy < e->sy + e->sh; sy++)
                {
                    int r0 = cardW, r1 = -1;
                    for (int sx = 0; sx < e->sw; sx++)
                        if (drawn(sx, sy))
                        {
                            r0 = std::min(r0, sx);
                            r1 = sx;
                        }
                    if (r1 < 0)
                    {
                        blank++;
                        continue;
                    }
                    if (blank >= 2 || blocks.empty())
                        blocks.push_back({ sy, sy, r0, r1 });
                    Block& bl = blocks.back();
                    bl.y1 = sy;
                    bl.x0 = std::min(bl.x0, r0);
                    bl.x1 = std::max(bl.x1, r1);
                    blank = 0;
                }
                if (!blocks.empty())
                {
                    const float top = y + (pad + (h - 2 * pad - (blocks.back().y1 + 1 - blocks[0].y0)) / 2.0f) * scale;
                    for (const Block& bl : blocks)
                    {
                        Element piece = *e;
                        piece.sx = bl.x0;
                        piece.sw = bl.x1 - bl.x0 + 1;
                        piece.sy = bl.y0;
                        piece.sh = bl.y1 - bl.y0 + 1;
                        piece.scale = scale;
                        piece.dx = x + (pad + (cardW - piece.sw) / 2.0f) * scale;
                        piece.dy = top + (bl.y0 - blocks[0].y0) * scale;
                        sc.items.push_back(piece);
                        // A box the game runs off the screen or into the card's frame (the
                        // ability, the number of ribbons) gets sides of its own.
                        if (bl.x0 == 0 || bl.x1 == cardW - 1)
                            for (float bx : { piece.dx - 2 * scale, piece.dx + piece.sw * scale })
                            {
                                Element side = FillRect(bx, piece.dy, 2, piece.sh, frame);
                                side.scale = scale;
                                sc.items.push_back(side);
                            }
                    }
                }
            }
            if (moveDetails)
            {
                x = detailsX;
                y = row2;
                Element back = FillRect(x, y, cardW + 2 * (int)pad, (int)h, page);
                back.scale = scale;
                back.border = true;
                back.borderColor = frame;
                back.borderRadius = 3;
                sc.items.push_back(back);
                Element details = Crop(1, 128, 5, 128, learning ? 186 : 158);
                details.scale = scale;
                details.dx = x + (pad + (cardW - details.sw - 2) / 2.0f) * scale;
                details.dy = y + (h - details.sh) / 2.0f * scale;
                sc.items.push_back(details);
                // The panel's right edge is past the screen, so the card closes it.
                Element edge = FillRect(details.dx + details.sw * scale, details.dy, 2, details.sh, frame);
                edge.scale = scale;
                sc.items.push_back(edge);
            }
            sc.bgScreen = 0;
            sc.bgX = 1;
            sc.bgY = 100;
        }
        else if (appActive("Bag"))
            // The bag screen with the description of the chosen item above it (the box at the
            // bottom of the other screen, rows 142-191; the picture of the bag above it is left
            // out).
            sc = Stack("bag", { Crop(0, 0, 142, 256, 50), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
        else if (appActive("PCBox"))
            // The selected Pokemon's info card from the other screen beside the box.
        {
            sc = SideBySide("pc-box", Crop(0, 0, 34, 216, 156), Crop(1, 0, 0, 256, 192), viewWidth);
            sc.bgScreen = 0;
            sc.bgX = 236;
            sc.bgY = 100;
        }
        else if (appActive("Pokedex"))
        {
            // Every Pokedex page fills both screens, so they are joined into one page: as one
            // tall picture for the closed cover (red at both left edges), otherwise as a spread
            // with the entry on the left and the list or controls on the right.
            auto red = [&](int screen) {
                uint32_t c = screens[screen].pixels[100 * 256 + 10];
                return ((c >> 16) & 0xFF) > 180 && ((c >> 8) & 0xFF) < 100 && (c & 0xFF) < 100;
            };
            bool cover = red(0) && red(1);
            uint32_t title = screens[0].pixels[8 * 256 + 200];
            auto light = [](uint32_t c) { return ((c >> 16) & 0xFF) > 235 && ((c >> 8) & 0xFF) > 235 && (c & 0xFF) > 235; };
            // The list page has a red title bar and, once the cover has slid away, bare paper
            // between the picture and the description.
            int bare = 0;
            for (int y = 127; y < 131; y++)
                for (int x = 4; x < 96; x++) bare += light(screens[0].pixels[y * 256 + x]);
            bool listPage = ((title >> 16) & 0xFF) > 200 && ((title >> 8) & 0xFF) < 90 && (title & 0xFF) < 90 && bare > 280;
            // The detail pages have a coloured title bar on the top screen and a blue tab bar
            // at the foot of the bottom screen.
            uint32_t tab = screens[1].pixels[176 * 256 + 63];
            bool tabPage = !light(title) && (tab & 0xFF) > 150 && ((tab >> 16) & 0xFF) < 120 && !listPage &&
                (((title >> 16) & 0xFF) < 200 || ((title >> 8) & 0xFF) > 90);
            // The cover is one picture over both screens that slides away to the left as the
            // Pokedex opens (and back as it closes, the screens fading out meanwhile). While it
            // is still at the bottom screen's left edge the tall picture stays: as a spread its
            // two halves beside the pages looked like the Pokedex twice (GitHub #12).
            {
                static uint32_t coverFrame = 0;
                const uint32_t now = rc_current_frame();
                const uint32_t e = screens[1].pixels[100 * 256 + 10];
                const int er = (e >> 16) & 0xFF, eg = (e >> 8) & 0xFF, eb = e & 0xFF;
                const bool coverEdge = er >= 60 && er * 2 > eg * 5 && er * 2 > eb * 5; // (red, or darkened by a fade)
                if (cover)
                    coverFrame = now;
                else if (!listPage && !tabPage && coverEdge && coverFrame && now - coverFrame < 40)
                    cover = true;
            }
            auto put = [&](Element e, float x, float y, float scale) {
                e.dx = x;
                e.dy = y;
                e.scale = scale;
                sc.items.push_back(e);
            };
            const float W = viewWidth, L = 128 - W / 2;
            // The list as one page: the pieces of the entry on the top screen are laid out
            // again around the number grid. A title bar runs across the top; on the left are
            // the name, the picture and the type and size card; on the right the description
            // sits above the grid and its buttons. From screens `top` and `bot`, moved right by
            // `off`.
            auto listPieces = [&](int top, int bot, float off) {
                auto putKeyed = [&](Element e, float x, float y, float scale) {
                    for (size_t k = 0; k < 4 && k < g_dexRuling.size(); k++) e.keys[k] = g_dexRuling[k];
                    put(e, x, y, scale);
                };
                const float l = L + off, t = 0.77f, barH = 17 * t;
                for (float x = l; x < l + W; x += 100 * t) put(Crop(top, 140, 0, 100, 17), x, 0, t);
                put(Crop(top, 0, 0, 80, 17), l, 0, t);
                const float leftW = W * 0.43f, rightW = W - leftW, rx = l + leftW;
                const float nameW = 156 * t;
                putKeyed(Crop(top, 100, 21, 156, 39), l + (leftW - nameW) / 2, barH + 3, t);
                const float statsY = 192 - 64 * t - 2;
                putKeyed(Crop(top, 100, 62, 156, 64), l + (leftW - nameW) / 2, statsY, t);
                const float picTop = barH + 3 + 39 * t, picS = std::min((statsY - picTop) / 102, leftW / 96);
                putKeyed(Crop(top, 4, 24, 96, 102), l + (leftW - 96 * picS) / 2, picTop + (statsY - picTop - 102 * picS) / 2, picS);
                const float descS = std::min(t, (rightW - 4) / 248), descH = 56 * descS;
                putKeyed(Crop(top, 4, 132, 248, 56), rx + (rightW - 248 * descS) / 2, barH + 2, descS);
                const float gridTop = barH + 2 + descH + 1, gridS = std::min((192 - gridTop) / 192, rightW / 256);
                put(Crop(bot, 0, 0, 256, 192), rx + (rightW - 256 * gridS) / 2, 192 - 192 * gridS, gridS);
            };
            // The screens show a strip of the cover 256 pixels wide followed by the pages,
            // scrolled left by `shift` as the Pokedex opens (8 pixels a frame) and back as it
            // closes. It is found by matching the kept cover, allowing for the fade that ends
            // the closing.
            const auto& unit = topUnitOf() == 0 ? nds->GPU.GPU2D_A : nds->GPU.GPU2D_B;
            const int fadeMode = (unit.MasterBrightness >> 14) & 3;
            const int fade = (fadeMode == 1 || fadeMode == 2) ? std::min<int>(unit.MasterBrightness & 0x1F, 16) : 0;
            auto faded = [&](uint32_t c) {
                uint32_t out = 0;
                for (int sh = 0; sh < 24; sh += 8)
                {
                    int v = (c >> sh) & 0xFF;
                    v = fadeMode == 1 ? v + (255 - v) * fade / 16 : v - v * fade / 16;
                    out |= (uint32_t)v << sh;
                }
                return out;
            };
            auto alike = [&](uint32_t a, uint32_t b) {
                if (!fade) return (a & 0xFFFFFF) == (b & 0xFFFFFF);
                for (int sh = 0; sh < 24; sh += 8)
                    if (std::abs((int)((a >> sh) & 0xFF) - (int)((b >> sh) & 0xFF)) > 12) return false;
                return true;
            };
            int shift = -1;
            for (int d = 0; g_dexCoverKept && d <= 240 && shift < 0; d++)
            {
                bool same = true;
                for (int y : { 20, 150 })
                    for (int x = 0; x + d < 256 && same; x += 3)
                        same = alike(screens[0].pixels[y * 256 + x], faded(g_dexCover[0][y * 256 + x + d]));
                if (same) shift = d;
            }
            // Kept while it is shown closed (red at both left edges, the green slot in its
            // circle, no fade), unless it has already started to move.
            const uint32_t slot = screens[0].pixels[95 * 256 + 128];
            const bool closedNow = !fade && (screens[0].pixels[100 * 256 + 10] & 0xFFFFFF) == 0xEB3030 &&
                (screens[1].pixels[100 * 256 + 10] & 0xFFFFFF) == 0xEB3030 && ((slot >> 8) & 0xFF) > 180 && ((slot >> 16) & 0xFF) < 100;
            if (closedNow && shift <= 0)
            {
                memcpy(g_dexCover[0], screens[0].pixels, sizeof g_dexCover[0]);
                memcpy(g_dexCover[1], screens[1].pixels, sizeof g_dexCover[1]);
                g_dexCoverKept = true;
                shift = 0;
            }
            if (W >= 300 && (shift >= 0 || cover))
            {
                // A wide view: the cover fills it, the edge of the pages under it (a dark line
                // and an arrow) at the view's right edge and its button bar continued to both
                // edges, and it slides across the whole view in step with the screens, the
                // pages coming in behind it where the screens show them (GitHub #12).
                const int d = std::max(shift, 0);
                const bool live = d == 0; // (the screens show the whole cover)
                const int st = live ? 0 : 2, sb = live ? 1 : 3;
                const float k = 0.5f, T = d / 256.0f * W, right = L + W - T;
                sc.name = "pokedex-cover";
                sc.items.clear();
                if (live) g_dexShown = 1;
                auto add = [&](Element e, float x, float y, float stretch) {
                    e.dx = x;
                    e.dy = y;
                    e.scale = k;
                    e.stretchX = stretch;
                    sc.items.push_back(e);
                };
                if (!live)
                {
                    // The list page beside it, joined to its edge: as last shown, or before
                    // it has been, the part that the screens show (the pages stay still under
                    // the sliding cover, so that is their right `d` columns; while it closes
                    // the bottom screen's are not quite the list page's).
                    sc.items.push_back(FillRect(L - 1, -1, (int)W + 3, 194, g_dexPaper));
                    if (g_dexPagesKept) listPieces(4, 5, right - L);
                    const size_t first = sc.items.size();
                    if (!g_dexPagesKept && !fade) listPieces(0, 1, right - L);
                    for (size_t i = first; i < sc.items.size();)
                    {
                        Element& e = sc.items[i];
                        const int cut = 256 - d - e.sx;
                        if (cut >= e.sw)
                        {
                            sc.items.erase(sc.items.begin() + i);
                            continue;
                        }
                        if (cut > 0)
                        {
                            e.sx += cut;
                            e.sw -= cut;
                            e.dx += cut * e.scale;
                        }
                        i++;
                    }
                }
                const uint32_t red = live ? screens[0].pixels[100 * 256 + 10] & 0xFFFFFF : 0xEB3030;
                sc.items.push_back(FillRect(L - 1, -1, (int)std::ceil(right - L) + 1, 194, red));
                add(Crop(st, 0, 0, 240, 192), 64 - T, 0, 1);
                add(Crop(sb, 0, 0, 240, 20), 64 - T, 96, 1);
                add(Crop(sb, 0, 20, 256, 132), 64 - T, 96 + 20 * k, 1);
                add(Crop(sb, 0, 189, 256, 3), 64 - T, 96 + 189 * k, 1);
                // The pages' edge: the line down the top screen and the arrow at the top of the
                // bottom one (the rest of the bottom screen's right edge is the cover's red).
                add(Crop(st, 240, 0, 16, 192), right - 8, 0, 1);
                add(Crop(sb, 240, 0, 16, 20), right - 8, 96, 1);
                // (The bar's end columns are plain: they are stretched to the view's edges.)
                add(Crop(sb, 0, 152, 1, 37), L - T, 96 + 152 * k, (64 - L) / k);
                add(Crop(sb, 0, 152, 256, 37), 64 - T, 96 + 152 * k, 1);
                add(Crop(sb, 255, 152, 1, 37), 192 - T, 96 + 152 * k, (L + W - 192) / k);
                if (!live && fade)
                {
                    // The kept cover and page have no fade of their own.
                    Element f = FillRect(L - 1, -1, (int)W + 3, 194, fadeMode == 1 ? 0xFFFFFF : 0);
                    f.alpha = (uint8_t)(fade * 255 / 16);
                    sc.items.push_back(f);
                }
            }
            else if (cover || W < 300)
            {
                sc = Stack(cover ? "pokedex-cover" : "pokedex", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, !cover, viewWidth);
                if (cover) g_dexShown = 1;
                // The view beside the tall cover in its red, not black bars: from wherever the
                // cover is in a row of the bottom screen (its edge, light at times, moves while
                // it slides; the red darkens with a fade).
                for (int x = 0; cover && x < 256; x++)
                {
                    const uint32_t c = screens[1].pixels[100 * 256 + x];
                    const int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
                    if (r >= 60 && r * 2 > g * 5 && r * 2 > b * 5)
                    {
                        sc.bgScreen = 1;
                        sc.bgX = x;
                        sc.bgY = 100;
                        break;
                    }
                }
            }
            else if (listPage)
            {
                sc.name = "pokedex-list";
                sc.items.clear();
                // The page is drawn on plain paper: the two most common colours in an empty
                // strip of the top screen are the paper and its ruling, and the ruling is
                // left out of the rearranged pieces so that they do not show as patches.
                uint32_t paper = 0;
                std::vector<std::pair<int, uint32_t>> ruling;
                {
                    // Sampled from the empty area between the picture and the description.
                    std::map<uint32_t, int> count;
                    for (int y = 113; y < 131; y++)
                        for (int x = 4; x < 96; x++) count[screens[0].pixels[y * 256 + x] & 0xFFFFFF]++;
                    int best = 0;
                    for (auto& c : count)
                        if (c.second > best)
                        {
                            best = c.second;
                            paper = c.first;
                        }
                    uint32_t line = paper;
                    int lineCount = 0;
                    for (auto& c : count)
                        if (c.first != paper && c.second > lineCount)
                        {
                            lineCount = c.second;
                            line = c.first;
                        }
                    // The ruling also has lighter greys where lines cross; those are between
                    // the line colour and the paper, and losing one inside a picture would
                    // hardly show.
                    count.clear();
                    for (int y = 24; y < 126; y++)
                        for (int x = 4; x < 100; x++) count[screens[0].pixels[y * 256 + x] & 0xFFFFFF]++;
                    for (auto& c : count)
                    {
                        uint32_t r = (c.first >> 16) & 0xFF, g = (c.first >> 8) & 0xFF, bl = c.first & 0xFF;
                        if (r == g && g == bl && r > (line & 0xFF) && r < (paper & 0xFF)) ruling.push_back({ -c.second, c.first });
                    }
                    std::sort(ruling.begin(), ruling.end());
                    if (ruling.size() > 3) ruling.resize(3);
                    if (line != paper) ruling.push_back({ 0, line });
                    sc.bgScreen = 0;
                    for (int i = 127 * 256 + 4; i < 131 * 256; i++)
                        if ((screens[0].pixels[i] & 0xFFFFFF) == paper)
                        {
                            sc.bgX = i % 256;
                            sc.bgY = i / 256;
                            break;
                        }
                }
                g_dexPaper = paper;
                g_dexRuling.clear();
                for (auto& r : ruling) g_dexRuling.push_back(r.second);
                if (!fade && shift < 0)
                {
                    memcpy(g_dexPages[0], screens[0].pixels, sizeof g_dexPages[0]);
                    memcpy(g_dexPages[1], screens[1].pixels, sizeof g_dexPages[1]);
                    g_dexPagesKept = true;
                }
                g_dexShown = 2;
                listPieces(0, 1, 0);
            }
            else if (!tabPage)
            {
                // Search and anything else: both screens as the two columns of a page.
                sc = Stack("pokedex", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
                if (light(screens[0].pixels[2 * 256 + 250]))
                {
                    sc.bgScreen = 0;
                    sc.bgX = 250;
                    sc.bgY = 2;
                }
            }
            else
            {
                // The other pages (area, size, forms): the title bar of the top screen and the
                // tab bar of the bottom screen frame the whole view, with the two bodies as
                // the columns of one page between them.
                sc.name = "pokedex-page";
                sc.items.clear();
                for (int i = 24 * 256; i < 192 * 256; i++)
                {
                    uint32_t c = screens[0].pixels[i];
                    if (((c >> 16) & 0xFF) > 235 && ((c >> 8) & 0xFF) > 235 && (c & 0xFF) > 235)
                    {
                        sc.bgScreen = 0;
                        sc.bgX = i % 256;
                        sc.bgY = i / 256;
                        break;
                    }
                }
                const float headH = 18, footH = 28, room = 192 - headH - footH;
                const float b = std::min(W / 512, room / 170);
                put(Crop(0, 0, 21, 256, 169), L + (W / 2 - 256 * b) / 2, headH + (room - 169 * b) / 2, b);
                put(Crop(1, 0, 0, 256, 162), 128 + (W / 2 - 256 * b) / 2, headH + (room - 162 * b) / 2, b);
                for (float x = L + 200; x < L + W; x += 40) put(Crop(0, 100, 0, 40, 18), x, 0, 1);
                put(Crop(0, 0, 0, 220, 18), L, 0, 1);
                for (float x = L; x < L + W; x += 6) put(Crop(1, 61, 162, 6, 28), x, 192 - footH, 1);
                put(Crop(1, 0, 162, 256, 28), 0, 192 - footH, 1);
            }
        }
        else if (appActive("GearMap") || appActive("TownMap"))
        {
        {
            // The game's panel runs from the top screen (region, place, description) on into
            // the bottom one (the map and the prompt): the info above the map, as one panel,
            // fits any width (side by side, neither filled the height at 16:9). Fly's map
            // leaves out the marking bars (only the Pokegear map edits them; they are empty
            // here unless the player made notes, and cost a third of the size).
            const int infoRows = appActive("TownMap") ? 82 : 128;
            sc = Stack("map", { Crop(0, 0, 64, 256, infoRows), Crop(1, 0, 3, 256, 189) }, false, viewWidth);
            // The panel's own blue at the sides (taken from its left edge, so it follows fades)
            // instead of the grey around other scenes.
            if (screens[1].pixels)
                sc.items.insert(sc.items.begin(), FillRect(128 - viewWidth / 2 - 1, -1, (int)std::ceil(viewWidth) + 3, 194,
                                                           screens[1].pixels[100 * 256 + 4] & 0xFFFFFF));
        }
            sc.bgScreen = 0;
            sc.bgX = 128;
            sc.bgY = 58;
        }
        else if (appActive("GearRadio"))
            // The radio: who is speaking and what they say are in a box at the foot of the other
            // screen (rows 120 to 191); shown above the radio, as the phone's clock is.
            sc = Stack("radio", { Crop(0, 0, 120, 256, 72), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
        else if (appActive("GearPhone") && screens[1].flags &&
            LayerClass(screens[1].flags[170 * 256 + 30]) == LAYER_OBJ)
            // A call in progress (the contact list is inactive and a sprite panel covers its
            // tab bar): the caller's words are in a box on the top screen.
            only("call", 0);
        else if (appActive("GearPhone"))
            // The clock and call text from the other screen above the contact list.
            sc = Stack("phone", { Crop(0, 0, 16, 256, 58), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
        else if (appActive("TrainerCard"))
            // The Trainer Card: the Badge Case (the top screen) beside the card, as Platinum's.
            // Only the card was shown, so the badges needed the dual-screen layout.
            sc = Stack("trainer-card", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
        else if (appActive("ChooseStarter"))
        {
            // The Pokemon preview and the professor's text, with the Poke Balls from the
            // other screen inset in a corner.
            only("starter", 0);
            Element balls = Crop(1, 0, 0, 256, 150);
            if (viewWidth >= 300)
            {
                // Wide view: the preview moves to the left edge and the tray of Poke Balls
                // stands in the space that frees up on the right.
                const float L = 128 - viewWidth / 2, R = 128 + viewWidth / 2;
                sc.items[0].dx = L;
                balls.scale = std::min(0.62f, (viewWidth - 256 + 36) / 256);
                balls.dx = R - 256 * balls.scale;
                balls.dy = 72 - 75 * balls.scale;
            }
            else
            {
                balls.dx = 3;
                balls.dy = 3;
                balls.scale = 0.42f;
            }
            balls.border = viewWidth >= 300 && !AutoFocus::Blank(screens[1].pixels);
            sc.items.push_back(balls);
        }
        else if (appActive("NamingScreen"))
            only("naming", 1);
        else if (appActive("OakSpeech") && AutoFocus::Blank(screens[0].pixels) && !AutoFocus::Blank(screens[1].pixels))
            // Pages of the intro that use the bottom screen alone.
            only("bottom", 1);
        else if (appActive("OakSpeech"))
        {
            // The professor on the top screen; choices from the bottom screen (its backdrop art
            // dropped) are placed where they hide the least text.
            only("intro", 0);
            Element el;
            const uint8_t drop = LAYER_BG3 | LAYER_BACKDROP;
            if (viewWidth >= 300)
            {
                // Wide view: the professor's screen moves to the left edge and its backdrop,
                // which is the same all the way across, is continued to the right edge. The
                // choices from the bottom screen (buttons, the boy and the girl) stand in
                // that extra space instead of on top of the professor.
                const float L = 128 - viewWidth / 2, R = 128 + viewWidth / 2, free = viewWidth - 256;
                // Everything on the bottom screen that is not its plain background colour is a
                // choice: buttons, or the cards of the boy and the girl. The cards and the red
                // frame around the selected one are part of the background layer, so the
                // pieces are found and cut out by colour rather than by layer.
                const uint32_t plain = screens[1].pixels[96 * 256 + 2] & 0xFFFFFF;
                // A faint Poke Ball is sometimes drawn into that background in nearly the
                // same blue; it counts as background too.
                auto nearPlain = [&](uint32_t c) {
                    return std::abs((int)((c >> 16) & 0xFF) - (int)((plain >> 16) & 0xFF)) <= 56 &&
                        std::abs((int)((c >> 8) & 0xFF) - (int)((plain >> 8) & 0xFF)) <= 56 &&
                        std::abs((int)(c & 0xFF) - (int)(plain & 0xFF)) <= 56;
                };
                int bx0 = 256, by0 = 192, bx1 = -1, by1 = -1;
                for (int y = 8; y < 184; y++)
                    for (int x = 0; x < 256; x++)
                        if (!nearPlain(screens[1].pixels[y * 256 + x] & 0xFFFFFF))
                        {
                            bx0 = std::min(bx0, x);
                            bx1 = std::max(bx1, x);
                            by0 = std::min(by0, y);
                            by1 = std::max(by1, y);
                        }
                // Alone in the lower right corner there is only a "touch to continue" hint.
                const bool found = bx1 >= bx0 && bx1 - bx0 < 250 && !(bx0 >= 144 && by0 >= 128);
                // The box around the choices only ever grows while they are up: a button that
                // flashes when pressed must not make the whole group jump about.
                static int cx0, cy0, cx1, cy1, cedge;
                static unsigned choiceSeen = 0;
                const unsigned now = rc_current_frame();
                const bool fresh = !choiceSeen || now - choiceSeen > 40;
                if (found)
                {
                    int edge = 0;
                    if (screens[0].flags)
                        for (int y = 8; y < 140; y++)
                            for (int x = 255; x > edge; x--)
                                if (!(LayerClass(screens[0].flags[y * 256 + x]) & drop))
                                {
                                    edge = x;
                                    break;
                                }
                    cx0 = fresh ? bx0 : std::min(cx0, bx0);
                    cy0 = fresh ? by0 : std::min(cy0, by0);
                    cx1 = fresh ? bx1 : std::max(cx1, bx1);
                    cy1 = fresh ? by1 : std::max(cy1, by1);
                    cedge = fresh ? edge : std::max(cedge, edge);
                    choiceSeen = now;
                }
                const bool showing = choiceSeen && now - choiceSeen <= 40;
                // While he only talks, his screen is in the middle. For a choice it slides to
                // the left edge and the choices stand in the space that frees up beside him,
                // instead of on top of him. His backdrop is the same all the way across, so it
                // is continued to both edges of the view.
                static float slide = 0;
                static unsigned slideFrame = 0;
                if (now != slideFrame)
                {
                    slide += std::clamp((showing ? 1.0f : 0.0f) - slide, -1.0f / 14, 1.0f / 14);
                    slideFrame = now;
                }
                const float ease = slide * slide * (3 - 2 * slide);
                const float picX = L * ease;
                sc.items[0].dx = picX;
                for (float x = picX - 2; x > L - 2; x -= 2)
                {
                    Element strip = Crop(0, 0, 0, 2, 192);
                    strip.dx = x;
                    strip.crisp = true;
                    sc.items.push_back(strip);
                }
                for (float x = picX + 256; x < R; x += 2)
                {
                    Element strip = Crop(0, 0, 0, 2, 192);
                    strip.dx = x;
                    strip.crisp = true;
                    sc.items.push_back(strip);
                }
                if (showing)
                {
                    int x0 = std::max(0, cx0 - 2), y0 = std::max(0, cy0 - 2);
                    el = Crop(1, x0, y0, std::min(255, cx1 + 2) - x0 + 1, std::min(191, cy1 + 2) - y0 + 1);
                    el.keys[0] = plain;
                    el.keyTolerance = 56;
                    // They may reach over the right of the professor's screen as far as
                    // there is nothing but backdrop there (above the message box).
                    float room = R - 3 - (L + cedge + 6);
                    if (room < free) room = free;
                    el.scale = std::min({ 1.25f, room / el.sw, 136.0f / el.sh });
                    float w = el.sw * el.scale, h = el.sh * el.scale;
                    el.dx = R - 3 - room + (room - w) / 2;
                    el.dy = 4 + (136 - h) / 2;
                    el.alpha = (uint8_t)(255 * ease);
                    sc.items.push_back(el);
                }
            }
            else if (SmartOverlay(screens, 1, 160, 144, drop, 180, 120, LAYER_BG0, 255, el) &&
                SmartOverlay(screens, 1, 200, 152, drop, 180, 120, LAYER_BG0, 255, el))
                // The lower right corner only ever holds a "touch to continue" hint.
                sc.items.push_back(el);
        }
        else if (std::any_of(std::begin(probeSave), std::end(probeSave), probeActive) &&
                 // Closing, the X menu's save step runs on for a few frames after the save
                 // screen is gone and the menu is back.
                 (sectionActive("touch_save_app") || !probeActive(probeStartMenu)))
            only("save", 1);
        else if (probeActive(probeMart))
            // Poke Mart: the item's description from the other screen above the list of goods.
        {
            sc = Stack("mart", { Crop(0, 0, 141, 256, 51), Crop(1, 0, 0, 256, 192) }, false, viewWidth);
            sc.bgScreen = 1;
            sc.bgX = 6;
            sc.bgY = 100;
        }
        else if (std::any_of(std::begin(probeChoice), std::end(probeChoice), probeActive))
        {
            // A question asked in the overworld: the answer buttons are on the bottom screen.
            // They are drawn, without that screen's background, at the right above the message box.
            only("choice", 0);
            Element el;
            if (SmartOverlay(screens, 1, 256, 192, LAYER_BG2 | LAYER_BG3 | LAYER_BACKDROP, 168, 136, 0, 255, el))
            {
                // Keep the piece the same while the question is up, growing it if needed, so
                // that a button flashing does not move or resize the group.
                static Element held;
                static unsigned heldAt = 0;
                const unsigned now = rc_current_frame();
                if (heldAt && now - heldAt <= 8)
                {
                    int x0 = std::min(held.sx, el.sx), y0 = std::min(held.sy, el.sy);
                    int x1 = std::max(held.sx + held.sw, el.sx + el.sw), y1 = std::max(held.sy + held.sh, el.sy + el.sh);
                    el.sx = x0;
                    el.sy = y0;
                    el.sw = x1 - x0;
                    el.sh = y1 - y0;
                    el.scale = std::min({ 1.0f, 168.0f / el.sw, 136.0f / el.sh });
                }
                held = el;
                heldAt = now;
                el.dx = (viewWidth >= 300 ? 128 + viewWidth / 2 - 3 : 252) - el.sw * el.scale;
                el.dy = 142 - el.sh * el.scale;
                sc.items.push_back(el);
            }
        }
        else if (sectionActive("OVY_108"))
            // The Safari Zone's Area Customizer and the placing of its objects (overlay 108, theirs
            // alone): the chosen area on the top screen, the areas to arrange on the touch screen.
            // Both side by side the whole time. (The top screen's card stood there alone, and what
            // was being arranged could not be seen.)
            sc = Stack("safari-areas", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
        else if (sectionActive("OVY_29"))
            // Mom's savings (overlay 29, the overworld's touch screen while money goes into or out
            // of the bank): the saved and the held money on the top screen, the keypad for the
            // amount on the touch screen. Both side by side. (The overworld stood alone with the
            // money windows, and the keypad could not be seen.)
            sc = Stack("bank", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
        else if (athlonNow)
        {
            // The Pokeathlon: both screens side by side, as the SIDE layout shows them (the
            // announcer and the scores are on the top screen while the events are played on
            // the touch screen; one of them alone always hid something).
            sc = Stack("pokeathlon", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
        }
        else if (sectionActive("OVY_68"))
            // The move relearner and the move tutors (overlay 68, theirs alone): the Pokemon's
            // moves on the top screen, the moves to teach and what each does on the touch screen.
            // Both side by side the whole time. (Left to the safety net below, the list showed only
            // while the game waited on the touch screen, and every press of the d-pad down the
            // list put the top screen back alone.)
            sc = Stack("relearner", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
        else if (menuReturn > 0)
            startMenu();
        else if (probeActive(probeStartMenuWait) && !appBottomNow)
        {
            // An application chosen in the start menu is loading (the field prepares it for a
            // while before it starts): the menu while it fades, then the bottom screen,
            // where these applications appear, instead of the top screen and both.
            if (!AutoFocus::Blank(screens[1].pixels))
                startMenu();
            else
                only("bottom", 1);
        }
        else if (focus.wantBottom || appBottomNow)
            only("bottom", 1);
        else if ((battleSubmenuLast && battleSubmenuLast + 3 >= rc_current_frame()) ||
                 // (Opening, the Bag or the party pauses for about 5 frames after it has started,
                 // with neither it nor the battle running: without this the battle would flash
                 // up at 4:3 in between.)
                 (battleSubmenuLast && battleSubmenuLast + 12 >= rc_current_frame() && !sectionActive("OVY_12")))
            // In-battle bag and party screens (overlay 8) fill the bottom screen.
            only("battle-submenu", 1);
        else if (probeActive(probeBattleInput) ||
            // While the commands slide out and the moves in, the game stops reading the touch
            // screen for a few frames; the strip stays up meanwhile (see battleStripUntil).
            (frame < battleStripUntil && sectionActive("OVY_12") && !AutoFocus::Blank(screens[1].pixels)))
        {
            // Battle, choosing a command or a move. On a wide view the buttons are taken off
            // the touch screen one by one and laid out as a strip along the bottom, in place
            // of the message box (which only says "What will X do?" at that point): nothing
            // of the scene is covered. Which menu is up is read from the colours of its
            // buttons; while they slide in or out neither is recognised and no buttons are
            // shown. Anything else the battle asks on the touch screen (a target, yes or no)
            // has no strip of its own and is shown whole, as a card at the lower left.
            sc = gen4BattleInput(viewWidth, screens);
        }
        else if (probeActive(probeStartMenu) && fieldActive())
            startMenu();
        else if (spreadFrames >= 40)
            // Safety net for screens without a layout of their own: something is waiting for a
            // touch, so both screens are shown joined as one spread rather than hiding either.
            sc = Stack("spread", { Crop(0, 0, 0, 256, 192), Crop(1, 0, 0, 256, 192) }, true, viewWidth);
        else if (cursorInUse)
            // Nothing on screen maps to the touchscreen, so show it while the cursor is out.
            only("bottom", 1);
        else
        {
            only("top", 0);
            if (sectionActive("OVY_12"))
            {
                // A battle outside its menus: messages and animations.
                sc.name = "battle";
                sc.edgeFill = true;
            }
            else if (probeActive(probeEvolution))
            {
                // An evolution (from a Rare Candy in the Bag it runs with no battle overlay):
                // its bars are the scene's colours too, and its text box reaches across the view.
                sc.edgeFill = true;
                int y0, y1;
                if (screens && screens[0].pixels && WideBoxFind(screens[0], y0, y1))
                {
                    sc.wideBox[0] = y0;
                    sc.wideBox[1] = y1;
                }
            }
        }
        // The overworld is drawn across the whole wide view by the widescreen 3D renderer.
        sc.wide = viewWidth > 256.5f && (fieldActive() || menuReturn > 0) && !sc.items.empty() && sc.items[0].screen == 0 &&
            sc.items[0].sw == 256 && sc.items[0].sh == 192 && sc.items[0].dx == 0 && sc.items[0].scale == 1.0f;
        // Snow, rain and sand are sprites. Repeat them beside the screen, as Platinum and the
        // Black games do from their weather functions (see Scene::weatherObj).
        if (sc.wide && screens) sc.weatherObj = MergedParticleWeather(screens[0]);
        // HeartGold's leaves falling on the Bell Tower while the Kimono Girls dance for Ho-Oh are
        // backgrounds 2 and 3, a screen wide and scrolled across it: repeated beside the screen
        // too, instead of each leaf at its edge drawn out into a streak to the view's edge.
        if (sc.wide && probeActive(probeLeaves)) sc.weatherRepeat = LAYER_BG2 | LAYER_BG3;
        return sc;
    };
    Scene scene;
    scene.items = { FullScreen(0) };
    std::vector<uint32_t> mergedImage;
    SDL_Texture* mergedTex = nullptr;
    GpuCompositor* gpuCompose = nullptr;
    BattleWide battleWide;
    const bool cpuCompose = getenv("SSR_CPU_COMPOSE") != nullptr;
    int mergedTexW = 0, mergedTexH = 0;

    // Test navigator (--nav): walks the player to a list of tiles, learning which moves
    // are blocked as it goes and routing around them.
    struct NavState
    {
        std::vector<std::pair<int, int>> way;
        std::vector<int> push;
        int pushDir = -1;
        size_t idx = 0;
        std::set<std::tuple<int, int, int>> blocked;
        int dir = -1, lastDir = -1, fromX = -1, fromZ = -1, map = -1;
        uint32_t since = 0, started = 0;
        bool active = false;
        bool outdoor = true; // the permission grid only describes the overworld matrix
    } navState;
    {
        std::istringstream ss(opt.nav);
        std::string item;
        while (std::getline(ss, item, ';'))
        {
            int x, z;
            char push = 0;
            // "x,z" or "x,z,U|D|L|R": on arriving, keep walking that way until the map changes (a door).
            int n = sscanf(item.c_str(), "%d,%d,%c", &x, &z, &push);
            if (n >= 2)
            {
                navState.way.push_back({ x, z });
                const char* dirs = "UDLR";
                const char* p = n == 3 ? strchr(dirs, push) : nullptr;
                navState.push.push_back(p ? (int)(p - dirs) : -1);
            }
        }
        navState.active = !navState.way.empty();
    }
    auto readRam = [&](uint32_t a) -> uint32_t {
        if (a < 0x02000000 || a >= 0x02400000) return 0;
        uint32_t v;
        memcpy(&v, nds->MainRAM + (a & nds->MainRAMMask), 4);
        return v;
    };
    // sFieldSysPtr -> location (map id) and playerAvatar -> mapObject -> current tile.
    auto playerPos = [&](int& map, int& x, int& z) {
        uint32_t fs = readRam(0x021D4158), loc = readRam(fs + 0x20), obj = readRam(readRam(fs + 0x40) + 0x30);
        map = (int)readRam(loc);
        x = (int)readRam(obj + 0x64);
        z = (int)readRam(obj + 0x6C);
        return obj != 0;
    };
    // Movement permissions of the overworld, if given: lets the navigator plan around
    // walls and one-way ledges instead of discovering them.
    struct NavGrid { int w = 0, h = 0; std::vector<uint16_t> cells; };
    auto loadNavGrid = [](const std::string& path) {
        NavGrid g;
        std::ifstream f(path, std::ios::binary);
        uint16_t dims[2] = {};
        f.read((char*)dims, 4);
        g.w = dims[0];
        g.h = dims[1];
        g.cells.resize((size_t)g.w * g.h);
        f.read((char*)g.cells.data(), g.cells.size() * 2);
        return g;
    };
    NavGrid navOverworld;
    std::map<int, NavGrid> navInterior;
    if (!opt.navMap.empty()) navOverworld = loadNavGrid(opt.navMap);
    for (auto& e : opt.navMapIds) navInterior[e.first] = loadNavGrid(e.second);
    static const int navDX[4] = { 0, 0, -1, 1 }, navDZ[4] = { -1, 1, 0, 0 };
    // Where a step in direction d from (x, z) ends up; false if it cannot be made.
    auto navMove = [&](int x, int z, int d, int& ox, int& oz) -> bool {
        if (navState.blocked.count({ x, z, d })) return false;
        ox = x + navDX[d];
        oz = z + navDZ[d];
        const NavGrid* grid = &navOverworld;
        if (!navState.outdoor)
        {
            auto it = navInterior.find(navState.map);
            grid = it == navInterior.end() ? nullptr : &it->second;
        }
        if (!grid || grid->cells.empty() || navState.map < 0) return true;
        auto perm = [&](int px, int pz) -> uint16_t {
            return px < 0 || pz < 0 || px >= grid->w || pz >= grid->h ? 0x8000 : grid->cells[(size_t)pz * grid->w + px];
        };
        if (navState.idx < navState.way.size() && navState.way[navState.idx] == std::make_pair(ox, oz)) return true; // doors
        uint16_t p = perm(ox, oz);
        int b = p & 0xFF;
        // Ladders, stairs and door mats warp: only step on one when it is the waypoint.
        if ((b >= 0x3C && b <= 0x3F) || (b >= 0x5E && b <= 0x6F)) return false;
        if (b >= 0x38 && b <= 0x3B)
        {
            // Ledge: 0x38 jumps right, 0x39 left, 0x3A up, 0x3B down, landing on the far side.
            static const int ledgeDir[4] = { 3, 2, 0, 1 };
            if (ledgeDir[b - 0x38] != d) return false;
            ox += navDX[d];
            oz += navDZ[d];
            return !(perm(ox, oz) & 0x8000);
        }
        return !(p & 0x8000);
    };
    // Next direction (0 up, 1 down, 2 left, 3 right) on a shortest path.
    auto navStep = [&](int x, int z, int tx, int tz) -> int {
        const int R = 64;
        if (x < 0 || z < 0 || x > 4096 || z > 4096) return -1; // not a position (mid-warp)
        int x0 = std::min(x, tx) - R, z0 = std::min(z, tz) - R;
        int w = std::abs(x - tx) + 2 * R + 1, h = std::abs(z - tz) + 2 * R + 1;
        std::vector<int8_t> first((size_t)w * h, -1);
        std::deque<std::pair<int, int>> q;
        q.push_back({ x, z });
        first[(size_t)(z - z0) * w + (x - x0)] = 4;
        while (!q.empty())
        {
            auto [cx, cz] = q.front();
            q.pop_front();
            int8_t f = first[(size_t)(cz - z0) * w + (cx - x0)];
            if (cx == tx && cz == tz) return f;
            for (int d = 0; d < 4; d++)
            {
                int nx, nz;
                if (!navMove(cx, cz, d, nx, nz)) continue;
                if (nx < x0 || nz < z0 || nx >= x0 + w || nz >= z0 + h) continue;
                int8_t& slot = first[(size_t)(nz - z0) * w + (nx - x0)];
                if (slot != -1) continue;
                slot = f == 4 ? (int8_t)d : f;
                q.push_back({ nx, nz });
            }
        }
        return -1;
    };
    uint32_t scriptClock = frame; // equals frame unless --battle-mash holds it during battles

    Canvas canvas;
    PauseMenu menu;
    bool fastInputFocused = true;
    double ffFrameMs = 0; // emulation time of one frame while fast forwarding (see speed)
    // (The same in parts: the frame that is shown, which draws its screens; the one before it,
    // which draws the 3D and the widescreen world the picture shows (ffDrawnMs); and each hidden
    // one before those, which draws nothing. Measured as one, the hidden frames cost more the
    // fewer a picture held, and two a picture were chosen and dropped by turns: a picture every
    // refresh, then every second one, and back.)
    double ffShownMs = 0, ffDrawnMs = 0, ffHiddenMs = 0;
    // Fast forward's pictures are shown this many refreshes of the screen apart (see speed): 1,
    // or more where the frames of one picture take longer than a refresh.
    int ffRefreshes = 1;
    std::string toast;
    uint32_t toastUntil = 0;
    int shownFps = 0;
    uint32_t presented = 0, fpsSince = 0;
    auto say = [&](const std::string& msg) {
        toast = msg;
        toastUntil = frame + 120;
    };
    // Achievement celebrations: the unlock banners, one at a time, about four seconds each.
    // (achievements.cpp queues them; the test hook makes one for the pictures.)
    UnlockBanner unlockBanner;
    const bool testUnlock = getenv("SSR_TEST_UNLOCK") != nullptr;
    bool testUnlockDone = false;
    std::vector<uint32_t> shot;
    std::vector<int16_t> audioBuf(48000 * 2);
    // Sound stretching for when the emulation runs slow (audiostretch.h).
    AudioStretch audioStretch;
    std::vector<int16_t> audioOut;
    uint64_t audioTick = 0;
    double audioSlow = 1.0;
    // Sound made while fast forwarding, played at its own speed (FastForwardAudio).
    FastForwardAudio ffAudio;
    bool ffInBattle = false;
    bool audioWasFastForward = false;
    bool running = true;
    bool mouseDown = false;
    int mouseTapHold = 0;      // frames a click lasts at least (see SDL_MOUSEBUTTONDOWN)
    int mouseX = 0, mouseY = 0;
#if !defined(__SWITCH__) && !defined(SSR_PHONE)
    uint32_t lastPointerUse = 0;
    bool pointerUsed = false, pointerHeld = false;
#endif
    // On a touch screen, the Pokedex's cover is pushed across as on the DS: a swipe to the left
    // from the right half of the closed cover opens it (A), and a swipe to the right from the left
    // half of the list closes it (B). (A quarter of the screen across, more across than down.)
    struct
    {
        SDL_FingerID id = 0;
        bool down = false;
        float x0 = 0, y0 = 0;
    } dexSwipe;
    int dexSwipeKey = 0, dexSwipeFrames = 0;
#ifdef __SWITCH__
    // The Switch's touch screen: its SDL sends finger events and no mouse events made from them,
    // so a finger is followed here (the first one down) and taken as the mouse below.
    bool switchFinger = false;
    SDL_FingerID switchFingerId = 0;
    float switchFingerX = 0, switchFingerY = 0;
#endif
    // Touch cursor for devices without a touchscreen: moved with the right stick or IJKL,
    // pressed with the left trigger or Space.
    float cursorX = 128, cursorY = 96;
    uint32_t cursorShownUntil = 0;
    PadState prevPad;
    struct { bool up = false, down = false, left = false, right = false; } heldNav; // directions held last tick
    bool softResetHeld = false; // (L, R and SELECT held: START is the games' soft reset, not the menu)
    bool prevMenuStart = false; // (+ held last tick: it opens the pause menu)
    bool swallowMenuButtons = false; // keeps the buttons that closed the menu from reaching the game
    uint32_t kbKeysHeld = 0; // the keyboard's DS buttons held this frame
    const double frameTime = 1.0 / 59.8261;
    const double paceTime = screenPace > 0 ? screenPace : frameTime; // (between pictures: see screenPace)
    uint64_t perfFreq = opt.headless ? 1 : SDL_GetPerformanceFrequency();
    uint64_t nextTick = opt.headless ? 0 : SDL_GetPerformanceCounter();
    uint64_t lastRefresh = 0; // the last vsync'd present's return, a refresh of the screen
    int refreshSamples = 0;

    Sampler::Start();
    double perfAcc[6] = {};
    double perfWorst = 0;
    int perfN = 0;
    uint64_t perfWait3D = SsrStats().Wait3DNs.load(), perfWaitWide = SsrStats().WaitWideNs.load();
    auto perfNow = []() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    double perfT = perfNow(), perfFrameStart = perfT;
    // Of "scene" in the timing lines (SSR_EMU_PROF): the screens' sections and focus, choosing
    // the layout, its edges and extra rows (the Black games), sound and the overlay, the world's
    // picture taken for the view.
    double sceneProf[5] = {};
    double sceneProfT = 0;
    auto sceneMark = [&](int part) {
        if (!SsrProf::On) return;
        const double t = perfNow();
        if (part >= 0) sceneProf[part] += t - sceneProfT;
        sceneProfT = t;
    };
    // --timing: the same, a line per frame.
    double perfFrame[6] = {};
    FILE* timingFile = nullptr;
    if (!opt.timing.empty())
    {
        timingFile = fopen(opt.timing.c_str(), "w");
        if (!timingFile) fprintf(stderr, "cannot write %s\n", opt.timing.c_str());
        else fprintf(timingFile, "frame,total,input,emulate,scene,compose,present,wait,wait_3d,wait_wide,wide_lines,shot\n");
    }
    uint64_t timingWait3D = 0, timingWaitWide = 0;
    bool timingShot = false, timingStarted = false;
    auto perfMark = [&](int phase) {
        if (!perfOn && !timingFile) return;
        double t = perfNow();
        perfAcc[phase] += t - perfT;
        perfFrame[phase] += t - perfT;
        perfT = t;
    };

    // Showing a frame: put together (by the graphics card unless SSR_CPU_COMPOSE), the
    // overlay on top, presented, then the wait that keeps frames 1/60 s apart.
    struct DrawJob
    {
        bool valid = false;
        bool merged = false, overlayUsed = false, wantShot = false;
        uint32_t frameNo = 0; // (for the name of a screenshot)
        int outW = 0, outH = 0;
        SDL_Rect rects[2] {};
        const u32* top = nullptr;
        const u32* bot = nullptr;
        ScreenImage screens[7] {}; // (2 to 5: g_dexCover and g_dexPages)
        Scene scene;
        WideImage wide;
        bool battleRender = false; // the widened battle picture is still to be made (BattleRender)
        std::vector<uint8_t> flags[2], edgeFlat[2];
        std::vector<uint32_t> edge[2], widePixels;
        std::vector<uint16_t> edgeBlend[2];

        // For drawing while the next frame is emulated: copies of what that changes. The
        // screens themselves stay: the emulation draws into the other framebuffer and swaps
        // them at its very end. The layer flags and edges are redrawn line by line, and the
        // widescreen picture is swapped when the 3D is drawn. (The widescreen picture itself
        // stays as it is for the next frame, GPU3D_Wide.h, but not over several: copied when
        // fast forwarding.)
        void Keep(bool severalFrames)
        {
            for (int i = 0; i < 2; i++)
            {
                ScreenImage& sc = screens[i];
                if (sc.flags) { flags[i].assign(sc.flags, sc.flags + 256 * (192 + scene.extraRows[i])); sc.flags = flags[i].data(); }
                if (sc.edge) { edge[i].assign(sc.edge, sc.edge + 2 * 192); sc.edge = edge[i].data(); }
                if (sc.edgeBlend) { edgeBlend[i].assign(sc.edgeBlend, sc.edgeBlend + 2 * 192); sc.edgeBlend = edgeBlend[i].data(); }
                if (sc.edgeFlat) { edgeFlat[i].assign(sc.edgeFlat, sc.edgeFlat + 2 * 192); sc.edgeFlat = edgeFlat[i].data(); }
            }
            if (severalFrames && wide.pixels && wide.w > 0 && wide.h > 0 && wide.pixels == melonDS::Wide.Front)
            {
                widePixels.assign(wide.pixels, wide.pixels + (size_t)wide.w * wide.h);
                wide.pixels = widePixels.data();
            }
        }
        // For a picture shown a frame later still (`ahead`): by then the emulation has drawn
        // over both framebuffers and the widescreen picture's memory, so copies of all of it.
        // Made once the next frame runs (KeepLater): the frame just run's framebuffer and
        // widescreen picture stay as they are through the next frame, and the copies (4 MB at
        // 720 lines) took 1.5 ms of the time between two frames' emulation.
        std::vector<uint32_t> screenPixels[2], plainPixels[2];
        bool keepLater = false;
        void KeepLater()
        {
            if (!keepLater) return;
            keepLater = false;
            for (int i = 0; i < 2; i++)
            {
                ScreenImage& sc = screens[i];
                if (!sc.pixels) continue;
                const u32* old = sc.pixels;
                screenPixels[i].assign(old, old + 256 * (192 + scene.extraRows[i]));
                sc.pixels = screenPixels[i].data();
                if (top == old) top = sc.pixels;
                if (bot == old) bot = sc.pixels;
            }
            for (int i = 0; i < 2; i++)
            {
                // (top and bot, where not one of the screens above: the plain layouts.)
                const u32*& p = i ? bot : top;
                if (!p || p == screens[0].pixels || p == screens[1].pixels) continue;
                plainPixels[i].assign(p, p + 256 * 192);
                p = plainPixels[i].data();
            }
            if (!battleRender) KeepWide(); // (a widened battle picture: once it is made)
        }
        void KeepWide()
        {
            if (wide.pixels && wide.w > 0 && wide.h > 0 && wide.pixels != widePixels.data())
            {
                widePixels.assign(wide.pixels, wide.pixels + (size_t)wide.w * wide.h);
                wide.pixels = widePixels.data();
            }
        }
    };
    DrawJob nowJob, pendingJob;

    // The pipeline: each frame is shown while the next one is emulated on a thread of its
    // own (emuthread.h), so that the time for showing it no longer adds to the emulation's.
    // On the Switch by default ("pipeline" in the settings), elsewhere with SSR_PIPELINE=1.
    // A frame then reaches the screen one frame later. Not with the headless tests or
    // lockstep, nor with screenshots unless SSR_PIPELINE is set.
#ifdef __SWITCH__
    bool pipelined = cfg.pipeline;
#else
    bool pipelined = getenv("SSR_PIPELINE") != nullptr;
#endif
    if (opt.headless || ref || (!opt.shotDir.empty() && !getenv("SSR_PIPELINE"))) pipelined = false;
    EmuThread emuThread;
#ifdef __SWITCH__
    // The closing down's watch (see the end of main), its thread made now: at the end, with
    // the program's memory all but used, it was never seen to start (test runs stopped for good
    // at "[exit] achievements", and its message never came).
    std::atomic<double> exitDeadline { 0 };
    std::atomic<bool> exitFinished { false };
    std::thread exitWatch([&] {
        bool said = false;
        while (!exitFinished)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            const double d = exitDeadline;
            if (d > 0 && !said) { fprintf(stderr, "[exit] (watched)\n"); fflush(stderr); said = true; }
            if (d <= 0 || perfNow() < d || exitFinished) continue;
            fprintf(stderr, "[exit] closing down did not finish within 5 seconds: ending the program without the rest\n");
            fflush(stderr);
            SwitchPlatform::Finish();
            SwitchPlatform::ForceExit();
        }
    });
#endif
    int emuSpeed = 1, emuGot = 0;
    // Fast forward's music at its own speed (ff_music.h): a copy of the console that only plays
    // the song, a frame of it for each frame shown. Its sound instead of the game's while there
    // is any (emuMusicGot); else the stretches of FastForwardAudio, as before.
    FfMusic ffMusic;
    std::vector<int16_t> musicBuf(4096 * 2);
    int emuMusicGot = 0, ffMusicWait = 0, ffMusicFind = 0;
    // (The copy is playing: its sound is the one heard, even in a picture it ran no frame for.)
    bool emuMusicOn = false;
    // The copy's frames are run by the clock, not one a picture (ffMusicDue: how many are owed, from
    // the time since the last picture, ffMusicAt). Where the pictures are a whole number of
    // refreshes apart, one a picture played the song at a half or a third of its speed.
    double ffMusicDue = 0, ffMusicAt = 0;
    unsigned ffMusicEvent = 0;
    // The copy's own time each picture (its frame, and the song's volume handed to it): part of
    // what a picture of fast forward costs, which the number of frames a picture is chosen by.
    double ffMusicMs = 0;
    // A PC runs the frames and shows the picture on one thread, one after the other: there the
    // rest of a picture's work (the input, the music's copy above, choosing the picture and
    // putting it together, handing it over) is measured, ffPictureMs, and the frames a picture
    // holds leave room for it. It had been taken as about 3 ms: on a slower processor (a Steam
    // Deck) it is more, and the pictures of fast forward missed their refresh by turns.
    double ffPictureMs = 0, emuFramesMs = 0, emuBeginMs = 0, pictureWorkFrom = 0;
    bool ffPictureTimed = false; // (this picture's frames were fast forward's, run on this thread)
    // Fast forward held, at normal speed for a direction's first quarter second (ffTapSlow): the
    // copy plays on through it, instead of the song cut off and started again at every press.
    bool emuTapSlow = false;
    bool ffMusicWanted = false; // (set before each run: fast forward's sound is on)
    double emuMs = 0, perfEmu = 0;
    uint64_t perfDsFrames = 0; // DS frames emulated since the last timing line (several a frame when fast forwarding)

    // The emulation of one frame (several when fast-forwarding). Every frame's sound is kept
    // and played back at normal speed; see the fast-forward sound below.
    // Fast forward runs several frames at once and shows the last: the others' 2D and widescreen
    // world are not drawn (rc_frame_hidden, rc_wide_render_skip), so it goes faster and shows
    // more frames. SSR_FF_FULL=1 draws them all, for comparing.
    static const bool ffFull = getenv("SSR_FF_FULL") != nullptr;
    auto runFrames = [&]() {
        const double t0 = perfNow();
        int filled = 0;
        if (ffMusicWanted && (emuSpeed > 1 || emuTapSlow) && gameMusic.musicOn && !gameMusic.streamChannels)
        {
            // (Another song, or the song stopped: the copy ends, and a new one starts a few frames
            // on, once the sound processor has taken the command.)
            if (ffMusicEvent != gameMusic.musicEvent)
            {
                ffMusicEvent = gameMusic.musicEvent;
                if (ffMusic.playing) ffMusicWait = 4;
                ffMusic.End();
                ffMusic.gaveUp = false;
            }
            if (!ffMusic.playing && !ffMusic.gaveUp)
            {
                if (ffMusicWait > 0) ffMusicWait--;
                else if (!ffMusic.Begin(*nds)) ffMusic.gaveUp = true;
            }
        }
        else if (ffMusic.playing || ffMusic.gaveUp || ffMusicWait)
        {
            ffMusic.End();
            ffMusic.gaveUp = false;
            ffMusicWait = 0;
            ffMusicEvent = gameMusic.musicEvent;
        }
        const double b1 = perfNow();
        for (int i = 0; i < emuSpeed; i++)
        {
            // (The widescreen world drawn during a frame is shown after the next one.)
            rc_frame_hidden = !ffFull && emuSpeed > 1 && i < emuSpeed - 1;
            rc_wide_render_skip = !ffFull && emuSpeed > 1 && i < emuSpeed - 2;
            // (The shown frame hands on the world drawn in the frame before it and draws none for
            // the frame after, a hidden one: rc_wide_draw_skip. Drawn, it was never shown, a whole
            // picture of the world at the 3D RESOLUTION each picture of fast forward.)
            rc_wide_draw_skip = !ffFull && emuSpeed > 1 && i == emuSpeed - 1;
            // (The DS-resolution 3D picture on the graphics chip, drawn at the end of this frame
            // for the next: only the one the shown frame takes, see WideGpuDSLazy.)
            melonDS::WideGpuDSLazy = rc_3d_render_skip = !ffFull && emuSpeed > 1 && i != emuSpeed - 2;
            rc_frame++;
            if (funcWatchOn) funcWatch.NextFrame();
            const double f0 = perfNow();
            nds->RunFrame();
            gameMusic.Apply(); // (MUSIC / SOUND EFFECTS: a change heard at once)
            Achievements::DoFrame(); // (on this thread: it reads the game's memory)
            const int avail = nds->SPU.GetOutputSize();
            if (avail > 0)
            {
                if (filled + avail > (int)audioBuf.size() / 2)
                    audioBuf.resize((size_t)(filled + avail) * 2);
                filled += nds->SPU.ReadOutput(audioBuf.data() + filled * 2, avail);
            }
            // (With what runs after the frame for each one, above: all of it is paid again for
            // each frame a picture holds.)
            if (emuSpeed > 1)
            {
                double& part = i == emuSpeed - 1 ? ffShownMs : i == emuSpeed - 2 ? ffDrawnMs : ffHiddenMs;
                const double ms = perfNow() - f0;
                part = part > 0 ? part * 0.9 + 0.1 * ms : ms;
            }
        }
        emuGot = filled;
        rc_frame_hidden = rc_wide_render_skip = rc_wide_draw_skip = false;
        melonDS::WideGpuDSLazy = rc_3d_render_skip = false;
        const double m0 = perfNow();
        if (ffMusic.playing)
        {
            // (The song's volume as the game has it now: its fades in and out.)
            if (!gameMusic.players && ffMusicFind-- <= 0)
            {
                gameMusic.players = gameMusic.FindPlayers();
                ffMusicFind = 120;
            }
            ffMusic.MirrorVolumes(*nds, gameMusic.players && GameMusic::PlayersAt(gameMusic.players) ? gameMusic.players : nullptr, gameMusic.musicOn);
        }
        emuMusicGot = 0;
        if (ffMusic.playing)
        {
            // (At most 4 at once: a longer hold-up, a song starting, is not made up.)
            ffMusicDue += ffMusicAt > 0 ? (m0 - ffMusicAt) / (frameTime * 1000) : 1.0;
            ffMusicAt = m0;
            const int run = std::min((int)ffMusicDue, 4);
            ffMusicDue = std::min(ffMusicDue - run, 1.0);
            for (int k = 0; k < run; k++)
                emuMusicGot += ffMusic.Frame(musicBuf.data() + (size_t)emuMusicGot * 2, (int)(musicBuf.size() / 2) - emuMusicGot);
        }
        else ffMusicDue = ffMusicAt = 0;
        emuMusicOn = ffMusic.playing;
        emuMs = perfNow() - t0;
        emuBeginMs = b1 - t0; // (a copy started: once a song, not each picture)
        emuFramesMs = m0 - b1;
        if (ffMusic.playing)
        {
            const double ms = emuMs - (m0 - t0);
            ffMusicMs = ffMusicMs > 0 ? ffMusicMs * 0.9 + 0.1 * ms : ms;
        }
        else ffMusicMs = 0;
    };
    if (pipelined)
    {
        if (!emuThread.Start(runFrames)) pipelined = false;
#ifdef __SWITCH__
        // The emulation has core 0 (emuthread.h); the main thread goes to core 2, beside a
        // widescreen thread (the DS-resolution 3D thread is on core 1).
        if (pipelined) SwitchPlatform::MoveMainThread();
#endif
        fprintf(stderr, "[pipeline] %s\n", pipelined ? "on: each frame is shown while the next one is emulated" : "could not start");
    }

    uint64_t lastShownAt = 0, shownGaps = 0, shownGapsLong = 0;
    uint64_t lastPresentRet = 0; // when the last SDL_RenderPresent returned (what a frame-time graph sees)
    std::vector<double> presentIntervals; // ms between returns, for the perf line
    // Showing a frame in two steps: drawn (renderFrame), then handed to the screen
    // (presentFrame), which with `ahead` happens at the frame's own time, a while after.
    auto renderFrame = [&](DrawJob& j) {
        // (The widened battle picture, from what was grabbed after the frame: made here, beside
        // the next frame's emulation.)
        if (j.battleRender)
        {
            BattleRender(battleWide, j.wide, 0);
            j.battleRender = false;
        }
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        if (j.merged)
        {
            // The graphics card puts the pieces together (gpucompose.h). SSR_CPU_COMPOSE=1
            // uses the compositor of the headless tests instead, for comparing the two.
            if (!cpuCompose)
            {
                if (!gpuCompose) gpuCompose = new GpuCompositor(renderer);
                gpuCompose->Draw(j.scene, j.screens, j.outW, j.outH, cfg.smooth, &j.wide);
                // (ASPECT RATIO: black beside the view.)
                int ax0, ax1;
                MergedViewColumns(j.outW, j.outH, ax0, ax1);
                if (ax0 > 0 || ax1 < j.outW)
                {
                    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
                    const SDL_Rect bars[2] = { { 0, 0, ax0, j.outH }, { ax1, 0, j.outW - ax1, j.outH } };
                    SDL_RenderFillRects(renderer, bars, 2);
                }
                perfMark(3);
            }
            else
            {
                int cw = j.outW, ch = j.outH;
                if (cfg.smooth && j.outH > 768)
                {
                    cw = j.outW * 768 / j.outH;
                    ch = 768;
                }
                MergedCompose(j.scene, j.screens, cw, ch, mergedImage, cfg.smooth, &j.wide);
                MergedBlackBars(mergedImage, cw, ch);
                perfMark(3);
                if (!mergedTex || mergedTexW != cw || mergedTexH != ch)
                {
                    if (mergedTex) SDL_DestroyTexture(mergedTex);
                    mergedTex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, cw, ch);
                    mergedTexW = cw;
                    mergedTexH = ch;
                }
                SDL_SetTextureScaleMode(mergedTex, cfg.smooth ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
                SDL_UpdateTexture(mergedTex, nullptr, mergedImage.data(), cw * 4);
                SDL_RenderCopy(renderer, mergedTex, nullptr, nullptr);
            }
        }
        else
        {
            SDL_UpdateTexture(tex[0], nullptr, j.top, 256 * 4);
            SDL_UpdateTexture(tex[1], nullptr, j.bot, 256 * 4);
            int first = LayoutDrawFirst(layout);
            for (int n = 0; n < 2; n++)
            {
                int i = n == 0 ? first : 1 - first;
                if (j.rects[i].w > 0) SDL_RenderCopy(renderer, tex[i], nullptr, &j.rects[i]);
            }
        }
        if (j.overlayUsed)
        {
            if (!overlayTex || overlayTexW != j.outW || overlayTexH != j.outH)
            {
                if (overlayTex) SDL_DestroyTexture(overlayTex);
                overlayTex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, j.outW, j.outH);
                canvasStale = true;
                SDL_SetTextureBlendMode(overlayTex, SDL_BLENDMODE_BLEND);
                overlayTexW = j.outW;
                overlayTexH = j.outH;
            }
            if (canvas.Dirty())
            {
                const SDL_Rect dr = { canvas.x0d, canvas.y0d, canvas.x1d - canvas.x0d, canvas.y1d - canvas.y0d };
                if (canvasStale) SDL_UpdateTexture(overlayTex, &dr, canvas.px.data() + (size_t)dr.y * j.outW + dr.x, j.outW * 4);
                canvasStale = false;
                SDL_RenderCopy(renderer, overlayTex, &dr, &dr);
            }
        }
        // In a window, screenshots are read back from the renderer: exactly what is shown.
        if (j.wantShot)
        {
            std::vector<uint32_t> back((size_t)j.outW * j.outH);
            if (SDL_RenderReadPixels(renderer, nullptr, SDL_PIXELFORMAT_ARGB8888, back.data(), j.outW * 4) == 0)
            {
                char name[64];
                snprintf(name, sizeof(name), "/window_%06u.png", j.frameNo);
                WritePNG(opt.shotDir + name, back.data(), j.outW, j.outH);
            }
        }
    };
    auto presentFrame = [&](DrawJob& j, bool pace) {
        // (FAST FORWARD: the picture's work besides its frames, from the last picture handed over
        // to this one, before any wait. See ffPictureMs.)
        if (ffPictureTimed && pace && pictureWorkFrom > 0)
        {
            double other = perfNow() - pictureWorkFrom - emuFramesMs - emuBeginMs;
            // (One picture held up by something rare, the save written out, counts for at most
            // twice the measure: what keeps coming back still raises it in a few dozen pictures.)
            if (ffPictureMs > 0) other = std::min(other, ffPictureMs * 2 + 2.0);
            if (other > 0) ffPictureMs = ffPictureMs > 0 ? ffPictureMs * 0.9 + 0.1 * other : other;
        }
        ffPictureTimed = false;
        // The screen is the clock (syncToDisplay). The work of this frame has already been
        // done; wait here, just before the next refresh, and hand the picture over then.
        // Waiting after Present on the DS's 59.8 a second instead is what walked past a
        // 59.94 Hz screen. Present itself then blocks only for the last couple of milliseconds
        // and returns on the refresh, which is when the next frame's work starts.
        if (pace && syncToDisplay && !swapPaced)
        {
            const uint64_t now = SDL_GetPerformanceCounter();
            if (now < nextTick)
            {
                const double left = (double)(nextTick - now) / perfFreq;
                if (left > 0.0008) SleepPrecise(left - 0.0006);
                while (SDL_GetPerformanceCounter() < nextTick) {}
            }
        }
        // At their own times (no vsync): the wait that keeps frames 1/60 s apart comes before
        // handing the picture over, so the pictures leave at even times. (After it, they left
        // when the next frame's drawing was done, and that takes a different time from one
        // frame to the next, the in-between frames' scenes costing more than the others: the
        // frame-time graph of a 144 Hz screen alternated 16.1 and 17.2 ms.)
        if (pace && !syncToDisplay)
        {
            uint64_t now = SDL_GetPerformanceCounter();
            if (now < nextTick)
            {
                // Sleep for most of the wait and spin for the last part of a millisecond.
                // (With the pipeline only the sleep, leaving the core to the widescreen thread.)
                const double left = (double)(nextTick - now) / perfFreq;
                if (pipelined) SleepPrecise(left);
                else
                {
                    if (left > 0.0008) SleepPrecise(left - 0.0006);
                    while (SDL_GetPerformanceCounter() < nextTick) {}
                }
            }
            else
            {
                // Never faster than the DS (59.8 frames a second). A frame that ran late may take
                // up to a quarter of a frame back from the next one, so that frames a little late
                // and a little early in turn still average out to full speed, but a longer stall
                // is not won back.
                const uint64_t carry = (uint64_t)(paceTime * perfFreq / 4);
                if (now - nextTick > carry) nextTick = now - carry;
            }
            nextTick += (uint64_t)(paceTime * ffRefreshes * perfFreq);
            perfMark(4);
        }
        // How evenly the frames are handed to the screen, for the timing lines: gaps between
        // them of more than 17.5 ms (a frame takes 16.7). (Taken before presenting: how long
        // that takes depends on the screen's own refresh.)
        {
            const uint64_t t = SDL_GetPerformanceCounter();
            if (lastShownAt && !j.wantShot)
            {
                shownGaps++;
                if ((double)(t - lastShownAt) / perfFreq > 0.0175) shownGapsLong++;
            }
            lastShownAt = t;
        }
        const double presentFrom = perfNow();
        SDL_RenderPresent(renderer);
        // (The picture's work counted from here: with the screen's refresh as the clock, Present
        // waits for it, which is not work; else Present's own time is.)
        pictureWorkFrom = syncToDisplay ? perfNow() : presentFrom;
        if (perfOn)
        {
            const uint64_t r = SDL_GetPerformanceCounter();
            if (lastPresentRet && !j.wantShot) presentIntervals.push_back((double)(r - lastPresentRet) * 1000.0 / perfFreq);
            lastPresentRet = r;
        }
        perfMark(4);
        // Frames shown in the last whole second, for the FPS counter.
        presented++;
        const uint32_t ms = SDL_GetTicks();
        if (ms - fpsSince >= 1000)
        {
            shownFps = (int)(presented * 1000 / (ms - fpsSince));
            presented = 0;
            fpsSince = ms;
        }

        // (Frames shown a frame later keep their own times: see `ahead`.)
        if (!pace)
        {
            perfMark(5);
            return;
        }
        if (syncToDisplay)
        {
            const uint64_t returned = SDL_GetPerformanceCounter();
            // Present waited for the refresh when this is more than a moment. A present that
            // returns at once must not be treated as a refresh, or the next picture is asked
            // for 2 ms early every frame and the game runs away faster than the screen.
            const double blocked = lastShownAt ? (double)(returned - lastShownAt) / perfFreq : 0;
            // (#211: a driver can accept the swap interval and then ignore it, NVIDIA PRIME offload
            // on X11: every picture comes back at once and the game ran 3.5 times too fast. Twelve
            // in a row and FullDex paces them itself, as when the swap interval is refused.)
            if (swapPaced)
            {
                swapQuick = blocked > 0.0005 ? 0 : swapQuick + 1;
                if (swapQuick >= 12)
                {
                    swapPaced = false;
                    fprintf(stderr, "[display] the driver took the swap interval but does not hold the pictures: FullDex paces them itself\n");
                }
                // (#250: on a variable refresh screen (G-Sync, FreeSync) a refresh lasts as long as the
                // screen waits for a picture, so holding one for 4 of them at 240 Hz took about 100 ms:
                // 9 pictures a second. Held over 1.6 times as long as its refreshes, 30 in a row: one
                // refresh a picture and FullDex paces them itself, as when the swap interval is refused.)
                const double held = refreshPeriod * refreshesPerFrame;
                swapSlow = held > 0 && blocked > held * 1.6 ? swapSlow + 1 : 0;
                if (swapSlow >= 30)
                {
                    swapPaced = false;
                    SDL_GL_SetSwapInterval(1);
                    fprintf(stderr, "[display] the driver holds each picture %.1f ms, not %.1f (a variable refresh screen?): FullDex paces them itself\n",
                            blocked * 1000, held * 1000);
                }
            }
            if (lastRefresh && blocked > 0.0005)
            {
                const double observed = (double)(returned - lastRefresh) / perfFreq;
                const double expected = refreshPeriod * refreshesPerFrame;
                // A missed refresh comes back as about two periods: leave the measure as it is
                // and take the next deadline from the refresh we actually met.
                if (expected > 0 && observed > expected - 0.0015 && observed < expected + 0.0015)
                {
                    refreshPeriod += (observed / refreshesPerFrame - refreshPeriod) * 0.05;
                    if (++refreshSamples == 90)
                        fprintf(stderr, "[display] following the screen at %.3f Hz, %d refresh%s a picture\n",
                            1.0 / refreshPeriod, refreshesPerFrame, refreshesPerFrame == 1 ? "" : "es");
                }
            }
            lastRefresh = returned;
            // 2 ms early when Present itself waits out that last bit, so a late wake still
            // meets this refresh. When Present does not wait, the whole refresh is left.
            double untilNext = refreshPeriod * refreshesPerFrame * ffRefreshes;
            if (blocked > 0.0005) untilNext -= 0.002;
            if (untilNext < 0.002) untilNext = 0.002;
            nextTick = returned + (uint64_t)(untilNext * (double)perfFreq);
            perfMark(5);
            return;
        }
        perfMark(5);
    };
    auto drawFrame = [&](DrawJob& j, bool pace = true) {
        renderFrame(j);
        presentFrame(j, pace);
    };

    // One frame further ahead (`ahead`, with the pipeline; SSR_AHEAD=0 to compare): the emulation
    // may finish up to two frames before they are shown, and they are shown at even times of
    // their own (nextTick) instead of as each frame's emulation ends. A frame that takes
    // longer than 16.7 ms then no longer makes its picture late, as long as the frames around
    // it make up for it. Each frame reaches the screen a frame later. Not with the OpenGL 3D
    // of a PC (GPU3D_GLThread.h), which works on this thread between the emulation's steps.
    // Always on on the Switch (cfg.frameAhead, see where the settings are read); a test run's
    // "set frame_ahead=0" or SSR_AHEAD=0 turns it off for comparing.
    bool aheadAllowed = pipelined && !(getenv("SSR_AHEAD") && getenv("SSR_AHEAD")[0] == '0');
#ifdef SSR_GPU3D
    if (melonDS::GLThreadRenderer::Current) aheadAllowed = false;
#endif
    bool ahead = aheadAllowed && cfg.frameAhead;
    if (ahead) fprintf(stderr, "[pipeline] frames shown one frame later, at even times\n");
    DrawJob aheadJobs[3];
    int aheadHead = 0, aheadCount = 0;
    bool aheadRendered = false; // the oldest waiting picture is drawn, to be handed over at its time
    uint64_t aheadShown = 0, aheadLate = 0; // for the timing lines
    // Shows the oldest waiting picture if its time has come (or `now` regardless).
    auto presentDue = [&](bool now) -> bool {
        if (!aheadCount) return false;
        uint64_t t = SDL_GetPerformanceCounter();
        if (!now && t < nextTick) return false;
        const uint64_t ft = (uint64_t)(paceTime * perfFreq);
        if (t > nextTick + perfFreq / 500) aheadLate++; // (over 2 ms after its time)
        aheadShown++;
        DrawJob& j = aheadJobs[aheadHead];
        if (!aheadRendered)
        {
            j.KeepLater(); // (not yet made when no frame has run since, as while paused)
            renderFrame(j);
        }
        presentFrame(j, false);
        aheadRendered = false;
        j.valid = false;
        aheadHead = (aheadHead + 1) % 3;
        aheadCount--;
        nextTick += ft;
        // (As drawFrame's own pacing: a little lateness is won back, a stall is not.)
        t = SDL_GetPerformanceCounter();
        if (t > nextTick && t - nextTick > ft / 4) nextTick = t - ft / 4;
        return true;
    };
    // Draws the oldest waiting picture ahead of its time, so that only handing it over is left
    // for then (drawing it took 4-8 ms, and frames reached the screen that much unevenly).
    auto renderAhead = [&]() {
        if (!aheadCount || aheadRendered) return;
        DrawJob& j = aheadJobs[aheadHead];
        if (j.keepLater || j.battleRender) return; // (still to be finished once the next frame runs)
        renderFrame(j);
        aheadRendered = true;
    };
    auto secondsToTick = [&]() {
        const uint64_t t = SDL_GetPerformanceCounter();
        return t < nextTick ? (double)(nextTick - t) / perfFreq : 0.0;
    };

    while (running && !Host::StopRequested)
    {
        ffPictureTimed = false; // (frames run with no picture after them: not a picture's measure)
        if (timingFile)
        {
            // (The CSV and summary sample the same cumulative counters independently.)
            const double t = perfNow();
            SsrThreadStats& ts = SsrStats();
            const uint64_t w3 = ts.Wait3DNs.load(), ww = ts.WaitWideNs.load();
            if (timingStarted)
                fprintf(timingFile, "%u,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%d,%d\n", frame, t - perfFrameStart,
                    perfFrame[0], pipelined ? emuMs : perfFrame[1], perfFrame[2], perfFrame[3], perfFrame[4], perfFrame[5],
                    (w3 - timingWait3D) / 1e6, (ww - timingWaitWide) / 1e6, WideLinesNow, timingShot ? 1 : 0);
            timingWait3D = w3;
            timingWaitWide = ww;
            for (double& a : perfFrame) a = 0;
            timingShot = false;
            timingStarted = true;
            if (!perfOn) perfFrameStart = perfT = t;
        }
        if (perfOn)
        {
            double t = perfNow();
            if (t - perfFrameStart > perfWorst) perfWorst = t - perfFrameStart;
            perfFrameStart = perfT = t;
            if (++perfN == 300)
            {
                // Of the emulation's time, how much went on waiting for the DS-resolution 3D
                // thread and for the widescreen drawing; on the Switch also where those
                // threads ran (frames started on cores 1 and 2), the clocks and temperatures.
                SsrThreadStats& ts = SsrStats();
                // Keep cumulative waits intact: the timing CSV and adaptive detail read them too.
                const uint64_t w3 = ts.Wait3DNs.load(), ww = ts.WaitWideNs.load();
                const double w3d = (w3 - perfWait3D) / 1e6 / perfN, wwide = (ww - perfWaitWide) / 1e6 / perfN;
                perfWait3D = w3; perfWaitWide = ww;
                char extra[200];
                snprintf(extra, sizeof(extra), "; waited for 3D %.2f wide %.2f ms (wide lines %d)", w3d, wwide, WideLinesNow);
                std::string tail = extra;
                if (gpuCompose && gpuCompose->WideUploads)
                {
                    snprintf(extra, sizeof(extra), "; of compose, the world picture's upload %.2f ms",
                        gpuCompose->WideUploadMs / perfN);
                    tail += extra;
                    gpuCompose->WideUploadMs = 0;
                    gpuCompose->WideUploads = 0;
                }
                if (gpuCompose && SsrProf::On)
                {
                    snprintf(extra, sizeof(extra), "; of compose, signatures %.2f, the piece under the world %.2f, other pieces %.2f ms (%.1f a frame)",
                        gpuCompose->SignatureMs / perfN, gpuCompose->UnderWorldMs / perfN, gpuCompose->UploadMs / perfN,
                        (double)gpuCompose->Uploads / perfN);
                    tail += extra;
                    gpuCompose->SignatureMs = gpuCompose->UnderWorldMs = gpuCompose->UploadMs = 0;
                    gpuCompose->Uploads = 0;
                }
                if (SsrProf::On)
                {
                    snprintf(extra, sizeof(extra), "; of scene: screens and focus %.2f, layout %.2f, edges %.2f, sound and overlay %.2f, world picture %.2f ms",
                        sceneProf[0] / perfN, sceneProf[1] / perfN, sceneProf[2] / perfN, sceneProf[3] / perfN, sceneProf[4] / perfN);
                    tail += extra;
                    for (double& a : sceneProf) a = 0;
                }
                if (SsrProf::On)
                {
                    static const char* const names[SsrProf::Count] = { "geometry", "2D top", "sound", "DMA", "wide lists",
                        "in-between lists", "3D start", "2D bottom", "3D lines wait", "lists wait", "wide 3D start", "GPU send wait", "ARM9", "ARM7", "timers", "events" };
                    tail += "; of emulate:";
                    for (int i = 0; i < SsrProf::Count; i++)
                    {
                        snprintf(extra, sizeof(extra), " %s %.2f", names[i], SsrProf::Ns[i] / 1e6 / perfN);
                        tail += extra;
                        SsrProf::Ns[i] = 0;
                    }
                }
#ifdef __SWITCH__
                // (wide: on cores 0/1/2; core 0 only with wide_core0, see melonDS/src/SsrThreads.h)
                snprintf(extra, sizeof(extra), "; 3D thread on cores 1/2 %u/%u, wide %u/%u/%u", ts.RenderCore[1].exchange(0),
                    ts.RenderCore[2].exchange(0), ts.WideCore[0].exchange(0), ts.WideCore[1].exchange(0), ts.WideCore[2].exchange(0));
                tail += extra;
#endif
                // With the pipeline, emulate is the emulation thread's time, and compose,
                // present and wait happen alongside it, the main thread then waiting for the
                // emulation the time given at the end.
                if (pipelined)
                {
                    snprintf(extra, sizeof(extra), "; pipeline: waited for the emulation %.2f ms", perfAcc[1] / perfN);
                    tail += extra;
                }
                if (presentIntervals.size() > 10)
                {
                    std::sort(presentIntervals.begin(), presentIntervals.end());
                    double sum = 0, sq = 0;
                    for (double v : presentIntervals) sum += v;
                    const double mean = sum / presentIntervals.size();
                    for (double v : presentIntervals) sq += (v - mean) * (v - mean);
                    snprintf(extra, sizeof(extra), "; present interval mean %.3f sd %.3f p99 %.2f max %.2f ms",
                        mean, std::sqrt(sq / presentIntervals.size()),
                        presentIntervals[presentIntervals.size() * 99 / 100], presentIntervals.back());
                    tail += extra;
                }
                presentIntervals.clear();
                if (shownGaps)
                {
                    snprintf(extra, sizeof(extra), "; shown over 17.5 ms after the last: %llu of %llu",
                        (unsigned long long)shownGapsLong, (unsigned long long)shownGaps);
                    tail += extra;
                    shownGaps = shownGapsLong = 0;
                }
                if (ahead && aheadShown)
                {
                    snprintf(extra, sizeof(extra), "; shown a frame later: %llu of %llu over 2 ms late",
                        (unsigned long long)aheadLate, (unsigned long long)aheadShown);
                    tail += extra;
                    aheadLate = aheadShown = 0;
                }
                if (perfDsFrames > (uint64_t)perfN)
                {
                    // (With what the speed was chosen from: the frame that is shown, the one before it and
                    // each hidden one, the music's copy and the rest of the picture's work, and the refreshes
                    // a picture; for reports of fast forward's smoothness.)
                    snprintf(extra, sizeof(extra), "; fast forward: %.2f DS frames a frame (shown frame %.2f ms, the one before %.2f ms, hidden %.2f ms, music's copy %.2f ms, the picture's other work %.2f ms, %d refresh%s a picture)",
                        (double)perfDsFrames / perfN, ffShownMs, ffDrawnMs, ffHiddenMs, ffMusicMs, ffPictureMs, ffRefreshes, ffRefreshes == 1 ? "" : "es");
                    tail += extra;
                }
                perfDsFrames = 0;
                fprintf(stderr, "[perf] input %.2f  emulate %.2f  scene %.2f  compose %.2f  present %.2f  wait %.2f ms; worst frame %.1f ms%s\n",
                    perfAcc[0] / perfN, (pipelined ? perfEmu : perfAcc[1]) / perfN, perfAcc[2] / perfN, perfAcc[3] / perfN, perfAcc[4] / perfN,
                    perfAcc[5] / perfN, perfWorst, tail.c_str());
                for (double& a : perfAcc) a = 0;
                timingWait3D = timingWaitWide = 0;
                perfEmu = 0;
                perfN = 0;
                perfWorst = 0;
            }
        }
        uint32_t keys = 0;
        bool touching = false;
        int touchX = 0, touchY = 0;
        PauseMenu::Input nav; // the pause menu's buttons pressed this tick
        bool toggleMenu = false;
        bool kbFast = false;
        float curDX = 0, curDY = 0;
        bool curPress = false;
        PadState ps;
        // (Buttons pressed since the last tick, from SDL's events, in PAD_* order: a tap shorter
        // than a tick, which reading the buttons alone misses while a slow menu page is drawn,
        // still counts as pressed for this one.)
        uint32_t padTaps = 0;

        int outW = opt.composeW > 0 ? opt.composeW : 1280, outH = opt.composeH > 0 ? opt.composeH : 720;

        if (!opt.headless)
        {
            SDL_Event ev;
            while (SDL_PollEvent(&ev))
            {
                if (ev.type == SDL_CONTROLLERBUTTONDOWN && ev.cbutton.button < PAD_COUNT)
                {
                    int b = ev.cbutton.button;
#ifdef __SWITCH__
                    // (As ReadPad: SDL's Xbox positions back to the Switch's labels.)
                    static const int labelled[] = { PAD_B, PAD_A, PAD_Y, PAD_X };
                    if (b <= PAD_Y) b = labelled[b];
#endif
                    padTaps |= 1u << b;
                }
                if ((ev.type == SDL_FINGERDOWN || ev.type == SDL_FINGERUP) && !menu.open)
                {
                    const float x = ev.tfinger.x, y = ev.tfinger.y;
                    if (ev.type == SDL_FINGERDOWN && !dexSwipe.down)
                    {
                        dexSwipe.id = ev.tfinger.fingerId;
                        dexSwipe.down = true;
                        dexSwipe.x0 = x;
                        dexSwipe.y0 = y;
                    }
                    else if (ev.type == SDL_FINGERUP && dexSwipe.down && ev.tfinger.fingerId == dexSwipe.id)
                    {
                        dexSwipe.down = false;
                        const float dx = x - dexSwipe.x0, dy = y - dexSwipe.y0;
                        if (std::fabs(dx) >= 0.25f && std::fabs(dx) > 2 * std::fabs(dy))
                        {
                            if (g_dexShown == 1 && dx < 0 && dexSwipe.x0 > 0.5f) dexSwipeKey = KEY_A;
                            else if (g_dexShown == 2 && dx > 0 && dexSwipe.x0 < 0.5f) dexSwipeKey = KEY_B;
                            else dexSwipeKey = -1;
                            if (dexSwipeKey >= 0)
                            {
                                dexSwipeFrames = 6;
                                fprintf(stderr, "[dex] swipe: %s\n", dexSwipeKey == KEY_A ? "open" : "close");
                            }
                        }
                    }
                }
                else if (ev.type == SDL_FINGERUP && ev.tfinger.fingerId == dexSwipe.id) dexSwipe.down = false;
                if (ev.type == SDL_QUIT) running = false;
#ifdef __SWITCH__
                else if (ev.type == SDL_FINGERDOWN || ev.type == SDL_FINGERMOTION || ev.type == SDL_FINGERUP)
                {
                    int ow = 0, oh = 0;
                    SDL_GetRendererOutputSize(renderer, &ow, &oh);
                    const float fx = ev.tfinger.x * ow, fy = ev.tfinger.y * oh;
                    if (ev.type == SDL_FINGERDOWN && !switchFinger)
                    {
                        if (menu.open)
                        {
                            nav.tapX = (int)fx;
                            nav.tapY = (int)fy;
                            continue;
                        }
                        switchFinger = true;
                        switchFingerId = ev.tfinger.fingerId;
                    }
                    if (switchFinger && ev.tfinger.fingerId == switchFingerId)
                    {
                        switchFingerX = fx;
                        switchFingerY = fy;
                        if (ev.type == SDL_FINGERUP)
                        {
                            switchFinger = false;
                            mouseDown = false;
                        }
                    }
                }
#endif
                else if (ev.type == SDL_APP_WILLENTERBACKGROUND || ev.type == SDL_APP_TERMINATING)
                {
                    // A phone may close the app at any time once it is in the background.
                    if (!opt.noSave) FlushSave(opt.save);
                    cfg.Save(opt.config);
                }
                else if (ev.type == SDL_APP_DIDENTERFOREGROUND)
                {
                    // The DS clock only ticks while frames run. Sleep or the app sitting in the
                    // background leaves it behind; putting the host time back is what a real DS
                    // does when it wakes, and what a launch already does (#36).
                    SetClock(*nds, false);
                }
                else if (ev.type == SDL_KEYDOWN && !ev.key.repeat)
                {
                    const SDL_Keycode k = ev.key.keysym.sym;
                    if (k == SDLK_ESCAPE) toggleMenu = true;
                    else if (menu.open)
                    {
                        nav.up |= k == SDLK_UP;
                        nav.down |= k == SDLK_DOWN;
                        nav.left |= k == SDLK_LEFT;
                        nav.right |= k == SDLK_RIGHT;
                        nav.a |= k == SDLK_x;
                        nav.b |= k == SDLK_z;
                        nav.x |= k == SDLK_s;
                        nav.minus |= k == SDLK_BACKSPACE;
                    }
                    else if (k == SDLK_f) focus.manualFlip = !focus.manualFlip;
                }
                else if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST)
                    { mouseDown = false; fastInputFocused = false; }
                else if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED)
                    fastInputFocused = true;
                else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT && menu.open)
                {
                    nav.tapX = ev.button.x;
                    nav.tapY = ev.button.y;
                }
                // (A click lasts at least 4 frames: the game reads its touch screen once a frame.)
                else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT) { mouseDown = true; mouseTapHold = 4; }
                else if (ev.type == SDL_MOUSEBUTTONUP && ev.button.button == SDL_BUTTON_LEFT)
                    mouseDown = false;
                // (Every joystick is announced by SDL_JOYDEVICEADDED, game controllers also
                // by SDL_CONTROLLERDEVICEADDED; Open takes each once.)
                else if (ev.type == SDL_JOYDEVICEADDED || ev.type == SDL_CONTROLLERDEVICEADDED)
                {
                    pads.Open(ev.jdevice.which);
                }
                else if (ev.type == SDL_JOYDEVICEREMOVED && pads.Close(ev.jdevice.which))
                {
                    // Pause rather than leave the game running with nobody at the controls.
                    if (pads.Empty() && !menu.open) toggleMenu = true;
                }
            }
            SDL_GetMouseState(&mouseX, &mouseY);
            SDL_GetRendererOutputSize(renderer, &outW, &outH);
            // SDL mouse positions are window points; layout, cursor and touch use output pixels.
            // Refresh each frame for resize and movement between Retina/external displays.
            int windowW = 0, windowH = 0;
            SDL_GetWindowSize(window, &windowW, &windowH);
            if (outW <= 0 || outH <= 0 || windowW <= 0 || windowH <= 0 ||
                (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED))
            {
                SDL_Delay(16);
                continue;
            }
            mouseX = int(double(mouseX) * outW / windowW);
            mouseY = int(double(mouseY) * outH / windowH);
#if !defined(__SWITCH__) && !defined(SSR_PHONE)
            // Fullscreen still accepts mouse/trackpad touches. Show where they will land,
            // including during a held drag, then clear the pointer after it becomes idle.
            const uint32_t pointerNow = SDL_GetTicks();
            if (pointerHeld) lastPointerUse = pointerNow;
            SDL_ShowCursor(!cfg.fullscreen || (pointerUsed && pointerNow - lastPointerUse < 2500)
                           ? SDL_ENABLE : SDL_DISABLE);
#endif
#ifdef __SWITCH__
            if (switchFinger)
            {
                mouseDown = true;
                mouseX = (int)switchFingerX;
                mouseY = (int)switchFingerY;
            }
#endif
            ps = ReadPad(pads);
            for (int i = 0; i < PAD_COUNT; i++) if (padTaps & (1u << i)) ps.btn[i] = true;
            const Uint8* kb = SDL_GetKeyboardState(nullptr);
            // (Read with the menu open too: the key that closes it must not reach the game until
            // it is let go, as with a controller's buttons.)
            kbKeysHeld = KeyboardKeys();
            if (!menu.open)
            {
                if (!swallowMenuButtons) keys |= kbKeysHeld;
                if (kb[SDL_SCANCODE_J]) curDX -= 1;
                if (kb[SDL_SCANCODE_L]) curDX += 1;
                if (kb[SDL_SCANCODE_I]) curDY -= 1;
                if (kb[SDL_SCANCODE_K]) curDY += 1;
                if (kb[SDL_SCANCODE_SPACE]) curPress = true;
                if (kb[SDL_SCANCODE_LSHIFT]) kbFast = true;
            }
        }

        // A test run (testrun.h) goes by its script alone: buttons pressed meanwhile (or a
        // controller going away, which opens the pause menu) would pause it, and it would
        // never get to its last frame and end.
        if (opt.testRun)
        {
            ps = PadState();
            keys = 0;
            toggleMenu = false;
            mouseDown = false;
        }

        // (A game that is not recompiled: its battle from its functions.)
        const bool fwBattle = funcWatchOn && (funcWatch.Ran(bw2.battle, 2) || funcWatch.Ran(pt.battle, 2));
        const bool mashing = opt.battleMash && (appRunning("Battle") || fwBattle);
        if (mashing && (frame / 12) % 2 == 0)
        {
            // A fights; if that wandered into the in-battle party or bag screen (e.g. by answering
            // Yes to "switch Pokemon?"), B backs out and declines the question that led there.
            // If B does not leave it (the lead fainted), move to the next Pokemon and send it out.
            static uint32_t submenuSeen = 0, submenuSince = 0;
            if (sectionActive("OVY_8") || (pt.on && (funcWatch.Ran(pt.battleBag, 2) || funcWatch.Ran(pt.battleParty, 2))))
            {
                if (!submenuSince || frame - submenuSeen > 24) submenuSince = frame;
                submenuSeen = frame;
            }
            if (submenuSeen == frame && frame - submenuSince > 600)
            {
                static const int cycle[4] = { KEY_B, KEY_RIGHT, KEY_A, KEY_A };
                keys |= 1 << cycle[(frame / 24) % 4];
            }
            else if (submenuSeen && frame - submenuSeen < 240)
                keys |= 1 << KEY_B;
            else if ((frame / 24) % 2 == 0)
                keys |= 1 << KEY_A;
            else
            {
                // Every other press is a touch on one of the left-hand moves (FIGHT in the command
                // menu), so that the first move running out of PP does not stall the battle.
                touching = true;
                touchX = 60;
                touchY = (frame / 48) % 2 ? 115 : 55;
            }
        }
        bool navigating = false;
        if (navState.active && opt.navStopOnBattle && navState.started && appRunning("Battle"))
        {
            printf("nav: battle started at frame %u, stopping\n", frame);
            navState.active = false;
        }
        if (navState.active && !mashing && scriptClock >= opt.navAfter)
        {
            int map, x, z;
            if (playerPos(map, x, z))
            {
                navigating = true;
                if (!navState.started) navState.started = frame;
                if (navState.map != -1 && map != navState.map)
                {
                    // Went through a door: that waypoint is done and the grid is a new one.
                    printf("nav: map %d -> %d at frame %u\n", navState.map, map, frame);
                    if (navState.idx < navState.way.size() &&
                        std::abs(navState.way[navState.idx].first - navState.fromX) +
                        std::abs(navState.way[navState.idx].second - navState.fromZ) <= 2)
                        navState.idx++;
                    navState.blocked.clear();
                    navState.dir = -1;
                    navState.pushDir = -1;
                }
                navState.map = map;
                navState.outdoor = x >= 96 || z >= 96; // interiors have their own small grids
                while (navState.idx < navState.way.size() && navState.way[navState.idx] == std::make_pair(x, z))
                {
                    printf("nav: reached %d,%d at frame %u\n", x, z, frame);
                    navState.pushDir = navState.push[navState.idx];
                    navState.idx++;
                    navState.dir = -1;
                }
                if (navState.pushDir >= 0)
                {
                    static const int pushKeys[4] = { KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT };
                    keys |= 1 << pushKeys[navState.pushDir];
                }
                else if (navState.idx >= navState.way.size() || frame - navState.started > 150000)
                {
                    printf("nav: %s at frame %u, map %d x %d z %d\n",
                        navState.idx >= navState.way.size() ? "done" : "gave up", frame, map, x, z);
                    navState.active = false;
                    navigating = false;
                }
                else
                {
                    if (navState.dir >= 0 && (x != navState.fromX || z != navState.fromZ))
                        navState.dir = -1; // moved
                    else if (navState.dir >= 0 && frame - navState.since > 60)
                    {
                        navState.blocked.insert({ x, z, navState.dir });
                        navState.dir = -1;
                    }
                    if (navState.dir < 0)
                    {
                        auto [tx, tz] = navState.way[navState.idx];
                        navState.dir = navStep(x, z, tx, tz);
                        if (navState.dir < 0)
                        {
                            navState.blocked.clear();
                            navState.dir = navStep(x, z, tx, tz);
                        }
                        navState.fromX = x;
                        navState.fromZ = z;
                        navState.since = frame;
                    }
                    static const int navKeys[4] = { KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT };
                    if (navState.dir >= 0)
                    {
                        keys |= 1 << navKeys[navState.dir];
                        navState.lastDir = navState.dir;
                    }
                    else if (navState.lastDir >= 0)
                        keys |= 1 << navKeys[navState.lastDir]; // side doors open by walking on into them
                    // With no route (e.g. mid-warp, the target is on the next map) just wait.
                    // Dismiss anything that stops the walk (signs, people talking).
                    if (frame - navState.since > 24 && (frame / 6) % 2 == 0) keys |= 1 << KEY_B;
                }
            }
        }
        const bool holdScript = mashing || navigating;
        for (const ScriptEvent& ev : script)
        {
            if (holdScript) break;
            if (scriptClock < ev.start || scriptClock > ev.end) continue;
            keys |= ev.keys;
            if (ev.touch)
            {
                touching = true;
                touchX = ev.tx;
                touchY = ev.ty;
            }


            for (int i = 0; i < PAD_COUNT; i++)
                if (ev.padButtons & (1u << i)) ps.btn[i] = true;
            if (ev.lx != 0) ps.lx = ev.lx;
            if (ev.ly != 0) ps.ly = ev.ly;
            if (ev.rx != 0) ps.rx = ev.rx;
            if (ev.ry != 0) ps.ry = ev.ry;
            if (ev.lt != 0) ps.lt = ev.lt;
            if (ev.rt != 0) ps.rt = ev.rt;
        }

        // + opens the pause menu, and closes it: not with L, R and - held too, the games' own soft reset
        // (L + R + START + SELECT), which then goes to the game.
        auto pressed = [&](int b) { return ps.btn[b] && !prevPad.btn[b]; };
        softResetHeld = ps.btn[PAD_LB] && ps.btn[PAD_RB] && ps.btn[PAD_BACK];
        if (ps.btn[PAD_START] && !prevMenuStart && !softResetHeld) toggleMenu = true;
        prevMenuStart = ps.btn[PAD_START];
        {
            // The menu's directions: once as pressed, then again and again while held (after 24 frames,
            // every 4).
            const bool now4[4] = { ps.btn[PAD_UP] || ps.ly < -0.5f, ps.btn[PAD_DOWN] || ps.ly > 0.5f,
                                   ps.btn[PAD_LEFT] || ps.lx < -0.5f, ps.btn[PAD_RIGHT] || ps.lx > 0.5f };
            bool* was4[4] = { &heldNav.up, &heldNav.down, &heldNav.left, &heldNav.right };
            bool* nav4[4] = { &nav.up, &nav.down, &nav.left, &nav.right };
            static int held[4] = {};
            for (int i = 0; i < 4; i++)
            {
                held[i] = now4[i] && *was4[i] ? held[i] + 1 : 0;
                if (menu.open && now4[i] && (!*was4[i] || (held[i] >= 24 && held[i] % 4 == 0))) *nav4[i] = true;
                *was4[i] = now4[i];
            }
        }
        if (menu.open)
        {
            nav.a |= pressed(PAD_A);
            nav.b |= pressed(PAD_B);
            nav.x |= pressed(PAD_X);
            nav.minus |= pressed(PAD_BACK);
            nav.plus |= toggleMenu;
        }
        menu.fps60 = cfg.fps60;
        menu.lines = cfg.wideLines;
        menu.raOn = cfg.ra.on;
        menu.wideMapNote = bw2map.Supported();
        if (toggleMenu && !menu.open) menu.Open();
        else if (menu.open)
        {
            const PauseMenu::Action action = menu.Update(nav, canvas);
            switch (action)
            {
            case PauseMenu::Action::Close:
                menu.Close();
                swallowMenuButtons = true;
                break;
            case PauseMenu::Action::Fps:
                cfg.fps60 = menu.fps60 = !cfg.fps60;
                nds->GPU.GPU3D.InterpolationEnabled = cfg.fps60;
                cfg.Save(opt.config);
                break;
            case PauseMenu::Action::SharperRes:
            case PauseMenu::Action::SofterRes:
                cfg.StepResolution(action == PauseMenu::Action::SharperRes ? 1 : -1);
                menu.lines = cfg.wideLines;
                cfg.Save(opt.config);
                break;
            case PauseMenu::Action::AchievementsOn:
                Achievements::SetOn(!cfg.ra.on);
                menu.raOn = cfg.ra.on;
                cfg.Save(opt.config);
                break;
            case PauseMenu::Action::LogIn:
                Achievements::Login(menu.user, menu.typed);
                menu.Forget();
                break;
            case PauseMenu::Action::LogOut:
                Achievements::Logout();
                break;
            case PauseMenu::Action::RomList:
#ifdef __SWITCH__
                // (The program starts again for the list once this one has saved and closed.)
                SwitchPlatform::BackToList();
#endif
                running = false;
                break;
            case PauseMenu::Action::None: break;
            }
        }
        bool anyHeld = false;
        for (int i = 0; i < PAD_COUNT; i++) anyHeld |= ps.btn[i];
        anyHeld |= kbKeysHeld != 0;
        if (swallowMenuButtons && !anyHeld) swallowMenuButtons = false;

        // RETROACHIEVEMENTS: the server's answers and what it has to say (one message at a time),
        Achievements::Pump(menu.open);
        {
            std::string m;
            if (frame >= toastUntil && Achievements::PopMessage(m)) say(m);
        }
        const bool fastRequested = (kbFast || ps.rt > 0.5f) && fastInputFocused && !swallowMenuButtons;
        const bool paused = menu.open;
        SmButtons::S().clock = frame;
        SmButtons::S().on = false;
        int speed = 1;
        bool ffTapSlow = false; // (fast forward held, at normal speed for a direction's first quarter second: below)
        ffRefreshes = 1;
        if (!paused && !swallowMenuButtons)
        {
            PadState toGame = ps;
            if (!softResetHeld) toGame.btn[PAD_START] = false; // (+ is the menu's, but for the soft reset)
            keys |= PadKeys(toGame, true);
            // Only presses made while the command strip is up count; anything done in the bag or
            // party screens must not move it afterwards, and its next showing starts from the ROM.
            const bool stripUp = singleScreenFlag && (singleScreenFlag[1] == 1 || singleScreenFlag[1] == 2);
            if (!stripUp) { stripNav.clear(); stripPubSel = -1; }
            // The right stick moves a touch cursor, ZL touches and a click of the stick swaps the screens:
            // docked there is no touch screen, and some of the games' questions take only a touch.
            {
                if (pressed(PAD_RS)) focus.manualFlip = !focus.manualFlip;
                if (fabsf(ps.rx) > 0.2f) curDX += ps.rx;
                if (fabsf(ps.ry) > 0.2f) curDY += ps.ry;
                if (ps.lt > 0.3f) curPress = true;
            }
        }
#ifdef __SWITCH__
        // (#227: a faster processor while fast forward is on; with CPU BOOST (cpu_boost=1, the
        // default) all the time a game runs, for HeartGold's cities and the like: a frame there took
        // 22 ms at the standard 1020 MHz. Back to the standard speed in the pause menu.)
        SwitchPlatform::FastClock(!paused && (fastRequested || cfg.cpuBoost));
        {
            static int clockCheck = 0;
            if (!paused && cfg.cpuBoost && ++clockCheck >= 600) { clockCheck = 0; SwitchPlatform::FastClockCheck(); }
        }
#endif
        // Fast forward (4x) while the right trigger (ZR on the Switch) or Left Shift is held, or
        // locked on from the menu.
        // Fast forward runs several frames at once and shows the last, up to 4. As many as fit
        // in about 33 ms by the last time's measure (ffFrameMs): where the emulation itself is
        // the limit (the Switch, 10 ms or more a frame) running 4 at once is no faster than 3, it
        // only shows fewer of them.
        if (!paused && fastRequested)
        {
            speed = ffFrameMs > 0 && !opt.headless ? std::clamp((int)(33.3 / ffFrameMs), 2, cfg.fastSpeed) : cfg.fastSpeed; // (tests: always 4)
            // Where two frames or more fit in one refresh of the screen with the picture's own
            // work (about 3 ms), and that is no slower than the above over two refreshes, that
            // many: a picture every refresh. (A Pixel 9 Pro at 4x ran four frames in a little
            // under or over two refreshes by turns: 33 to 48 pictures a second, unevenly.) The
            // number in use is kept until it clearly no longer fits, or one more clearly does,
            // so that it does not flicker between two.
            static int oneRefresh = 0;
            if (ffShownMs > 0 && ffDrawnMs > 0 && !opt.headless)
            {
                // (Besides the frames: the picture's own work, as measured where it is done on the
                // same thread, ffPictureMs, with the music's copy in it; else about 3 ms beside the
                // music's copy, which is on the frames' thread. A millisecond more to spare there
                // too had two frames a picture, which fitted, taken for too many by turns: a
                // picture every refresh and every second refresh, back and forth.)
                const double other = pipelined ? 3.0 + ffMusicMs : std::max(3.0, ffPictureMs);
                const double paceMs = paceTime * 1000;
                // (The frames of n: the shown one, the one before, and n - 2 that draw nothing, as
                // last measured; none measured yet, as the one before.)
                const double hidden = ffHiddenMs > 0 ? ffHiddenMs : ffDrawnMs;
                auto framesMs = [&](int n) { return ffShownMs + ffDrawnMs + (n - 2) * hidden; };
                // (On one thread, the picture's work and its frames together within the refresh:
                // a little over is a late picture there, so the number is kept only while it
                // fits, and taken up with a tenth of the whole to spare. Queued ahead (the
                // pipeline), the frames within what the picture's work leaves, kept while a
                // little over: the frames around make it up.)
                auto fits = [&](int n, double slack) {
                    return n >= 2 && n <= cfg.fastSpeed &&
                        (pipelined ? framesMs(n) * slack <= paceMs - other : (framesMs(n) + other) * slack <= paceMs);
                };
                if (!fits(oneRefresh, pipelined ? 0.95 : 1.0)) oneRefresh = 0;
                for (int n = cfg.fastSpeed; n > oneRefresh && n >= 2; n--)
                    if (fits(n, 1.1)) { oneRefresh = n; break; }
                // (A picture every refresh wherever two frames or more fit in one, whatever the speed
                // set; a whole number of refreshes apart only where not even two fit. Fewer pictures
                // of more frames each, 8x on a Steam Deck, which cannot run eight frames a refresh,
                // was far choppier than 4x. Phones and the Switch too: they kept the older rule, a
                // picture every refresh only within half the speed set, and stuttered the same way.)
                if (oneRefresh >= 2) speed = oneRefresh;
                // Otherwise the pictures are shown a whole number of refreshes apart, as many as
                // their frames take. Shown as each was ready, pictures 25 ms apart reached a
                // 60 Hz screen 17 and 33 ms apart by turns, which is the judder in the
                // fast forward report. (Kept as the number in use, as above.)
                static int refreshes = 1;
                if (speed != oneRefresh)
                {
                    const double need = (framesMs(speed) + other) / paceMs;
                    if (need > refreshes) refreshes = (int)std::ceil(need);
                    else if (need * 1.1 < refreshes - 1) refreshes = std::max(1, (int)std::ceil(need * 1.1));
                    ffRefreshes = refreshes = std::clamp(refreshes, 1, 4);
                }
                else refreshes = 1;
            }
        }
        // Fast forward where the game's 3D runs at 30 pictures a second (the gen 4 overworld: a
        // new 3D frame every second display frame): an odd number of frames a picture (3x, as
        // the measure above often chose) showed the world 1 and 2 frames on by turns, a judder
        // that looked like 30 fps (GitHub #178). There it runs an even number (3 becomes 2).
        // Told by the 3D frames' spacing: always an even number of display frames apart.
        {
            static uint64_t lastFlush = 0;
            static int evenRun = 0, still = 0;
            const uint64_t lf = nds->GPU.GPU3D.LastFlushVBlank;
            if (lf == lastFlush) { if (++still >= 4) evenRun = 0; }
            else
            {
                const uint64_t d = lf - lastFlush;
                still = 0;
                evenRun = (d % 2 == 0) ? std::min(evenRun + 1, 100) : 0;
                lastFlush = lf;
            }
            static bool told = false;
            if (speed > 2 && (speed & 1) && evenRun >= 4)
            {
                speed--;
                if (!told) { told = true; fprintf(stderr, "[ff] the 3D runs at half rate: fast forward in even steps (%d)\n", speed); }
            }
        }
        // A direction just pressed runs at normal speed for its first quarter of a second. The
        // games repeat a held direction in menus after a few frames: at 4x a quick tap lasted
        // long enough to move the cursor two or three times (shops, the elevator, the Bag).
        // A tap now moves it once; held longer (walking, scrolling), fast forward carries on.
        {
            constexpr uint32_t dirMask = (1u << KEY_RIGHT) | (1u << KEY_LEFT) | (1u << KEY_UP) | (1u << KEY_DOWN);
            static uint32_t prevDirs = 0, dirSince = 0;
            const uint32_t dirs = keys & dirMask;
            // (Headless tests run as fast as they can: there, a frame counts as 1/60 s.)
            const uint32_t now = opt.headless ? (uint32_t)(frame * 50 / 3) : SDL_GetTicks();
            if (dirs & ~prevDirs) dirSince = now;
            prevDirs = dirs;
            // (Walking in the overworld with nothing open: the games do not repeat a direction there,
            // so fast forward stays on. Menus, text boxes, battles and games without field detection keep the rule.)
            // Games without that detection (Black 2, White 2, White, other languages) go by the
            // field map running with no application on the touch screen: before, every direction
            // pressed there dropped to normal speed for a quarter second while walking (#156).
            const bool freeWalk = lastFieldForSpeed;
            // (FAST FORWARD turned on in the menu stays on whatever is pressed (#111): the quarter second is for
            // fast forward held on its button, where a quick tap in a menu would otherwise move two or three places.)
            if (speed > 1 && dirs && !freeWalk && now - dirSince < 250) { speed = 1; ffTapSlow = true; }
            if (speed == 1) ffRefreshes = 1;
        }
        prevPad = ps;

        // A decompilation build with SINGLE_SCREEN puts everything on the engine of the touch
        // screen. It carries a tag, searched for in main memory once the game has unpacked itself,
        // and a flag next to it that the game sets while a scene needs both screens (the intro).
        if (!singleScreenRom && !opt.layoutGiven && frame % 30 == 15 && frame < 1800)
        {
            static const char tag[] = "SSRECOMP-SINGLE-SCREEN-1";
            const uint8_t* ram = nds->MainRAM;
            const uint8_t* end = ram + nds->MainRAMMask + 1;
            const uint8_t* hit = std::search(ram, end, tag, tag + sizeof(tag) - 1);
            if (hit != end)
            {
                singleScreenRom = true;
                singleScreenFlag = hit + 32; // the build info struct: 32 bytes of tag, then the flag
                preSingleLayout = layout.mode;
                fprintf(stderr, "single-screen build detected\n");
            }
        }
        // The ROM says per scene whether it wants both screens (the intro movie).
        if (singleScreenRom && !opt.layoutGiven)
            layout.mode = *singleScreenFlag ? preSingleLayout : LayoutMode::Merged;
        SDL_Rect rects[2];
        Layout effectiveLayout = layout;
        auto placeScreens = [&]() {
            LayoutRects(effectiveLayout, outW, outH, rects);
        };
        placeScreens();
        const bool merged = effectiveLayout.mode == LayoutMode::Merged;
        {
            static const float aspectValue[] = { 0.0f, 16.0f / 9, 16.0f / 10, 3.0f / 2, 4.0f / 3 };
            g_mergedAspect = aspectValue[std::clamp(cfg.aspect, 0, 4)];
        }
        const MergedView view = MergedMakeView(outW, outH);
        // A single-screen build's visible screen is the touch screen: touches land on it directly.
        auto touchAt = [&](float bx, float by, int& tx, int& ty) {
            if (!singleView()) return MergedTouch(scene, bx, by, tx, ty);
            if (bx < 0 || bx >= 256 || by < 0 || by >= 192) return false;
            tx = (int)bx;
            ty = (int)by;
            return true;
        };
        // Widescreen 3D: on while the overworld is running in the merged view on a wide
        // output. It is drawn at the size of the picture, up to 1440 lines.
        static int wideFrames = 0;
        {
            int ww = opt.headless && opt.composeW ? opt.composeW : outW, wh = opt.headless && opt.composeH ? opt.composeH : outH;
            // Drawing it costs time in proportion to its size; cfg.wideLines caps its height
            // and the result is enlarged to the picture. Where it cannot keep up (drawn by the
            // processor: the
            // emulation waited for it more than 1.5 ms in each of the last 3 frames: a move's
            // animation full of see-through effects), fewer lines for a while, down to 192, a
            // fifth fewer each time; back up a tenth at a time after 2 seconds without waiting.
            // LOWER DETAIL WHEN BUSY in the menu (busy_detail) turns this on.
            // (Not in the tests without a window, whose pictures must not depend on timing.)
            static int adaptLines = 0, slowFrames = 0, calmFrames = 0;
            static uint64_t lastWideNs = 0;
            if (!adaptLines || adaptLines > cfg.wideLines) adaptLines = cfg.wideLines;
            if (!cfg.autoDetail) adaptLines = cfg.wideLines; // (LOWER DETAIL WHEN BUSY off)
#ifdef SSR_DEKO3D
            else if (!opt.headless && melonDS::WideGpuCurrent)
            {
                // Drawn by the graphics chip, which shares its time with SDL's drawing of each
                // frame: the measure is its own time on the widescreen pictures per frame, over
                // the last 30 frames (a game drawing its world every other frame needs half). In
                // a battle (its world drawn every frame) a 720-line picture took 15 ms of the
                // 16.7, and the frames ran at 17-18 ms; over 11 ms a frame, a tenth fewer lines,
                // down to 360; back up a tenth at a time while the picture would still take
                // under 9.5 ms a frame, after 2 seconds.
                static uint64_t lastBusy = 0, window = 0;
                static int windowFrames = 0;
                const uint64_t busy = melonDS::WideGpuBusyNs.load();
                window += busy >= lastBusy ? busy - lastBusy : 0;
                lastBusy = busy;
                // (Fast forward has a fixed lower detail, below; its frames say nothing of
                // normal play.)
                if (speed > 1) window = windowFrames = 0;
                else if (++windowFrames >= 30)
                {
                    const double perFrame = window / 1e6 / windowFrames;
                    window = 0;
                    windowFrames = 0;
                    const int floorLines = std::min(360, cfg.wideLines);
                    if (perFrame > 11.0 && adaptLines > floorLines)
                    {
                        adaptLines = std::max(floorLines, adaptLines * 9 / 10);
                        calmFrames = 0;
                    }
                    else if (adaptLines < cfg.wideLines && (calmFrames += 30) >= 120)
                    {
                        const int up = std::min(cfg.wideLines, adaptLines + std::max(8, cfg.wideLines / 10));
                        const double scale = (double)up / adaptLines;
                        if (perFrame * scale * scale < 9.5) adaptLines = up;
                        calmFrames = 0;
                    }
                }
            }
#endif
            else if (!opt.headless)
            {
                const uint64_t ns = SsrStats().WaitWideNs.load();
                const uint64_t waited = ns >= lastWideNs ? ns - lastWideNs : ns;
                lastWideNs = ns;
                if (speed > 1) {} // (fast forward: see above)
                else if (waited > 1500000)
                {
                    calmFrames = 0;
                    if (++slowFrames >= 3 && adaptLines > 192)
                    {
                        adaptLines = std::max(192, adaptLines * 4 / 5);
                        slowFrames = 0;
                    }
                }
                else
                {
                    slowFrames = 0;
                    if (waited < 300000 && ++calmFrames >= 120 && adaptLines < cfg.wideLines)
                    {
                        adaptLines = std::min(cfg.wideLines, adaptLines + std::max(8, cfg.wideLines / 10));
                        calmFrames = 0;
                    }
                }
            }
            // (What LOWER RES WHEN BUSY asks for, kept to a few sizes and slow to come back up: it went up a tenth after
            // 2 calm seconds and down again a moment later, a new size about once a second, and each size change makes
            // the graphics chip wait and its pictures' memory be made again: stutter on the Switch, and #257's crash
            // after ten minutes. Down at once; up only after the wait, which doubles each time it has to come down
            // again within 10 seconds of going up (2, 4, 8 ... 30 seconds), back to 2 after a minute at full detail.)
            {
                static int levelLines = 0, upFrames = 0, upWait = 120;
                static uint32_t wentUp = 0, atFull = 0;
                const int full = cfg.wideLines;
                auto snap = [&](int lines) {
                    for (const int pct : { 100, 80, 64, 50 })
                    {
                        const int l = std::max(192, full * pct / 100 / 8 * 8);
                        if (l <= lines) return l;
                    }
                    return std::max(192, std::min(lines, full));
                };
                const int want = snap(std::min(adaptLines, full));
                if (!levelLines || levelLines > full || !cfg.autoDetail) levelLines = std::min(adaptLines, full);
                else if (want < levelLines)
                {
                    if (frame - wentUp < 600) upWait = std::min(1800, upWait * 2);
                    levelLines = want;
                    upFrames = 0;
                }
                else if (want > levelLines)
                {
                    if (++upFrames >= upWait) { levelLines = want; upFrames = 0; wentUp = frame; }
                }
                else upFrames = 0;
                if (levelLines >= full) { if (++atFull >= 3600) upWait = 120; } else atFull = 0;
                WideLinesNow = levelLines;
            }
            // While fast forwarding, at most 360 lines (not in the tests without a window) with
            // FAST FORWARD LOW RES on: it shows one frame in several, and the detail comes
            // straight back when it stops.
            if (speed > 1 && !opt.headless && cfg.ffLowRes) WideLinesNow = std::min(WideLinesNow, 360);
            if (wh > WideLinesNow)
            {
                ww = ww * WideLinesNow / wh;
                wh = WideLinesNow;
            }
            // Black 2: the renderer keeps going for 5 seconds after a wide layout and through a
            // whole battle (its party and Bag pages are not wide), so that coming back to the
            // world or the arena shows it straight away instead of a few frames with bars.
            static uint32_t lastWideScene = 0;
            // (And through the menus opened from the X menu, the Bag and the party and the like,
            // which can be up for longer: going back from them to the X menu showed the
            // overworld at 4:3 for a few frames while the renderer started again. It draws
            // nothing meanwhile, the world being paused.)
            static const char* const keepNames[] = { "bag", "party", "pokedex", "pokedex-cover", "pokedex-list", "trainer-card", "options",
                "summary", "town-map", "start-menu" };
            const bool fromMenu = std::any_of(std::begin(keepNames), std::end(keepNames), [&](const char* n) { return !strcmp(scene.name, n); });
            if (funcWatchOn && (scene.wide || (fromMenu && lastWideScene && frame - lastWideScene < 300))) lastWideScene = frame;
            const bool bw2KeepWide = funcWatchOn && (scene.wide || (lastWideScene && frame - lastWideScene < 300) ||
                funcWatch.Ran(bw2.battle, 2) || funcWatch.Ran(pt.battle, 2));
            const bool wantWide = merged && cfg.wide && !opt.noWide && !opt.lockstep && view.width > 256.5f && (funcWatchOn ? bw2KeepWide :
                (fieldActive() || menuReturn > 0 || scene.edgeFill || (singleView() && singleFieldFrame && rc_current_frame() - singleFieldFrame < 20)));
            melonDS::Wide.Owner = wantWide ? &nds->GPU.GPU3D : nullptr;
            melonDS::Wide.ViewWidth = view.width;
            // (Only the Black games' views need polygons continued to the edges: see WideState.)
            melonDS::Wide.ExtendEdges = funcWatchOn && !pt.on;
            melonDS::Wide.Width = ww;
            melonDS::Wide.Height = wh;
            wideFrames = wantWide ? wideFrames + 1 : 0;
        }
        // Filled in after the frame has run: the renderer hands over its picture then.
        WideImage wideImage;
        bool battleRenderLater = false; // see BattleGrab
        auto takeWideImageNow = [&]() {
            wideImage = WideImage();
            battleRenderLater = false;
            // A battle on a wide view: the screen widened (battlewide.h) instead of the bars.
            if (scene.edgeFill && cfg.wide && !opt.noWide)
            {
                WideImage world;
                if (wideFrames > 3 && melonDS::Wide.Front)
                {
                    world.pixels = melonDS::Wide.Front;
                    world.w = melonDS::Wide.FrontW;
                    world.h = melonDS::Wide.FrontH;
                    world.serial = melonDS::Wide.FrontSerial;
                }
                const float vw = MergedMakeView(outW, outH).width;
                const int tu = topUnitOf();
                const ScreenImage topImage = { nds->GPU.Framebuffer[nds->GPU.FrontBuffer][singleView() ? 1 : 0].get(),
                    static_cast<GPU2D::SoftRenderer&>(nds->GPU.GetRenderer2D()).LayerFlags[tu] };
                const int extend = (int)std::ceil((vw - 256) / 2);
                if (vw >= 300 && pipelined && BattleSplit(battleWide, 0))
                {
                    if (BattleGrab(battleWide, *nds, topImage, extend, &world, vw, tu, 0))
                    {
                        scene.wide = true;
                        battleRenderLater = true;
                        return;
                    }
                }
                else if (vw >= 300 && battleWide.Build(*nds, topImage, extend, &world, vw, wideImage, tu))
                {
                    scene.wide = true;
                    return;
                }
            }
            else
                battleWide.Reset();
            // (Not while the screen shows no 3D at all: its display off, or the 3D layer not
            // shown. Black 2 has that for a frame between CONTINUE and the season's screen, with
            // the world already drawn: it flashed up for that frame.)
            // (The 3D is always engine A's.)
            const u32 dispA = nds->GPU.GPU2D_A.DispCnt;
            const bool show3D = ((dispA >> 16) & 3) == 1 && (dispA & (1 << 8)) && (dispA & (1 << 3));
            // (Its fades are engine A's too: the unit drawing the 3D, also where a game shows it
            // on the bottom screen, as Platinum's Underground does.)
            const auto& wideUnit = nds->GPU.GPU2D_A;
            // (But while the screen is wholly white or black, the picture is kept: the fade below
            // covers it entirely, and the sides then match. SoulSilver turns the 3D layer off
            // while a cave's map loads behind the white of its warp, which showed black bars.)
            const int wideBright = (wideUnit.MasterBrightness >> 14) & 3;
            const bool fullFade = (wideBright == 1 || wideBright == 2) && (wideUnit.MasterBrightness & 0x1F) >= 16;
            if (wideFrames > 3 && melonDS::Wide.Front && (show3D || fullFade))
            {
                wideImage.pixels = melonDS::Wide.Front;
                wideImage.w = melonDS::Wide.FrontW;
                wideImage.h = melonDS::Wide.FrontH;
                wideImage.serial = melonDS::Wide.FrontSerial;
                // Fades: the game darkens or whitens its screen with the master brightness
                // register, or with a brightness effect on the 3D layer.
                const auto& unit = wideUnit;
                int mode = (unit.MasterBrightness >> 14) & 3, f = std::min(16, unit.MasterBrightness & 0x1F);
                if ((mode != 1 && mode != 2) || !f)
                {
                    int effect = (unit.BlendCnt >> 6) & 3;
                    if ((unit.BlendCnt & 1) && effect >= 2)
                    {
                        mode = effect == 2 ? 1 : 2;
                        f = std::min<int>(16, unit.EVY);
                    }
                    else
                        mode = 0;
                }
                wideImage.fadeMode = mode;
                wideImage.fade = f;
            }
            if (opt.logSections)
            {
                // Where the widescreen picture comes and goes, and why.
                static int last = -1;
                int now = (wideImage.pixels ? 1 : 0) | (scene.wide ? 2 : 0) | (melonDS::Wide.Owner ? 4 : 0);
                if (now != last)
                    fprintf(stderr, "[wide] frame %u: picture %d, scene %s wide %d, renderer on %d, fade %d/%d\n", frame,
                        now & 1, scene.name, (now >> 1) & 1, (now >> 2) & 1, wideImage.fadeMode, wideImage.fade);
                last = now;
            }
        };
        // (Black and White's Fly and the like: a still picture of the world covers the top screen while the 3D
        // world stops. Beside it, the world as it last was in the wide view, rather than bars, when the picture is
        // of it: see MergedHeldWorld.)
        auto takeWideImage = [&]() {
            takeWideImageNow();
            static std::vector<uint32_t> heldWorldPx;
            static WideImage heldWorld;
            static int heldCount = 0;
            static uint32_t heldFrame = 0, narrowFrame = 0;
            auto drawnAtEdges = [&]() {
                int n = 0;
                for (int y = 0; y < wideImage.h; y += 8)
                {
                    const uint32_t* row = wideImage.pixels + (size_t)y * wideImage.w;
                    n += (row[0] >> 24) && (row[wideImage.w - 1] >> 24);
                }
                return n * 8 * 2 > wideImage.h;
            };
            if (scene.wide && !scene.narrow && wideImage.pixels && !wideImage.placed && wideImage.w > 0 && wideImage.h > 0)
            {
                if (heldFrame != frame && drawnAtEdges())
                {
                    heldWorldPx.assign(wideImage.pixels, wideImage.pixels + (size_t)wideImage.w * wideImage.h);
                    heldWorld = wideImage;
                    heldWorld.pixels = heldWorldPx.data();
                    heldFrame = frame;
                }
            }
            else if (!scene.wide) heldWorld = WideImage();
            if (scene.wide && scene.narrow && heldWorld.pixels)
            {
                if (frame - narrowFrame > 1) heldCount++;
                narrowFrame = frame;
                const int mode = wideImage.fadeMode, f = wideImage.fade;
                wideImage = heldWorld;
                wideImage.fadeMode = mode;
                wideImage.fade = f;
                wideImage.held = heldCount;
            }
        };
        if (!paused)
        {
            static bool wasMouseDown = false;
            const bool mouseNow = mouseDown || mouseTapHold > 0;
            if (mouseTapHold > 0) mouseTapHold--;
            if (!opt.headless && mouseNow)
            {
                if (merged)
                {
                    float bx = (mouseX - view.originX) / view.unit, by = (mouseY - view.originY) / view.unit;
                    // (The Running Shoes button drawn beside SoulSilver's X menu: see shoesStep.)
                    if (shoesRect[2] > 0 && bx >= shoesRect[0] && bx < shoesRect[0] + shoesRect[2] && by >= shoesRect[1] &&
                        by < shoesRect[1] + shoesRect[3])
                    {
                        if (!wasMouseDown && shoesStep == 0) { shoesStep = 1; shoesStepAt = frame; }
                    }
                    else if (touchAt(bx, by, touchX, touchY)) touching = true;
                    // (Each press in game.log: where it was and what it touched, for reports of
                    // touches that did nothing.)
                    if (!wasMouseDown)
                        fprintf(stderr, "[touch] %d,%d: picture %.0f,%.0f, scene %s: %s %d,%d\n", mouseX, mouseY, bx, by,
                                scene.name, touching ? "touch screen" : "nothing", touching ? touchX : -1, touching ? touchY : -1);
                }
                else if (LayoutTouch(layout, rects, mouseX, mouseY, touchX, touchY)) touching = true;
            }
            wasMouseDown = !opt.headless && mouseNow;
            if (curDX != 0 || curDY != 0 || curPress)
            {
                // Faster with a fuller stick deflection, for both precision and reach.
                float mag = sqrtf(curDX * curDX + curDY * curDY);
                float step = 1.0f + 3.5f * mag;
                cursorX += curDX * step;
                cursorY += curDY * step;
                // In the merged view the cursor can also reach pieces drawn beside the 4:3 area.
                float margin = merged ? (view.width - 256) / 2 : 0;
                if (cursorX < -margin) cursorX = -margin;
                if (cursorX > 255 + margin) cursorX = 255 + margin;
                if (cursorY < 0) cursorY = 0;
                if (cursorY > 191) cursorY = 191;
                cursorShownUntil = frame + 180;
            }
            if (curPress && !touching)
            {
                if (!merged)
                {
                    touching = true;
                    touchX = (int)cursorX;
                    touchY = (int)cursorY;
                }
                else if (touchAt(cursorX, cursorY, touchX, touchY)) touching = true;
            }
        }

        // BATTLE BUTTONS: SUN AND MOON's command buttons (sm_buttons.h), in any DS game: the arrows
        // move the white outline as the buttons are laid out and A touches the chosen one's game
        // button (a key held from before they came up does not count); the arrows and A do not
        // reach the game while they are up.
        {
            static uint32_t prevSmKeys = 0;
            static bool smWasShown = false;
            static int smTouch = 0, smX = 0, smY = 0;
            SmButtons::State& sm = SmButtons::S();
            if (!paused && merged && SmButtons::Shown())
            {
                if (!smWasShown) { prevSmKeys = keys; sm.sel = SmButtons::FIGHT; smWasShown = true; }
                const uint32_t edge = keys & ~prevSmKeys;
                prevSmKeys = keys;
                const int keyOf[4] = { KEY_LEFT, KEY_RIGHT, KEY_UP, KEY_DOWN };
                for (int k = 0; k < 4; k++)
                    if (edge & (1u << keyOf[k])) sm.sel = SmButtons::Move(sm.sel, k);
                if (edge & (1u << KEY_A))
                {
                    smTouch = 4;
                    smX = sm.touch[sm.sel][0];
                    smY = sm.touch[sm.sel][1];
                }
                keys &= ~((1u << KEY_LEFT) | (1u << KEY_RIGHT) | (1u << KEY_UP) | (1u << KEY_DOWN) | (1u << KEY_A));
            }
            else if (!SmButtons::Shown())
                smWasShown = false;
            if (!paused && smTouch > 0)
            {
                touching = true;
                touchX = smX;
                touchY = smY;
                smTouch--;
            }
        }
        // Battle buttons (the panel in the lower right; the single-screen build's strip): the
        // arrows move the outline and A presses the chosen button by touching it on the touch
        // screen. The game's own cursor is not used (its red corners would show on the
        // touch screen's picture), so the arrows and A do not reach the game here.
        {
            static std::string stripKind;
            static uint32_t prevStripKeys = 0;
            static int stripTouch = 0, stripTouchX = 0, stripTouchY = 0;
            // (SUN AND MOON's command buttons have their own keys, below.)
            const bool cmd = merged && !strcmp(scene.name, "battle-cmd") && !SmButtons::Shown(), moves = merged && !strcmp(scene.name, "battle-moves");
            if (!paused && (cmd || moves))
            {
                // The move list starts on the move chosen last in this battle, as the game's own
                // cursor does (it forgot it: a player who used Flamethrower had to find it again).
                // A new battle (no strip for 30 seconds) starts on the first move again.
                static int lastMove = 0;
                static uint32_t lastStripFrame = 0;
                if (frame - lastStripFrame > 1800) lastMove = 0;
                lastStripFrame = frame;
                bool checkSel = false;
                if (stripKind != scene.name)
                {
                    stripKind = scene.name;
                    battleSel = moves ? lastMove : 0;
                    checkSel = moves;
                    prevStripKeys = keys; // a key still held from before does not count
                }
                const uint32_t edge = keys & ~prevStripKeys;
                prevStripKeys = keys;
                static const int cmdX[4] = { 128, 39, 216, 128 }, cmdY[4] = { 84, 168, 168, 172 };
                static const int movX[4] = { 64, 192, 64, 192 }, movY[4] = { 52, 52, 116, 116 };
                // Empty move slots are skipped: theirs is a plain grey where a move's name is white.
                const u32* screenImagesPrev = nds->GPU.Framebuffer[nds->GPU.FrontBuffer][1].get();
                auto usable = [&](int i) {
                    if (cmd) return !battleFightOnly || i == 0;
                    // (4: HG-Engine's Mega Evolution button, beside the moves when it is shown.)
                    if (i == 4) return battleMega && !singleView();
                    // One pixel at the name's centre can fall between two letters (a move whose
                    // name has a gap there could not be chosen): look across the name instead.
                    for (int y = movY[i] - 16; y <= movY[i] - 12; y++)
                        for (int x = movX[i] - 28; x <= movX[i] + 28; x++)
                        {
                            const uint32_t c = screenImagesPrev[y * 256 + x];
                            // (Platinum's moves are on a pale yellow panel.)
                            if (((c >> 16) & 0xFF) > 200 && ((c >> 8) & 0xFF) > 200 && (c & 0xFF) > (pt.on ? 140 : 200))
                                return true;
                        }
                    return false;
                };
                if (checkSel && !usable(battleSel)) battleSel = 0;
                if (singleView())
                {
                    // (The single-screen build's strip: one row.)
                    for (int dir : { (edge & (1 << KEY_RIGHT)) ? 1 : 0, (edge & (1 << KEY_LEFT)) ? -1 : 0 })
                        if (dir)
                            for (int i = battleSel + dir; i >= 0 && i < 4; i += dir)
                                if (usable(i)) { battleSel = i; break; }
                }
                else
                {
                    // The panel's arrangement. Commands (0 FIGHT, 1 BAG, 2 POKeMON, 3 RUN): FIGHT
                    // above BAG, RUN, POKeMON. Moves: two by two, an empty slot is not chosen.
                    static const int8_t cmdTo[4][4] = { // left, right, up, down
                        { 1, 2, 0, 3 }, { 1, 3, 0, 1 }, { 3, 2, 0, 2 }, { 1, 2, 0, 3 } };
                    static const int8_t movTo[4][4] = { { 0, 1, 0, 2 }, { 0, 1, 1, 3 }, { 2, 3, 0, 2 }, { 2, 3, 1, 3 } };
                    const int keyOf[4] = { KEY_LEFT, KEY_RIGHT, KEY_UP, KEY_DOWN };
                    // The Mega Evolution button is right of both rows of moves: right from
                    // either row reaches it (from the left column too, where the move beside is
                    // an empty slot), and left goes back to the row it came from.
                    static int megaRow = 0;
                    for (int k = 0; k < 4; k++)
                        if (edge & (1 << keyOf[k]))
                        {
                            if (moves && battleSel == 4)
                            {
                                if (keyOf[k] != KEY_LEFT) continue;
                                for (int to : { 2 * megaRow + 1, 2 * megaRow, 3 - 2 * megaRow, 2 - 2 * megaRow })
                                    if (usable(to)) { battleSel = to; break; }
                                continue;
                            }
                            const int to = (cmd ? cmdTo : movTo)[battleSel][k];
                            if (moves && keyOf[k] == KEY_RIGHT && usable(4) && ((battleSel & 1) || !usable(to)))
                            {
                                megaRow = battleSel >> 1;
                                battleSel = 4;
                            }
                            else if (usable(to)) battleSel = to;
                        }
                }
                if (cmd)
                {
                    if (edge & (1 << KEY_LEFT)) stripNav += 'L';
                    if (edge & (1 << KEY_RIGHT)) stripNav += 'R';
                    if (edge & (1 << KEY_UP)) stripNav += 'U';
                    if (edge & (1 << KEY_DOWN)) stripNav += 'D';
                }
                if (opt.logSections && edge) fprintf(stderr, "[strip] frame %u: keys %03x, chosen %d\n", frame, edge, battleSel);
                if (edge & (1 << KEY_A))
                {
                    // The chosen button is the one outlined: battleSel, except on the command
                    // strip of the single-screen build, which has its own cursor (stripSel).
                    // (Taking stripSel for the panel too pressed FIGHT whatever was chosen.)
                    const int pick = cmd && singleView() ? stripSel : battleSel;
                    if (moves && pick == 4)
                    {
                        // The Mega Evolution button (touched at x 176-247, y 152-191): it turns Mega
                        // Evolution on or off, and the move list stays for the move to be chosen.
                        if (usable(4))
                        {
                            stripTouch = 4;
                            stripTouchX = 212;
                            stripTouchY = 172;
                        }
                    }
                    else
                    {
                        stripTouch = 4;
                        if (moves) lastMove = battleSel;
                        stripTouchX = cmd ? cmdX[pick] : movX[pick];
                        stripTouchY = cmd ? cmdY[pick] : movY[pick];
                    }
                }
                // B in the move list touches CANCEL. Given to the game as a key, the first
                // press only brought up its own cursor. On the command row it does nothing.
                if (moves && (edge & (1 << KEY_B)))
                {
                    stripTouch = 4;
                    stripTouchX = 128;
                    stripTouchY = 172;
                }
                keys &= ~((1u << KEY_LEFT) | (1u << KEY_RIGHT) | (1u << KEY_UP) | (1u << KEY_DOWN) | (1u << KEY_A) | (1u << KEY_B));
            }
            else
                stripKind.clear();
            if (!paused && stripTouch > 0)
            {
                touching = true;
                touchX = stripTouchX;
                touchY = stripTouchY;
                stripTouch--;
            }
        }

        // SoulSilver and HeartGold's Running Shoes button (see shoesPix): its picture kept while the
        // game shows it, Y beside the X menu toggling it, and the steps that do it.
        if (probeStartMenu >= 0 && !paused)
        {
            const u32* tb = nds->GPU.Framebuffer[nds->GPU.FrontBuffer][1].get();
            auto nearC = [&](int x, int y, uint32_t c) {
                const u32 p = tb[y * 256 + x];
                return std::abs((int)((p >> 16) & 255) - (int)(c >> 16)) < 14 && std::abs((int)((p >> 8) & 255) - (int)((c >> 8) & 255)) < 14 &&
                    std::abs((int)(p & 255) - (int)(c & 255)) < 14;
            };
            const bool menuOpenNow = probeActive(probeStartMenu);
            if (getenv("SSR_SHOES_DEBUG") && frame % 50 == 0)
                fprintf(stderr, "[shoes] frame %u: field %d menu %d px %06x %06x %06x scene %s\n", frame, fieldActive(), menuOpenNow,
                    tb ? tb[100 * 256 + 183] & 0xFFFFFF : 0, tb ? tb[100 * 256 + 186] & 0xFFFFFF : 0, tb ? tb[93 * 256 + 230] & 0xFFFFFF : 0, scene.name);
            // (Its dark outline, its orange rim and the orange top of its face: on or off.)
            if (tb && fieldActive() && !menuOpenNow && nearC(186, 100, 0xBA6910) && nearC(186, 120, 0xBA6910) && nearC(230, 93, 0xEBAA59))
            {
                for (int y = 0; y < SHOES_H; y++)
                    for (int x = 0; x < SHOES_W; x++) shoesPix[y * SHOES_W + x] = tb[(SHOES_Y + y) * 256 + SHOES_X + x] | 0xFF000000u;
                // (The game draws the button off the right edge of the screen, so its right side is cut flat:
                // the left side's outline, rim and corners mirrored over it, to close it.)
                for (int y = 0; y < SHOES_H; y++)
                    for (int k = 0; k < 3; k++) shoesPix[y * SHOES_W + SHOES_W - 1 - k] = shoesPix[y * SHOES_W + 2 + k];
                // (The game puts the shoes in the middle of that whole button, most of it off the
                // screen, so on the part shown they sat to the right of the middle. They are moved
                // to it: each row's colour of the face, as just inside the rim on the left, filled
                // over where they were, and everything of another colour drawn again, moved over.
                // The face runs from column 5 to 70 between the rims.)
                {
                    const std::vector<uint32_t> src = shoesPix;
                    int x0 = SHOES_W, x1 = -1;
                    for (int y = 2; y < SHOES_H - 2; y++)
                        for (int x = 8; x < SHOES_W - 5; x++)
                            if (src[y * SHOES_W + x] != src[y * SHOES_W + 8]) { x0 = std::min(x0, x); x1 = std::max(x1, x); }
                    const int dx = x1 >= x0 ? (int)std::lround(37.5 - (x0 + x1) / 2.0) : 0;
                    if (dx)
                        for (int y = 2; y < SHOES_H - 2; y++)
                        {
                            const uint32_t face = src[y * SHOES_W + 8];
                            for (int x = x0; x <= x1; x++) shoesPix[y * SHOES_W + x] = face;
                            for (int x = x0; x <= x1; x++)
                                if (src[y * SHOES_W + x] != face && x + dx >= 5 && x + dx <= 70) shoesPix[y * SHOES_W + x + dx] = src[y * SHOES_W + x];
                        }
                }
                // (Outside the button's dark outline, down its left side and in its rounded
                // corners, the picture held the touch screen's pale grey behind it: that is left
                // out, everything reached from the picture's edge without crossing the outline.
                // Should the outline not close round, nothing is left out.)
                {
                    const uint32_t outline = shoesPix[(SHOES_H / 2) * SHOES_W + 2];
                    std::vector<int> open, cleared;
                    auto reach = [&](int x, int y) {
                        uint32_t& p = shoesPix[y * SHOES_W + x];
                        if (p != outline && (p >> 24)) { p &= 0x00FFFFFFu; open.push_back(y * SHOES_W + x); cleared.push_back(y * SHOES_W + x); }
                    };
                    for (int x = 0; x < SHOES_W; x++) { reach(x, 0); reach(x, SHOES_H - 1); }
                    for (int y = 0; y < SHOES_H; y++) { reach(0, y); reach(SHOES_W - 1, y); }
                    while (!open.empty() && cleared.size() <= 300)
                    {
                        const int i = open.back();
                        open.pop_back();
                        const int x = i % SHOES_W, y = i / SHOES_W;
                        if (x > 0) reach(x - 1, y);
                        if (x + 1 < SHOES_W) reach(x + 1, y);
                        if (y > 0) reach(x, y - 1);
                        if (y + 1 < SHOES_H) reach(x, y + 1);
                    }
                    if (cleared.size() > 300)
                        for (int i : cleared) shoesPix[i] |= 0xFF000000u;
                }
                if (!shoesSeen) fprintf(stderr, "[shoes] frame %u: the Running Shoes button seen\n", frame);
                shoesSeen = true;
                shoesOn = nearC(200, 120, 0xBA6910); // (off: the shoes grey on the orange)
            }
            static uint32_t prevShoesKeys = 0;
            const uint32_t edge = keys & ~prevShoesKeys;
            prevShoesKeys = keys;
            if (shoesRect[2] > 0 && !strcmp(scene.name, "start-menu"))
            {
                if ((edge & (1u << KEY_Y)) && shoesStep == 0)
                {
                    shoesStep = 1;
                    shoesStepAt = frame;
                }
                keys &= ~(1u << KEY_Y); // (the game's own Y, the registered item, does nothing in the menu)
            }
            // 1: B closes the menu; 2: once the overworld is back without it, wait a moment;
            // 3: the button touched; 4: X opens the menu again. (Given up after 2 seconds.)
            const uint32_t since = frame - shoesStepAt;
            if (shoesStep == 1)
            {
                keys |= 1u << KEY_B;
                if (since >= 3) { shoesStep = 2; shoesStepAt = frame; }
            }
            else if (shoesStep == 2)
            {
                if (!menuOpenNow && fieldActive() && since >= 8) { shoesStep = 3; shoesStepAt = frame; }
                else if (since > 120) shoesStep = 0;
            }
            else if (shoesStep == 3)
            {
                touching = true;
                touchX = SHOES_X + SHOES_W / 2;
                touchY = SHOES_Y + SHOES_H / 2;
                if (since >= 4) { shoesStep = 4; shoesStepAt = frame; }
            }
            else if (shoesStep == 4)
            {
                if (since >= 10) keys |= 1u << KEY_X;
                if (since >= 13)
                {
                    shoesStep = 0;
                    fprintf(stderr, "[shoes] frame %u: running shoes %s\n", frame, shoesOn ? "on" : "off");
                }
            }
        }

        // Platinum's Pokedex list: SEARCH, SWITCH and CHECK are touch-only. Y, X and A
        // (Triangle, Square and Cross on a PlayStation pad) tap them. The flag is what the
        // last layout showed, so a press is not missed if the pixel check flickers.
        if (pt.on && !paused && g_ptDexBtns)
        {
            static uint32_t prevDexKeys = 0;
            static int dexBtnTouch = 0, dexBtnX = 0, dexBtnY = 0;
            const uint32_t edge = keys & ~prevDexKeys;
            prevDexKeys = keys;
            const uint32_t yxA = (1u << KEY_Y) | (1u << KEY_X) | (1u << KEY_A);
            if (dexBtnTouch == 0 && (edge & yxA))
            {
                dexBtnTouch = 8;
                dexBtnX = 60;
                dexBtnY = (edge & (1u << KEY_Y)) ? 42 : (edge & (1u << KEY_X)) ? 88 : 160;
                fprintf(stderr, "[pokedex] frame %u: touched %s\n", frame,
                        dexBtnY == 42 ? "SEARCH" : dexBtnY == 88 ? "SWITCH" : "CHECK");
            }
            if (dexBtnTouch > 0)
            {
                keys &= ~yxA;
                touching = true;
                touchX = dexBtnX;
                touchY = dexBtnY;
                dexBtnTouch--;
            }
        }

        // Platinum's introduction: two of Professor Rowan's questions take only a touch, and the
        // game ignores the buttons there (PtFuncs::IntroTouch): his YES / NO ("Please touch a
        // button on the Touch Screen below"), where A touches YES and B touches NO, and "Touch the
        // button on the middle of the Poke Ball", where A touches it. So a controller can answer.
        if (pt.on && funcWatchOn && !paused && funcWatch.Ran(pt.intro, 2))
        {
            static uint32_t prevIntroKeys = 0;
            static int introTouch = 0, introX = 0, introY = 0;
            const uint32_t edge = keys & ~prevIntroKeys;
            prevIntroKeys = keys;
            const int kind = PtFuncs::IntroTouch(nds->GPU.Framebuffer[nds->GPU.FrontBuffer][1].get());
            const uint32_t answer = kind == PtFuncs::INTRO_YESNO ? (1u << KEY_A) | (1u << KEY_B) : kind ? (1u << KEY_A) : 0;
            if (answer || introTouch > 0)
            {
                if (answer && introTouch == 0 && (edge & answer))
                {
                    introTouch = 4;
                    introX = kind == PtFuncs::INTRO_YESNO ? 120 : 128;
                    introY = kind == PtFuncs::INTRO_BALL ? 96 : (edge & (1u << KEY_A)) ? 81 : PtFuncs::IntroNoY;
                    fprintf(stderr, "[intro] frame %u: touched %s\n", frame,
                            kind == PtFuncs::INTRO_BALL ? "the Poke Ball" : introY == 81 ? "YES" : "NO");
                }
                // (Given to the game, A would only bring up "Please touch a button" or "Not that
                // button!".)
                // The ball is already visible while Rowan's preceding dialogue still needs A.
                // Keep A alongside the touch there; consuming it traps the introduction on that page.
                keys = PtFuncs::IntroDialogueKeys(kind, keys, answer);
            }
            if (introTouch > 0)
            {
                touching = true;
                touchX = introX;
                touchY = introY;
                introTouch--;
            }
        }

        if (dexSwipeFrames > 0 && !paused)
        {
            keys |= 1u << dexSwipeKey;
            dexSwipeFrames--;
        }

        if (ref && !paused)
        {
            TraceLog.clear();
            TracePos = 0;
            TraceFrame = frame;
            ref->SetKeyMask(~keys & 0xFFF);
            if (touching) ref->TouchScreen((u16)touchX, (u16)touchY);
            else ref->ReleaseScreen();
            ref->RunFrame();
            TracePrevR15 = nds->ARM9.R[15];
            TracePrevCPSR = nds->ARM9.CPSR;
        }

        perfMark(0);
        int got = 0;
        if (!paused)
        {
            // Black 2 asks after CONTINUE whether to launch the C-Gear's wireless
            // communications (if the C-Gear was on when the game was saved), which nothing here
            // can take part in. With cgear_start=off in the settings (the default) the question
            // is never seen: while the start menu's CONTINUE runs, the view is black and the
            // sound silent, the player's buttons are kept from it, and it is answered as fast
            // as the game takes it: NO, then YES to "some functions of the C-Gear will be
            // restricted. Is that OK?". The answer's button is tapped every other two frames: held,
            // it hurries the message along; each tap goes on past a pause or answers the
            // question once it is up. Back at the start menu later (a reset), the same again.
            cgearHidden = false;
            if (funcWatchOn && cfg.cgearOff)
            {
                if (!funcWatch.Ran(bw2.startContinue, 600))
                {
                    cgearStep = 0;
                    cgearAsked = false;
                }
                // (Black also for a moment after: CONTINUE does not run in every frame of it,
                // and the start menu fades out behind it.)
                if (funcWatch.Ran(bw2.startContinue, 30))
                {
                    cgearHidden = true;
                    keys &= ~((1u << KEY_A) | (1u << KEY_B) | (1u << KEY_UP) | (1u << KEY_DOWN) | (1u << KEY_LEFT) |
                        (1u << KEY_RIGHT) | (1u << KEY_START) | (1u << KEY_SELECT));
                }
                if (funcWatch.Ran(bw2.startContinue, 1))
                {
                    const bool asking = funcWatch.Ran(bw2.confirmDialog, 1);
                    if (cgearAsked && !asking && cgearStep < 2)
                    {
                        // (The question has gone: answered.)
                        fprintf(stderr, "[bw2] frame %u: C-Gear question answered: %s\n", frame, cgearStep == 0 ? "no" : "yes, restricted is OK");
                        cgearStep++;
                    }
                    cgearAsked = asking;
                    if (cgearStep < 2 && (frame & 3) < 2) keys |= 1u << (cgearStep == 0 ? KEY_B : KEY_A);
                }
            }
            // SoulSilver's new game starts with a menu on the touch screen alone ("Please touch any
            // topic you'd like to know more about on the lower screen": CONTROL INFO, ADVENTURE
            // INFO, NO INFO NEEDED) that the single view does not show, and A alone chooses the
            // first topic again and again. It is answered here, NO INFO NEEDED touched, as it
            // comes up: its three buttons are in the touch screen's picture (a teal 24,186,195 at
            // x 60 of rows 40, 96 and 152, and at x 200 of row 96) while the professor's overlay
            // runs but his speech has not started.
            if (soulSilverRom && !touching)
            {
                static unsigned skipFrames = 0;
                const u32* b = nds->GPU.Framebuffer[nds->GPU.FrontBuffer][singleView() ? 0 : 1].get();
                auto teal = [&](int x, int y) {
                    const u32 p = b[y * 256 + x];
                    return std::abs((int)((p >> 16) & 255) - 24) < 16 && std::abs((int)((p >> 8) & 255) - 186) < 16 &&
                        std::abs((int)(p & 255) - 195) < 16;
                };
                // (Not also waiting for the professor's application to be idle: on the JIT its probe
                // runs throughout, the menu included, since the probes found it.)
                const bool menu = sectionActive("OVY_53") && teal(60, 40) && teal(60, 96) && teal(60, 152) && teal(200, 96);
                skipFrames = menu ? skipFrames + 1 : 0;
                // (Touched for 6 frames in every 30, after it has been up for 20: a touch while it
                // is still sliding in, or held on, is not taken.)
                if (menu && skipFrames >= 20 && skipFrames % 30 < 6)
                {
                    touching = true;
                    touchX = 132;
                    touchY = 152;
                    if (skipFrames % 30 == 0) fprintf(stderr, "[ss] frame %u: NO INFO NEEDED chosen on the new game's first menu\n", frame);
                }
            }
            // (BLOWING INTO THE MICROPHONE: while a game listens, as the Underground's fire trap does, L and R held
            // together blow into it. Each time it listens, a note says so.)
            {
                static int openFor = 0;
                const bool lr = (keys & (1u << KEY_L)) && (keys & (1u << KEY_R));
                FulldexMic::blow = FulldexMic::open && lr;
                openFor = FulldexMic::open ? openFor + 1 : 0;
                // (Every time a game starts listening, once it has listened a moment: not for the quick checks some
                // games make as they start. Shown again every few seconds until it stops listening.)
                if (openFor >= 90 && (openFor - 90) % 600 == 0 && !lr) say("Hold L and R together to blow into the microphone");
            }
            nds->SetKeyMask(~keys & 0xFFF);
            if (touching) nds->TouchScreen((u16)touchX, (u16)touchY);
            else nds->ReleaseScreen();

            emuSpeed = speed;
            emuTapSlow = ffTapSlow;
            ffMusicWanted = FfMusic::Supported() && !opt.lockstep;
            // (The copy's console made ahead, at the first frame or as FAST FORWARD SOUND is turned
            // on, not as fast forward starts: see FfMusic::Prepare. Here the frames' thread is
            // between frames. Not on a phone, where a second console is memory taken from the
            // game whether fast forward is used or not.)
            if (ffMusicWanted) ffMusic.Prepare(*nds);
            // (No in-between frames while fast forwarding: only one frame in several is shown.)
            nds->GPU.GPU3D.InterpolationEnabled = cfg.fps60 && !opt.lockstep && speed == 1;
            if (ahead)
            {
                // Room for this frame's picture: at most two waiting to be shown.
                while (aheadCount >= 2)
                    if (!presentDue(false))
                    {
                        renderAhead();
                        if (!presentDue(false)) SleepPrecise(std::max(0.0002, secondsToTick()));
                    }
                emuThread.Kick();
                // The newest waiting picture's widened battle picture, from what its frame
                // grabbed, made now that the next frame runs (and before that grabs again),
                // into the picture's own memory.
                if (aheadCount)
                {
                    DrawJob& nj = aheadJobs[(aheadHead + aheadCount - 1) % 3];
                    nj.KeepLater();
                    if (nj.battleRender)
                    {
                        BattleRender(battleWide, nj.wide, 0);
                        nj.battleRender = false;
                        nj.KeepWide();
                    }
                }
                // The waiting pictures shown as their times come while the frame runs.
                for (;;)
                {
                    if (presentDue(false)) continue;
                    renderAhead();
                    if (presentDue(false)) continue;
                    if (emuThread.WaitFor(aheadCount ? std::max(0.0001, secondsToTick()) : 0.1)) break;
                }
                perfEmu += emuMs;
            }
            else if (pipelined && pendingJob.valid)
            {
                // The last frame is shown while this one is emulated.
#ifdef SSR_GPU3D
                // The 3D on the graphics chip is drawn on this thread, between the turns of
                // SDL's drawing (see GPU3D_GLThread.h): what the emulation handed over at the end
                // of the last frame, in one turn (switching OpenGL contexts costs), before the
                // next frame starts (it needs the DS-resolution picture at once); anything
                // handed over during a frame (several frames at a time when fast forwarding)
                // while waiting for it.
                if (auto* gl = melonDS::GLThreadRenderer::Current) gl->Service();
#endif
                emuThread.Kick();
                drawFrame(pendingJob);
                pendingJob.valid = false;
#ifdef SSR_GPU3D
                if (melonDS::GLThreadRenderer::Current)
                    emuThread.WaitServicing([] { if (auto* gl = melonDS::GLThreadRenderer::Current) gl->Service(); });
                else
#endif
                emuThread.Wait();
                perfEmu += emuMs;
            }
            else
            {
                runFrames();
                if (pipelined) perfEmu += emuMs;
                ffPictureTimed = !pipelined && emuSpeed > 1;
            }
            got = emuGot;
            perfDsFrames += emuSpeed;
            if (emuSpeed > 1) ffFrameMs = ffFrameMs > 0 ? ffFrameMs * 0.8 + 0.2 * emuMs / emuSpeed : emuMs / emuSpeed;
            // (Silent while the C-Gear's question is answered unseen.)
            if (cgearHidden && got > 0) std::fill(audioBuf.begin(), audioBuf.begin() + (size_t)got * 2, (int16_t)0);
        }
        else if (pendingJob.valid)
        {
            drawFrame(pendingJob);
            pendingJob.valid = false;
        }
        else if (ahead && aheadCount)
        {
            // (Not emulating, as while paused: the waiting pictures shown in turn.)
            while (aheadCount)
                if (!presentDue(false)) SleepPrecise(std::max(0.0002, secondsToTick()));
        }
        perfMark(1);
        sceneMark(-1);
        frame++;
#ifdef __SWITCH__
        if (frame == 300) SwitchPlatform::JitStarted();
#endif
        if (melonDS::WideGpuCurrent && ++WideGpuFrames == 600 && !WideGpuMarker.empty())
        {
            remove(WideGpuMarker.c_str());
            fprintf(stderr, "[widegpu] 600 frames: kept on\n");
        }
#ifdef SSR_GPU3D
        if (UseGpu3D && ++Gpu3DFrames == 600 && !Gpu3DMarker.empty())
        {
            remove(Gpu3DMarker.c_str());
            Gpu3DTrace("600 frames drawn: kept on");
        }
        // Test aid: SSR_GPU3D_TOGGLE=<frame> switches the 3D renderer there, as the menu does.
        static const uint32_t gpu3dToggleAt = getenv("SSR_GPU3D_TOGGLE") ? (uint32_t)atoi(getenv("SSR_GPU3D_TOGGLE")) : 0;
        if (gpu3dToggleAt && frame == gpu3dToggleAt) ApplyRenderer3D(*nds, !UseGpu3D);
#endif
        if (!holdScript) scriptClock++;

        // Test aid: SSR_PEEK="name=0xADDR>off>off;..." prints, every SSR_PEEK_EVERY frames (60), a
        // word of the console's memory, following pointers (each > reads the word at the address
        // so far and adds the offset after it), for test scripts that follow the game's state.
        static const char* peekSpec = getenv("SSR_PEEK");
        if (peekSpec && frame % (getenv("SSR_PEEK_EVERY") ? (uint32_t)atoi(getenv("SSR_PEEK_EVERY")) : 60u) == 0)
        {
            auto word = [&](uint32_t a) -> uint32_t {
                if (a < 0x02000000 || a >= 0x03000000) return 0;
                uint32_t v;
                memcpy(&v, &nds->MainRAM[a & nds->MainRAMMask], 4);
                return v;
            };
            std::string line = "[peek] " + std::to_string(frame);
            std::stringstream specs(peekSpec);
            std::string item;
            while (std::getline(specs, item, ';'))
            {
                const size_t eq = item.find('=');
                std::string name = eq == std::string::npos ? item : item.substr(0, eq);
                std::string expr = eq == std::string::npos ? item : item.substr(eq + 1);
                std::stringstream parts(expr);
                std::string part;
                uint32_t addr = 0;
                bool first = true;
                while (std::getline(parts, part, '>'))
                {
                    const uint32_t v = (uint32_t)strtoul(part.c_str(), nullptr, 0);
                    addr = first ? v : word(addr) + v;
                    first = false;
                }
                line += " " + name + "=" + std::to_string((int32_t)word(addr));
            }
            fprintf(stderr, "%s\n", line.c_str());
        }
        if (opt.traceFuncsAt.count(frame))
        {
            char name[64];
            snprintf(name, sizeof(name), "/funcs_%06u.txt", frame);
            std::ofstream out((opt.shotDir.empty() ? std::string(".") : opt.shotDir) + name);
            unsigned now = rc_current_frame();
            for (auto& tp : traceProbes)
                if (rc_probe_last_frame(tp.first) + 1 >= now) out << tp.second << "\n";
            if (funcWatchOn)
            {
                out.close();
                // SSR_FUNCS_WINDOW=<frames> widens the window (test aid: functions that run once a step).
                const char* window = getenv("SSR_FUNCS_WINDOW");
                funcWatch.Dump((opt.shotDir.empty() ? std::string(".") : opt.shotDir) + name, window ? (unsigned)atoi(window) : 1);
            }
        }

        if (opt.logSections)
        {
            static std::string lastActive;
            std::string active;
            for (u32 i = 0; i < rc_num_sections; i++)
                if (rc_section_last_frame[i] == rc_frame && strcmp(rc_sections[i].name, "main") && strcmp(rc_sections[i].name, "ITCM") &&
                    strcmp(rc_sections[i].name, "bios9"))
                    active += std::string(" ") + rc_sections[i].name;
            if (active != lastActive)
            {
                fprintf(stderr, "[sections] frame %u:%s\n", frame, active.c_str());
                lastActive = active;
            }
        }

        if (ref && !paused)
        {
            if (!TraceFailed && TracePos != TraceLog.size())
            {
                fprintf(stderr, "LOCKSTEP MISMATCH frame %u: recomp ran %zu instructions, interpreter %zu\n",
                    frame - 1, TracePos, TraceLog.size());
                TraceFailed = true;
            }
            if (TraceFailed) break;
            if (frame % 300 == 0)
                fprintf(stderr, "[lockstep] %u frames identical (%zu instructions in the last one)\n", frame, TraceLog.size());
        }

        const u32* top = nds->GPU.Framebuffer[nds->GPU.FrontBuffer][singleView() ? 1 : 0].get();
        const u32* bot = nds->GPU.Framebuffer[nds->GPU.FrontBuffer][singleView() ? 0 : 1].get();
        // The two screens with their per-pixel layer flags, for the merged view.
        auto& renderer2d = static_cast<GPU2D::SoftRenderer&>(nds->GPU.GetRenderer2D());
        const int topUnit = topUnitOf();
        ScreenImage screenImages[7] = {
            { top, renderer2d.LayerFlags[topUnit], renderer2d.EdgeColour[topUnit], renderer2d.EdgeBlend[topUnit], renderer2d.EdgeFlat[topUnit] },
            { bot, renderer2d.LayerFlags[1 - topUnit], renderer2d.EdgeColour[1 - topUnit], renderer2d.EdgeBlend[1 - topUnit], renderer2d.EdgeFlat[1 - topUnit] },
            { g_dexCover[0], nullptr },
            { g_dexCover[1], nullptr },
            { g_dexPages[0], nullptr },
            { g_dexPages[1], nullptr },
            { nullptr, nullptr },
        };
        bool appBottom = false;
        for (const RcApp* app : focus.bottomApps)
            if (appActive(app->name)) appBottom = true;
        // The Vs. Recorder (overlay 40, not in the applications table): its title and menus are
        // all on the touch screen.
        if (sectionActive("OVY_40")) appBottom = true;
        {
            bool athlon = false;
            for (const RcApp* app : focus.athlonApps)
                if (appActive(app->name)) athlon = true;
            if (focus.AthlonBottom(athlon, top, bot)) appBottom = true;
            athlonNow = athlon;
            bool touchOnly = false;
            for (const RcApp* app : focus.touchOnlyApps)
                if (appActive(app->name)) touchOnly = true;
            for (int f : g_touchOnlyFuncs)
                if (funcWatch.Ran(f, 2)) touchOnly = true;
            bool touchLarge = false;
            for (int f : g_touchLargeFuncs)
                if (funcWatch.Ran(f, 2)) touchLarge = true;
            touchLargeNow = touchLarge;
            // The stick touch cursor came on for the course or the puzzle (the setting is off): say
            // how it is used, where there is no touch screen to tap instead.
            static bool prevAthlon = false;
            if ((athlon || touchOnly) && !prevAthlon && !cfg.padTouch && SDL_GetNumTouchDevices() == 0)
            {
                toast = "Right stick: move the cursor, ZL: touch";
                toastUntil = frame + 300;
            }
            prevAthlon = athlon || touchOnly;
        }
        appBottomNow = appBottom;
        {
            const unsigned last = rc_probe_last_frame(probeFieldMap);
            const unsigned now = rc_current_frame();
            fieldHeldByFade = last && last + 90 >= now && top && AutoFocus::Blank(top) && !appBottom;
        }
        const bool fieldNow = (rc_probe_last_frame(probeFieldMap) + 1 >= rc_current_frame() && rc_probe_last_frame(probeFieldMap)) ||
            fieldHeldByFade;
        lastFieldForSpeed=fieldNow && !appBottom;
        for (u32 sec = 0; sec < rc_num_sections; sec++)
        {
            // (A section that misses a frame or two still counts as running; only a gap of
            // more than three frames starts the count again.)
            const unsigned last = rc_section_last_frame[sec];
            if (!last || last + 3 < rc_current_frame()) sectionStreak[sec] = 0;
            else if (last == rc_current_frame()) sectionStreak[sec]++;
        }
        if (sectionWithin("OVY_8", 0) && !sectionWithin("OVY_6", 0) && !sectionWithin("OVY_7", 0))
            battleSubmenuLast = rc_current_frame();
        if (top && bot && !paused) focus.Update(top, bot, fieldNow, appBottom);
        sceneMark(0);
        layout.swapped = focus.Swapped();
        // While the touch cursor is in use the bottom screen has to be big enough to aim at.
        if (!merged && focus.mode == 0 && frame < cursorShownUntil) layout.swapped = true;
        // (HYBRID: a screen played on the touch screen shows it large, as the Pokeathlon does.)
        if (!merged && focus.mode == 0 && touchLargeNow) layout.swapped = true;
        effectiveLayout.swapped = layout.swapped;
        placeScreens();
        if (!paused)
        {
            // A new layout has to be asked for a few frames in a row before it replaces the
            // one on screen, so that the frames of a transition in which the game is between
            // two states do not flash a third layout. The battle panel stays longer: the
            // game stops polling it while its buttons animate between menus.
            const bool writing = saveWriting();
            fieldHeldBySave = writing && fieldActive();
            Scene picked = funcWatchOn ? pickSceneBw2(view.width, screenImages)
                                       : pickScene(frame < cursorShownUntil, view.width, screenImages);
            if (funcWatchOn)
            {
                bw1.topFaded = bw1.on && topScreenFaded();
                bw1.Adjust(picked, view.width, screenImages); // Pokemon Black and White
            }
            // A whole screen shown alone whose sides are one colour, not black (a fade to white:
            // the starter chosen, whiting out and its message on white) fills the view with that
            // colour instead of a 4:3 square with black bars beside it.
            // (SoulSilver and HeartGold: the Black games have layouts of their own for theirs.)
            if (!funcWatchOn && picked.items.size() == 1 && !picked.wide && picked.bgScreen < 0)
            {
                const Element& el = picked.items[0];
                if (el.screen >= 0 && el.sx == 0 && el.sy == 0 && el.sw == 256 && el.sh == 192 && screenImages[el.screen].pixels)
                {
                    const uint32_t* px = screenImages[el.screen].pixels;
                    const uint32_t c0 = px[0] & 0xFFFFFF;
                    bool uniform = c0 != 0;
                    for (int y = 0; y < 192 && uniform; y++)
                        for (int x : { 0, 1, 2, 3, 252, 253, 254, 255 })
                            if ((px[y * 256 + x] & 0xFFFFFF) != c0)
                            {
                                uniform = false;
                                break;
                            }
                    if (uniform)
                    {
                        picked.bgScreen = el.screen;
                        picked.bgX = 0;
                        picked.bgY = 0;
                    }
                }
            }
            // An application's own layout stays while it fades out: the game is still ending it
            // (and its picture is still what is on the screens) when only a general layout
            // would be chosen, until the overworld runs again or a moment has passed.
            {
                static Scene lastApp;
                static uint32_t lastAppFrame = 0;
                static const char* const appScenes[] = { "bag", "summary", "phone", "pc-box", "map", "pokedex",
                    "pokedex-cover", "pokedex-list", "pokedex-page", "mart", "naming" };
                // (Platinum's own: frontend/platinum.h.)
                const bool isApp = std::any_of(std::begin(appScenes), std::end(appScenes),
                    [&](const char* n) { return !strcmp(picked.name, n); }) || (pt.on && PtFuncs::AppScene(picked.name));
                const bool generic = !strcmp(picked.name, "top") || !strcmp(picked.name, "bottom") || !strcmp(picked.name, "spread");
                if (isApp)
                {
                    lastApp = picked;
                    lastAppFrame = frame;
                }
                else if (generic && lastAppFrame && frame - lastAppFrame < 90 && !fieldNow && !appBottomNow &&
                         !(pt.on && funcWatch.Ran(pt.field, 2)))
                    // (Not when another application has started, e.g. the party after a summary;
                    // nor once Platinum's overworld runs, which fieldNow, from SoulSilver's code,
                    // doesn't see: after CONTINUE the Journal's layout, 4:3, stayed over the
                    // overworld for a second and a half.)
                    picked = lastApp;
                else if (!generic)
                    lastAppFrame = 0;
            }
            // With the X menu open the game covers the bottom of the overworld with a strip
            // that points at the other screen. It means nothing here, so the layers it is
            // drawn on are left out and the overworld shows through.
            {
                int topUnit = topUnitOf();
                // The strip of the X menu on the top screen: 2D across the full width of its
                // lower rows, with the 3D world above it.
                const uint8_t* tf = screenImages[0].flags;
                auto is2D = [&](int x, int y) { uint8_t c = LayerClass(tf[y * 256 + x]); return c != LAYER_3D && c != LAYER_BACKDROP; };
                // Only while the overworld's code is what is running: a battle's opening has
                // the same shape on screen.
                const bool strip = tf && sectionActive("field") && !sectionActive("OVY_12") &&
                    is2D(0, 152) && is2D(255, 152) && is2D(0, 189) && is2D(255, 189) && LayerClass(tf[170 * 256 + 128]) == LAYER_OBJ &&
                    LayerClass(tf[60 * 256 + 128]) == LAYER_3D && LayerClass(tf[100 * 256 + 20]) == LAYER_3D;
                if (probeActive(probeStartMenu) || appBottomNow) lastMenuishFrame = frame;
                if (probeActive(probeStartMenu) && fieldActive()) menuReturn = 0;
                else if (strip && merged && lastMenuishFrame && frame - lastMenuishFrame < 180)
                    menuReturn = 30;
                else if (menuReturn > 0) menuReturn--;
                bool menuOpen = merged && ((probeActive(probeStartMenu) && fieldActive()) || menuReturn > 0);
                rc_hide_layers[topUnit] = menuOpen ? 0x18 : 0;
                rc_hide_layers[1 - topUnit] = 0;
            }
            // The start menu, the layouts of the applications opened from it, and the plain
            // bottom screen (the party).
            auto menuScene = [&](const char* n) {
                static const char* const names[] = { "start-menu", "bottom", "bag", "summary", "phone", "pc-box", "map",
                    "pokedex", "pokedex-cover", "pokedex-list", "pokedex-page", "mart", "naming" };
                return std::any_of(std::begin(names), std::end(names), [&](const char* m) { return !strcmp(n, m); }) ||
                    (pt.on && PtFuncs::AppScene(n));
            };
            static std::string shownName, pendingName;
            static int pending = 0;
            if (writing && !shownName.empty())
                // The layout on screen stays until the save is written (see probeSaveWrite).
                pending = 0;
            else if (shownName.empty() || shownName == picked.name ||
                // (Back from a menu to the X menu: at once, not the menu's layout over the X menu's
                // screens for a few frames.)
                (!strcmp(picked.name, "start-menu") && menuScene(shownName.c_str())) ||
                // (To the Pokedex's closed cover from its other layouts: at once, or the list's cut
                // the closing cover into pieces for a few frames.)
                (!strcmp(picked.name, "pokedex-cover") && !shownName.compare(0, 7, "pokedex")) ||
                // Between menus, with both screens black nothing on screen changes, so the new
                // layout can take over at once and is in place when the picture fades in.
                // (Not around battles: there the timing of the layouts decides which buttons
                // are on screen.)
                (AutoFocus::Blank(top) && AutoFocus::Blank(bot) && !sectionActive("OVY_12") && !sectionActive("OVY_8") &&
                 (menuScene(picked.name) || menuScene(shownName.c_str()))))
            {
                scene = picked;
                shownName = picked.name;
                pending = 0;
            }
            else
            {
                if (pendingName != picked.name) pending = 0;
                pendingName = picked.name;
                // (From a battle's Yes / No buttons back to the battle: soon after one is pressed.
                // The battle stops reading the touch screen on the second frame of the button's
                // flash, two frames before the buttons go; waiting the usual four, the cuts showed
                // the touch screen's background where they had been: two white boxes.)
                int need = shownName == "bottom" && fieldNow ? 1 :
                    shownName == "battle-yesno" && pendingName == "battle" ? 2 :
                    shownName == "battle-menu" && (pendingName == "top" || pendingName == "battle") ? 40 :
                    (shownName == "starter" || shownName == "intro") && pendingName == "top" ? 16 : 4;
                if (++pending >= need)
                {
                    scene = picked;
                    shownName = picked.name;
                    pending = 0;
                }
                else if (pendingName.compare(0, 6, "battle") != 0)
                {
                    // Held while the next layout (not another of the battle's) waits its turn:
                    // without its holes and the pieces drawn elsewhere (Black 2's HP boxes), which
                    // belong to the screen they were made for. A battle fading out into an
                    // evolution showed the evolution's world through the holes.
                    for (Element& el : scene.items) el.holeCount = 0;
                    scene.items.erase(std::remove_if(scene.items.begin(), scene.items.end(),
                        [](const Element& el) { return el.wideOnly; }), scene.items.end());
                }
            }
        }
        MergedPrepareEdgeWindows(scene, screenImages);
        sceneMark(1);
        // Black 2: a picture in 2D covering the world (the Surf and Fly cut-ins) is shown at 4:3:
        // continuing it beside the screen would only make streaks.
        // (Back to wide only after 10 frames without one: the cut-in's flashes come in between.)
        if (funcWatchOn)
        {
            static uint32_t pictureFrame = 0;
            if (scene.wide && MergedEdgesArePicture(scene, screenImages)) pictureFrame = frame ? frame : 1;
            // Screens drawn on below their last line (Scene::extraRows): copies with the rows
            // added, two of each in turn (the pipeline shows one while the next is made).
            for (int s = 0; s < 2; s++)
            {
                const int extra = std::max(scene.extraRows[s], 0), skip = scene.redrawSkip[s];
                if ((extra <= 0 && skip < 0) || !screenImages[s].pixels) continue;
                static std::vector<uint32_t> tallPx[2][2];
                static std::vector<uint8_t> tallFlags[2][2];
                std::vector<uint32_t>& px = tallPx[s][frame & 1];
                std::vector<uint8_t>& fl = tallFlags[s][frame & 1];
                px.assign((size_t)256 * (192 + extra), 0);
                fl.assign((size_t)256 * (192 + extra), 0);
                memcpy(px.data(), screenImages[s].pixels, 256 * 192 * 4);
                if (screenImages[s].flags) memcpy(fl.data(), screenImages[s].flags, 256 * 192);
                const int unitNum = s == 0 ? topUnit : 1 - topUnit;
                if (skip >= 0)
                {
                    // Drawn again without the layers left out (and the list's scroll undone);
                    // the sprites kept as they were (moved with the scroll).
                    int unscroll = 0;
                    if (scene.redrawUnscroll[s] >= 0)
                    {
                        auto& r2d = static_cast<GPU2D::SoftRenderer&>(nds->GPU.GetRenderer2D());
                        unscroll = r2d.LineScroll[unitNum][0][scene.redrawUnscroll[s] & 3][1] & 511;
                        if (unscroll >= 256) unscroll -= 512;
                    }
                    std::vector<uint32_t> again((size_t)256 * (192 + extra));
                    std::vector<uint8_t> againFlags((size_t)256 * (192 + extra));
                    if (RenderScreenRows(*nds, unitNum, 0, 192 + extra, again.data(), againFlags.data(), skip, unscroll))
                    {
                        const size_t n = again.size();
                        // The sprites seen at each place of the unscrolled list (the saved game's
                        // character on Black's card, scrolled off the top of the screen as the
                        // cursor goes down the list, is shown as it was last seen).
                        static std::vector<uint32_t> spriteSeen[2];
                        static std::vector<uint8_t> spriteSeenFlags[2];
                        if (spriteSeen[s].size() != n)
                        {
                            spriteSeen[s].assign(n, 0);
                            spriteSeenFlags[s].assign(n, 0);
                        }
                        for (size_t i = 0; i < n; i++)
                        {
                            // (A sprite drawn at row y shows at row y + unscroll.)
                            const long src = (long)i - (long)unscroll * 256;
                            if (src >= 0 && src < 256 * 192)
                            {
                                const bool sprite = LayerClass(fl[src]) == LAYER_OBJ;
                                spriteSeenFlags[s][i] = sprite ? fl[src] : 0;
                                spriteSeen[s][i] = px[src];
                                if (!sprite) continue;
                                again[i] = px[src];
                                againFlags[i] = fl[src];
                            }
                            else if (spriteSeenFlags[s][i])
                            {
                                again[i] = spriteSeen[s][i];
                                againFlags[i] = spriteSeenFlags[s][i];
                            }
                        }
                        for (size_t i = 0; i < n; i++)
                        {
                            px[i] = again[i];
                            fl[i] = againFlags[i];
                        }
                    }
                }
                else if (!RenderBelowScreen(*nds, unitNum, extra, px.data() + 256 * 192, fl.data() + 256 * 192))
                    for (int r = 0; r < extra; r++) // (the last line, repeated)
                        memcpy(px.data() + 256 * (192 + r), screenImages[s].pixels + 256 * 191, 256 * 4);
                screenImages[s].pixels = px.data();
                screenImages[s].flags = fl.data();
                screenImages[s].edge = nullptr;
                screenImages[s].edgeBlend = nullptr;
                screenImages[s].edgeFlat = nullptr;
            }
            scene.narrow = scene.wide && pictureFrame && frame - pictureFrame < 10;
        }
        if (opt.logSections)
        {
            static bool lastNarrow = false;
            if (scene.narrow != lastNarrow) fprintf(stderr, "[wide] frame %u: %s\n", frame, scene.narrow ? "4:3 (a 2D picture covers the edges)" : "wide again");
            lastNarrow = scene.narrow;
            static std::string lastScene;
            if (lastScene != scene.name)
            {
                lastScene = scene.name;
                fprintf(stderr, "[scene] frame %u: %s\n", frame, lastScene.c_str());
                g_sceneShots.insert(frame);
                g_sceneShots.insert(frame + 2);
                g_sceneShots.insert(frame + 20);
            }
        }

        // Fast forward runs several DS frames in one go, and each one produces a frame of
        // sound. Playing all of it in that one moment would rush the music and raise its pitch.
        // It is played at its normal speed and pitch instead, a stretch at a time, never more
        // than about two seconds behind the picture (FastForwardAudio). Letting go drops what
        // waits. Keep the short device queue (normally about 100 ms) playing so the next samples
        // have time to arrive; clearing it here creates a hole in playback. A battle has its own
        // music: when one starts or ends, what waits is dropped so that track starts with the
        // battle instead of waiting behind whatever was playing before it.
        // (Through a direction's quarter second at normal speed, ffTapSlow, the copy's song plays on.)
        const bool audioFastForward = speed > 1 || (ffTapSlow && emuMusicOn);
        if (audioFastForward != audioWasFastForward)
        {
            // The fast-forward backlog and live audio are different timelines. Discard
            // buffered overlap pieces and timing measurements when changing between them.
            audioStretch.Reset();
            audioSlow = 1.0;
            audioTick = 0;
            audioWasFastForward = audioFastForward;
        }
        const bool inBattle = std::strncmp(scene.name, "battle", 6) == 0;
        if (speed > 1 && inBattle != ffInBattle && !ffAudio.Empty())
        {
            ffAudio.Clear();
            if (audio) SDL_ClearQueuedAudio(audio);
        }
        ffInBattle = inBattle;
        // Opt-in timing evidence distinguishes fast emulation from uneven rendered frames.
        static const bool battleTiming = getenv("SSR_BATTLE_TIMING") != nullptr;
        if (battleTiming)
        {
            static std::string timingScene;
            static double timingStart = 0;
            static unsigned timingFrame = 0, timingInterp = 0;
            const double now = perfNow();
            const unsigned current = rc_frame;
            const unsigned generated = nds->GPU.GPU3D.InterpolatedFrames;
            if (paused || timingScene != scene.name || !timingStart || current < timingFrame)
            {
                timingScene = scene.name; timingStart = now;
                timingFrame = current; timingInterp = generated;
            }
            else if (current - timingFrame >= 120)
            {
                const double elapsed = now - timingStart;
                fprintf(stderr, "[battle-timing] scene=%s ds_frames=%u elapsed_ms=%.1f ds_fps=%.2f speed=%d interpolation=%d generated=%u\n",
                    timingScene.c_str(), current - timingFrame, elapsed,
                    elapsed > 0 ? (current - timingFrame) * 1000.0 / elapsed : 0.0,
                    speed, cfg.fps60 ? 1 : 0, generated - timingInterp);
                timingStart = now; timingFrame = current; timingInterp = generated;
            }
        }

        const bool steadyMusic = (speed > 1 || ffTapSlow) && emuMusicOn;
        if (steadyMusic)
        {
            // (The song at its own speed, from the copy that only plays it: nothing waits.)
            if (!ffAudio.Empty()) ffAudio.Clear();
            got = std::min(emuMusicGot, (int)(audioBuf.size() / 2));
            memcpy(audioBuf.data(), musicBuf.data(), (size_t)got * 4);
        }
        else if (speed > 1)
        {
            ffAudio.Push(audioBuf.data(), got, 48000);
            got = ffAudio.Pull(audioBuf.data(), frameTime, 48000, (int)(audioBuf.size() / 2));
        }
        else if (!ffAudio.Empty()) ffAudio.Clear();

        // (Tests, FULLDEX_AUDIO_RAW=file: what is heard, before the volume, as 16-bit stereo at 48000.)
        {
            static FILE* raw = getenv("FULLDEX_AUDIO_RAW") ? fopen(getenv("FULLDEX_AUDIO_RAW"), "wb") : nullptr;
            if (raw && got > 0) fwrite(audioBuf.data(), 4, (size_t)got, raw);
        }
        if (audio && got > 0)
        {
            // How much longer than a DS frame the frames are taking: above full speed's 1 the
            // sound is stretched to match (see AudioStretch), steered towards 100 ms of sound
            // waiting in the queue. Averaged over about a second, so that frames that come
            // quicker and slower in turn do not make the music speed up and slow down with
            // them (the queue takes up the difference).
            const int queued = (int)SDL_GetQueuedAudioSize(audio) / 4;
            const uint64_t t = SDL_GetPerformanceCounter();
            if (audioTick)
            {
                const double dt = (double)(t - audioTick) / perfFreq;
                if (dt < 0.25) audioSlow += (std::min(dt / frameTime, 4.0) - audioSlow) * 0.03;
            }
            audioTick = t;
            // (The copy's song keeps to the clock itself, runFrames: only the queue steers it.)
            const double slowdown = steadyMusic ? AudioQueueSlowdown(1.0, queued) : speed == 1 ? AudioQueueSlowdown(audioSlow, queued) : 1.0;
            audioOut.clear();
            audioStretch.Process(audioBuf.data(), got, slowdown, audioOut);
            AudioCatchUp(audioOut, queued);
            // Drop audio rather than let latency grow if the queue backs up.
            if (queued < 48000 / 4 && !audioOut.empty())
                SDL_QueueAudio(audio, audioOut.data(), (Uint32)(audioOut.size() * 2));
        }
        if (opt.audioStats && got > 0)
        {
            for (int i = 0; i < got * 2; i++)
            {
                int v = abs(audioBuf[i]);
                if (v > AudioPeak) AudioPeak = v;
                AudioSumSq += (double)audioBuf[i] * audioBuf[i];
            }
            AudioSamples += (uint64_t)got * 2;
            // (Every 300 frames with FULLDEX_SOUND_LOG: how loud, and which hardware channels play,
            // each as channel:format:volume/shift; for finding music the menus do not reach.)
            static double windowSq = 0; static uint64_t windowN = 0;
            for (int i = 0; i < got * 2; i++) windowSq += (double)audioBuf[i] * audioBuf[i];
            windowN += (uint64_t)got * 2;
            if (gameMusic.Log && frame % 300 == 0 && windowN)
            {
                std::string channels;
                for (int c = 0; c < 16; c++)
                {
                    const u32 cnt = nds->SPU.Read32(0x04000400 + c * 16);
                    if (!(cnt & 0x80000000)) continue;
                    channels += " " + std::to_string(c) + ":" + std::to_string((cnt >> 29) & 3) + ":" + std::to_string(cnt & 0x7F) + "/" + std::to_string((cnt >> 8) & 3);
                }
                fprintf(stderr, "[audio] frame %u rms %.0f channels%s\n", frame, std::sqrt(windowSq / windowN), channels.c_str());
                windowSq = 0; windowN = 0;
            }
        }

        if (opt.countChanges && top)
        {
            static uint64_t lastTop = 0;
            uint64_t h = Fnv1a(top, 256 * 192 * 4);
            if (h != lastTop) TopChanges++;
            lastTop = h;
        }

        if (opt.posEvery && frame % opt.posEvery == 0)
        {
            // sFieldSysPtr -> location (map id) and playerAvatar -> mapObject -> current tile.
            auto rd = [&](uint32_t a) -> uint32_t {
                if (a < 0x02000000 || a >= 0x02400000) return 0;
                uint32_t v;
                memcpy(&v, nds->MainRAM + (a & nds->MainRAMMask), 4);
                return v;
            };
            uint32_t fs = rd(0x021D4158), loc = rd(fs + 0x20), obj = rd(rd(fs + 0x40) + 0x30);
            printf("pos %u map %u x %u z %u\n", frame, rd(loc), rd(obj + 0x64), rd(obj + 0x6C));
        }
        if (opt.hashEvery && frame % opt.hashEvery == 0)
        {
            uint64_t fb = Fnv1a(top, 256 * 192 * 4);
            fb = Fnv1a(bot, 256 * 192 * 4, fb);
            uint64_t ram = Fnv1a(nds->MainRAM, nds->MainRAMMask + 1);
            printf("frame %u fb %016llx ram %016llx pc9 %08x pc7 %08x\n", frame,
                (unsigned long long)fb, (unsigned long long)ram, nds->ARM9.R[15], nds->ARM7.R[15]);
        }

        sceneMark(2);
        // Overlay: touch cursor, status message, pause menu.
        bool overlayUsed = false;
        // (The pause menu covers the whole picture, and is drawn again only when something in it changes.)
        static std::string menuDrawnKey;
        bool menuKeep = false;
        if (menu.open)
        {
            const std::string key = menu.Key();
            menuKeep = key == menuDrawnKey && canvas.w == outW && canvas.h == outH && canvas.Dirty();
            menuDrawnKey = key;
            overlayUsed = true;
        }
        else menuDrawnKey.clear();
        if (!menuKeep)
        {
            canvasStale = true;
            canvas.Resize(outW, outH);
            canvas.Clear();
            if (menu.open) menu.Draw(canvas);
        }
        if (!menu.open)
        {
        const SDL_Rect cursorRect = merged
            ? SDL_Rect { (int)view.originX, (int)view.originY, (int)(256 * view.unit), (int)(192 * view.unit) }
            : rects[1];
        if (frame < cursorShownUntil && cursorRect.w > 0 && !paused)
        {
            int cx = cursorRect.x + (int)(cursorX * cursorRect.w / 256);
            int cy = cursorRect.y + (int)(cursorY * cursorRect.h / 192);
            int arm = cursorRect.w / 40 + 3;
            int t = outH / 360 + 1;
            canvas.Fill(cx - arm - 1, cy - t - 1, arm * 2 + 3, t * 2 + 3, 0xFF000000);
            canvas.Fill(cx - t - 1, cy - arm - 1, t * 2 + 3, arm * 2 + 3, 0xFF000000);
            canvas.Fill(cx - arm, cy - t, arm * 2 + 1, t * 2 + 1, curPress ? 0xFFFFD75E : 0xFFFFFFFF);
            canvas.Fill(cx - t, cy - arm, t * 2 + 1, arm * 2 + 1, curPress ? 0xFFFFD75E : 0xFFFFFFFF);
            overlayUsed = true;
        }
        // SoulSilver and HeartGold: the Running Shoes button with the X menu (see shoesPix), a bar
        // as wide as the menu's panel under it, its button named under it.
        shoesRect[2] = 0;
        if (merged && shoesSeen && !paused && !strcmp(scene.name, "start-menu") && scene.items.size() >= 2)
        {
            // (The panel: the largest piece of the touch screen; its heading is a piece of its own.)
            const Element* pp = &scene.items.back();
            for (const Element& e : scene.items)
                if (e.screen == 1 && e.sw * e.sh > pp->sw * pp->sh) pp = &e;
            const Element& panel = *pp;
            const float sc = panel.scale;
            // The bar: the button's face (rows 2-39 of its picture, inside the game's grey outline)
            // with square corners, as wide as the panel, the shoes in its middle and the panel's
            // outline round it. The face has a border three pixels deep (orange round the grey
            // face while running is off; on, its inner two are the face's own orange): the top
            // and bottom ones from column 8, the ends from the left end's columns 4-6 (the
            // picture's right end is past the touch screen's edge), meeting square in the
            // corners; inside them the face as column 8 has it, row by row.
            const int bw = panel.sw, bh = SHOES_H - 4;
            static std::vector<uint32_t> bar;
            bar.assign((size_t)bw * bh, 0);
            for (int r = 0; r < bh; r++)
                for (int c = 0; c < bw; c++)
                {
                    const int dx = std::min(c, bw - 1 - c), dy = std::min(r, bh - 1 - r);
                    const int sxy = dy < 3 && dy <= dx ? (r < bh / 2 ? 2 + dy : SHOES_H - 3 - dy) * SHOES_W + 8
                        : dx < 3 ? (2 + r) * SHOES_W + 4 + dx : (2 + r) * SHOES_W + 8;
                    bar[(size_t)r * bw + c] = shoesPix[sxy];
                }
            int sx0 = SHOES_W, sx1 = -1;
            for (int y = 3; y < SHOES_H - 3; y++)
                for (int x = 8; x < SHOES_W - 5; x++)
                    if (shoesPix[y * SHOES_W + x] != shoesPix[y * SHOES_W + 8]) { sx0 = std::min(sx0, x); sx1 = std::max(sx1, x); }
            if (sx1 >= sx0)
            {
                const int at = (bw - (sx1 - sx0 + 1)) / 2 - sx0;
                for (int y = 3; y < SHOES_H - 3; y++)
                    for (int x = sx0; x <= sx1; x++)
                        if (shoesPix[y * SHOES_W + x] != shoesPix[y * SHOES_W + 8])
                            bar[(size_t)(y - 2) * bw + x + at] = shoesPix[y * SHOES_W + x];
            }
            // While running is off the game greys the face but leaves its border orange; here the
            // bar is all grey then: each of the border's oranges (the face's own while running is
            // on) the grey the face has in its place, as the bar looks while on but grey.
            if (!shoesOn)
            {
                const uint32_t top = shoesPix[10 * SHOES_W + 8], band = shoesPix[21 * SHOES_W + 8], low = shoesPix[30 * SHOES_W + 8];
                for (uint32_t& v : bar)
                {
                    const uint32_t c = v & 0xFFFFFF;
                    if (c == 0xBA6910) v = low;
                    else if (c == 0xEBAA59) v = top;
                    else if (c == 0xD38A30) v = band;
                }
            }
            const float w = bw * sc, h = bh * sc;
            const float x = panel.dx, y = panel.dy + panel.sh * sc + SHOES_GAP;
            shoesRect[0] = x; shoesRect[1] = y; shoesRect[2] = w; shoesRect[3] = h;
            // In pixels its left edge is the panel's, and it runs on to the view's edge when the
            // panel does (whatever the rounding); the outline as thick as the panel's, none past
            // the view's edge.
            int vx0, vx1;
            MergedViewColumns(outW, outH, vx0, vx1);
            const int ox = (int)(view.originX + x * view.unit), oy = (int)(view.originY + y * view.unit);
            int oe = (int)(view.originX + (x + w) * view.unit + 0.5f);
            if (oe >= vx1 - 2) oe = vx1;
            const int ow = oe - ox, oh = (int)(h * view.unit + 0.5f);
            const int t = std::max(1, (int)(view.unit * 6 / 8.0f + 0.5f));
            canvas.Fill(ox - t, oy - t, std::min(ow + 2 * t, vx1 - (ox - t)), oh + 2 * t, 0xFF282830u);
            const float k = sc * view.unit;
            for (int py = 0; py < oh; py++)
            {
                const int sy = std::min(bh - 1, (int)(py / k));
                for (int px = 0; px < ow; px++)
                    canvas.Fill(ox + px, oy + py, 1, 1, bar[(size_t)sy * bw + std::min(bw - 1, (int)(px / k))] | 0xFF000000u);
            }
            const int tsc = std::max(1, outH / 480);
            const std::string label = std::string("Y: Run ") + (shoesOn ? "on" : "off");
            const int tw = Canvas::TextWidth(label, tsc);
            const int lx = ox + (int)(w * view.unit / 2) - tw / 2;
            canvas.Fill(lx - 3 * tsc, oy + oh + t + 2 * tsc, tw + 6 * tsc, Canvas::TextHeight(tsc), 0xC0000000);
            canvas.Text(lx, oy + oh + t + 2 * tsc, label, tsc, 0xFFFFFFFF);
            overlayUsed = true;
        }
        // Platinum's Pokedex list: SEARCH, SWITCH and CHECK are touch buttons; Y, X and A press them.
        if (merged && !paused && g_ptDexBtns && !pads.Empty())
        {
            const Element* body = nullptr;
            for (const Element& e : scene.items)
                if (e.screen == 1 && e.sy > 0 && e.sw >= 120) { body = &e; break; }
            const int sc = std::max(1, outH / 360);
            for (int i = 0; body && i < 3; i++)
            {
                static const char* const names[] = { "Y", "X", "A" };
                static const int srcY[] = { 42, 88, 160 };
                const int cw = Canvas::TextWidth(names[i], sc) + 8 * sc, ch = Canvas::TextHeight(sc);
                const int ox = (int)(view.originX + (body->dx + 108 * body->scale) * view.unit);
                const int oy = (int)(view.originY + (body->dy + (srcY[i] - body->sy) * body->scale) * view.unit) - ch / 2;
                canvas.Fill(ox, oy, cw, ch, 0xFF000000);
                canvas.Text(ox + 4 * sc, oy, names[i], sc, 0xFFFFFFFF);
                overlayUsed = true;
            }
        }
        if (frame < toastUntil)
        {
            DrawMessage(canvas, toast);
            overlayUsed = true;
        }
        // (An achievement's celebration: its badge, title, points and rarity; or the game mastered.
        // One at a time, sliding up from the bottom, fading in and out.)
        {
            if (testUnlock && !testUnlockDone && frame > 30)
            {
                testUnlockDone = true;
                Achievements::Unlock u;
                u.title = "TEST ACHIEVEMENT";
                u.points = 50;
                u.rarity = 12.3f;
                if (const char* t = getenv("SSR_TEST_UNLOCK"); t && *t)
                {
                    if (!strncmp(t, "mastery", 7)) { u.mastery = true; u.title = "POKEMON TEST"; u.game = u.title; u.gamePoints = 900; u.gamePointsTotal = 1000; }
                    else u.title = t;
                }
                u.name = u.mastery ? std::string("Pok\xC3\xA9mon HeartGold Version") : u.title;
                unlockBanner.next.push_back(std::move(u));
            }
            if (unlockBanner.Draw(canvas)) overlayUsed = true;
        }
        } // (!menu.open)
        bool wantShot = !opt.shotDir.empty() &&
            (opt.shotAt.count(frame) || g_sceneShots.count(frame) || (opt.shotEvery && frame % opt.shotEvery == 0));
        if (wantShot) timingShot = true;
        if (wantShot && opt.shotLayers)
        {
            // BG0 red, BG1 green, BG2 blue, BG3 yellow, backdrop black, 3D magenta, sprites white.
            auto& r2d = static_cast<GPU2D::SoftRenderer&>(nds->GPU.GetRenderer2D());
            int topUnit = topUnitOf();
            std::vector<uint32_t> img(256 * 384);
            for (int scr = 0; scr < 2; scr++)
            {
                const u8* flags = r2d.LayerFlags[scr == 0 ? topUnit : 1 - topUnit];
                const u8* prio = r2d.ObjPrio[scr == 0 ? topUnit : 1 - topUnit];
                for (int i = 0; i < 256 * 192; i++)
                {
                    u8 f = flags[i];
                    uint32_t c = 0x000000;
                    switch (LayerClass(f))
                    {
                    // (sprites: white at priority 0, darker greys at 1-3)
                    case LAYER_OBJ: c = prio[i] == 0 ? 0xFFFFFF : prio[i] == 1 ? 0xC0C0C0 : prio[i] == 2 ? 0x909090 : 0x606060; break;
                    case LAYER_3D: c = 0xFF00FF; break;
                    case LAYER_BG0: c = 0xFF0000; break;
                    case LAYER_BG1: c = 0x00C000; break;
                    case LAYER_BG2: c = 0x0000FF; break;
                    case LAYER_BG3: c = 0xFFFF00; break;
                    default: break;
                    }
                    img[scr * 256 * 192 + i] = c;
                }
            }
            for (int scr = 0; scr < 2; scr++)
            {
                const u8* flags = r2d.LayerFlags[scr == 0 ? topUnit : 1 - topUnit];
                int hist[256] = {};
                for (int i = 0; i < 256 * 192; i++) hist[flags[i]]++;
                fprintf(stderr, "[layers] frame %u %s:", frame, scr == 0 ? "top" : "bottom");
                for (int v = 0; v < 256; v++)
                    if (hist[v]) fprintf(stderr, " %02x=%d", v, hist[v]);
                fprintf(stderr, "\n");
            }
            char lname[64];
            snprintf(lname, sizeof(lname), "/layers_%06u.png", frame);
            WritePNG(opt.shotDir + lname, img.data(), 256, 384);
        }
        if (wantShot && top && bot)
        {
            char name[64];
            snprintf(name, sizeof(name), "/frame_%06u.png", frame);
            if (opt.composeW > 0 && opt.composeH > 0)
            {
                if (opt.rawShots)
                {
                    std::vector<uint32_t> raw(256 * 384);
                    memcpy(raw.data(), top, 256 * 192 * 4);
                    memcpy(raw.data() + 256 * 192, bot, 256 * 192 * 4);
                    char rawName[64];
                    snprintf(rawName, sizeof(rawName), "/raw_%06u.png", frame);
                    WritePNG(opt.shotDir + rawName, raw.data(), 256, 384);
                }

                if (merged)
                {
                    takeWideImage();
                    // (A widened battle picture to be made beside the next frame: made now, for
                    // the picture; the drawing job then shows the same.)
                    if (battleRenderLater && BattleRender(battleWide, wideImage, 0)) battleRenderLater = false;
                    MergedCompose(scene, screenImages, opt.composeW, opt.composeH, shot, cfg.smooth, &wideImage);
                    MergedBlackBars(shot, opt.composeW, opt.composeH);
                }
                else Compose(layout, opt.composeW, opt.composeH, top, bot, shot);
                BlendCanvas(canvas, shot, opt.composeW, opt.composeH);
                WritePNG(opt.shotDir + name, shot.data(), opt.composeW, opt.composeH);
            }
            else
            {
                shot.resize(256 * 384);
                memcpy(shot.data(), top, 256 * 192 * 4);
                memcpy(shot.data() + 256 * 192, bot, 256 * 192 * 4);
                WritePNG(opt.shotDir + name, shot.data(), 256, 384);
            }
        }

        perfMark(2);
        // (Headless tests with pictures: the widened picture made every frame, as a window
        // makes it, not only for the frames photographed. A battle's widening moves on from
        // frame to frame, its wild Pokémon gliding out, and the pictures must show it as
        // played: #159 was only seen in a window.)
        if (opt.headless && merged && top && bot && opt.composeW && !wantShot && !opt.benchCompose)
            takeWideImage();
        if (opt.headless && opt.benchCompose && merged && top && bot && opt.composeW)
        {
            takeWideImage();
            MergedCompose(scene, screenImages, opt.composeW, opt.composeH, mergedImage, cfg.smooth, &wideImage);
            perfMark(3);
        }

        if (!opt.headless && top && bot)
        {
            // What the picture needs; drawn now, or with the pipeline while the next frame is
            // emulated (from copies of what that emulation overwrites).
            sceneMark(3);
            if (merged) takeWideImage();
            // (--log-sections: how much of the view's sides the widescreen picture leaves empty,
            // rows with nothing drawn at its left and right edges, in tenths, as it changes.)
            if (opt.logSections && merged && wideImage.pixels && wideImage.w > 0 && wideImage.h > 0)
            {
                static int lastEmpty = -1, lastFlat = -1;
                int empty = 0, flat = 0;
                const int side = std::max(4, wideImage.w / 10);
                for (int y = 0; y < wideImage.h; y++)
                {
                    const uint32_t* row = wideImage.pixels + (size_t)y * wideImage.w;
                    empty += !(row[0] >> 24) + !(row[wideImage.w - 1] >> 24);
                    // (A row whose outer tenth is one colour: drawn out, not the world.)
                    bool same = true;
                    for (int x = 1; x < side && same; x++) same = (row[x] & 0xFFFFFF) == (row[0] & 0xFFFFFF);
                    flat += same;
                }
                const int tenths = empty * 10 / (2 * wideImage.h), flatTenths = flat * 10 / wideImage.h;
                if (tenths != lastEmpty || flatTenths != lastFlat)
                    fprintf(stderr, "[wide] frame %u: sides %d/10 empty, left %d/10 one colour (scene %s)\n", frame, tenths, flatTenths, scene.name);
                lastEmpty = tenths;
                lastFlat = flatTenths;
            }
            sceneMark(4);
            DrawJob& job = ahead ? aheadJobs[(aheadHead + aheadCount) % 3] : pipelined ? pendingJob : nowJob;
            job.merged = merged;
            job.overlayUsed = overlayUsed;
            job.wantShot = wantShot && opt.windowShots;
            job.frameNo = frame;
            job.outW = outW;
            job.outH = outH;
            job.rects[0] = rects[0];
            job.rects[1] = rects[1];
            job.top = top;
            job.bot = bot;
            for (int s = 0; s < 7; s++) job.screens[s] = screenImages[s];
            job.scene = scene;
            job.wide = wideImage;
            job.battleRender = battleRenderLater;
            if (ahead)
            {
                job.Keep(false); // (the layer flags and edges: drawn over line by line)
                job.keepLater = true;
                job.valid = true;
                aheadCount++;
                perfMark(2);
            }
            else if (pipelined)
            {
                job.Keep(speed > 1);
                job.valid = true;
                perfMark(2);
            }
            else
                drawFrame(job);
        }

        if (!opt.stateSave.empty() && scriptClock == opt.stateSaveAt && !holdScript)
        {
            if (!WriteSnapshot(*nds, opt.stateSave, scriptClock)) fprintf(stderr, "snapshot failed\n");
        }

        if (!opt.noSave && frame % 120 == 0 && !FlushSave(opt.save))
            say("Save failed: check the SD card");
        if (!opt.noSave && frame && frame % (60 * 60 * 30) == 0) BackupSave(opt.save); // (about every half hour)
        if (opt.frames && scriptClock >= opt.frames) running = false;
        if (opt.stopAt && frame >= opt.stopAt)
        {
            if (!opt.stateSave.empty() && !WriteSnapshot(*nds, opt.stateSave, frame)) fprintf(stderr, "snapshot failed\n");
            running = false;
        }
    }

    // (The emulation thread is idle between frames: ended before anything else.)
    emuThread.Stop();
    if (timingFile) fclose(timingFile);

    // Shutting down. The save and the settings are written first, before anything that could
    // go wrong; each step is logged, so that a log shows how far it got if it ever stops.
    auto exitStep = [](const char* what) {
        fprintf(stderr, "[exit] %s\n", what);
        fflush(stderr);
    };
    exitStep("saving");
    if (!opt.noSave && !FlushSave(opt.save) && !opt.headless)
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Save failed",
            "Your latest progress could not be written reliably. Check disk space and save-folder permissions. Keep the save and .tmp files for recovery.", window);
#ifdef __SWITCH__
    // Closing the sound has now and then never returned on the Switch (the game hung at
    // "[exit] audio", in a test run with nothing else going on), QUIT after a save has frozen
    // the console with the log ending in a clean "[exit] done", and test runs have stopped
    // for good just after "[exit] saving". The save is written by now, so from here the
    // closing down is watched: if it has not finished within five seconds the program ends
    // without the rest (back to the HOME Menu rather than the Homebrew Menu; a test run's
    // next run still starts).
    exitDeadline = perfNow() + 5000;
#endif
    exitStep("achievements");
    Achievements::Stop();
    if (!opt.headless)
    {
        exitStep("pictures");
        if (overlayTex) { SDL_DestroyTexture(overlayTex); overlayTex = nullptr; }
        exitStep("settings");
        cfg.Save(opt.config);
    }
    Sampler::Stop();
    // The 3D render thread must be finished before anything it draws from is torn down.
    exitStep("3D render thread");
    if (auto* soft = dynamic_cast<melonDS::SoftRenderer*>(&nds->GPU.GetRenderer3D()))
        soft->SetThreaded(false, nds->GPU);
    // The widescreen picture may still be being drawn in the background: its threads read
    // data that is destroyed when the program ends (this crashed on exit now and then). Its
    // threads are ended here too, rather than by the program's own clean-up at the very end.
    exitStep("widescreen threads");
    ApplyDSGpu(*nds, false);
    melonDS::WideWait();
    melonDS::WideShutdown();
    melonDS::WideGpuStop();
    if (!WideGpuMarker.empty()) remove(WideGpuMarker.c_str());
    melonDS::Wide.Owner = nullptr;
#ifdef SSR_GPU3D
    // The graphics chip's renderer ends its thread and its OpenGL objects while EGL is still
    // up (SDL_Quit below can take it down).
    if (UseGpu3D)
    {
        exitStep("3D on the graphics chip");
        if (!Gpu3DMarker.empty()) remove(Gpu3DMarker.c_str());
        nds->GPU.GPU3D.SetCurrentRenderer(std::make_unique<melonDS::SoftRenderer>());
        UseGpu3D = false;
    }
#endif
    if (nds->GPU.GPU3D.InterpolationEnabled)
        fprintf(stderr, "[60fps] %u in-between frames drawn in %u frames\n", nds->GPU.GPU3D.InterpolatedFrames, frame);
    if (opt.countChanges) fprintf(stderr, "[changes] top screen changed on %u of %u frames\n", TopChanges, frame);
    if (opt.audioStats && AudioSamples)
        fprintf(stderr, "[audio] %llu samples, peak %d, rms %.1f\n", (unsigned long long)AudioSamples, AudioPeak,
            sqrt(AudioSumSq / AudioSamples));
    if (nds->ARM9.RecompEnable) rc_print_stats();
    if (!opt.headless)
    {
        if (audio)
        {
            exitStep("audio");
            SDL_PauseAudioDevice(audio, 1);
            SDL_ClearQueuedAudio(audio);
            SDL_CloseAudioDevice(audio);
        }
        exitStep("SDL");
        SDL_Quit();
    }
#ifdef __SWITCH__
    exitStep("console");
    nds.reset();
    exitFinished = true;
    exitWatch.join();
#endif
#ifdef __SWITCH__
    exitStep("finish");
    SwitchPlatform::Finish();
#endif
    exitStep("done");
    if (opt.lockstep)
    {
        if (TraceFailed) return 1;
        fprintf(stderr, "[lockstep] PASS: %u frames, every ARM9 instruction matched the interpreter\n", frame);
    }
    return 0;
}
