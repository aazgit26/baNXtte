// Nintendo Switch (homebrew, libnx) parts of the frontend: the ROM list and starting what is chosen.
// See switch_platform.h.
#ifdef __SWITCH__
#include "switch_platform.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

#include <switch.h>

#include "achievements.h"
#include "net_http.h" // (Achievements::ShutdownNetwork)
#include "rom_files.h"
#include "rom_list.h"

// How many chunks the program's SoulSilver tables have: none in a build made without that ROM.
extern const uint32_t rc_num_chunks;
bool rc_portable_knows(const char code[4]); // (runtime/recomp_api.h)

namespace SwitchPlatform
{
namespace
{
std::vector<std::string> g_args;
std::vector<char*> g_argv;
std::string g_self;       // this .nro, to start again
bool g_backToList = false;
// Set while a start with the JIT (and with its fast memory) has not yet run for a few seconds (JitStarted).
std::string g_jitMarker, g_fastMemMarker;

bool Exists(const std::string& path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

// Shows a message on the console's screen until + is pressed. Used only before SDL starts.
void ShowMessage(const std::string& text)
{
    fprintf(stderr, "%s\n", text.c_str());
    consoleInit(nullptr);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    printf("\n\n%s\n\n  Press + to exit.\n", text.c_str());
    while (appletMainLoop())
    {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        consoleUpdate(nullptr);
    }
    consoleExit(nullptr);
}

bool HeartSilver(const Roms::Game& g) { return IsGame(g.code, "IPGE") || IsGame(g.code, "IPKE"); }

// The game's function table, which its layouts follow, from the program's romfs. HeartGold and
// SoulSilver have theirs built in instead.
std::string FuncsPath(const Roms::Game& g)
{
    static const bool romfs = R_SUCCEEDED(romfsInit());
    const std::string builtIn = "romfs:/funcs/" + g.code + ".txt";
    return romfs && Exists(builtIn) ? builtIn : std::string();
}
// Why a ROM cannot be played, or empty.
std::string Problem(const Roms::Game& g)
{
    if (g.gba) return "";
    if (!g.known) return "Not a Pokemon DS game this plays (" + g.code + ").";
    if (HeartSilver(g))
        return rc_num_chunks > 0 && rc_portable_knows(g.code.c_str()) ? "" : "This build has no HeartGold/SoulSilver: build it with your SoulSilver ROM.";
    return FuncsPath(g).empty() ? "This build has no table for this version (" + g.code + ")." : "";
}

// The list on the screen, until a ROM is chosen: its index, or -1 for +. Drawn with libnx's
// framebuffer, before the game's own window exists.
int PickRom(const std::vector<Roms::Game>& games, int selected, const std::string& romsFolder)
{
    Framebuffer fb;
    if (R_FAILED(framebufferCreate(&fb, nwindowGetDefault(), 1280, 720, PIXEL_FORMAT_RGBA_8888, 2))) return -1;
    framebufferMakeLinear(&fb);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    hidInitializeTouchScreen();

    RomList list;
    std::vector<std::string> problems;
    for (const Roms::Game& g : games)
    {
        problems.push_back(Problem(g));
        list.rows.push_back({ g.Title(), problems.back().empty() });
    }
    list.romsFolder = romsFolder;
    list.selected = std::max(0, selected);
    Canvas canvas;
    canvas.Resize(1280, 720);
    auto show = [&]() {
        list.Draw(canvas);
        u32 stride;
        u32* out = (u32*)framebufferBegin(&fb, &stride);
        for (int y = 0; y < 720; y++)
        {
            const uint32_t* src = &canvas.px[(size_t)y * 1280];
            u32* dst = out + (size_t)y * (stride / 4);
            // (ARGB to the framebuffer's RGBA bytes.)
            for (int x = 0; x < 1280; x++)
            {
                const uint32_t p = src[x];
                dst[x] = 0xFF000000u | (p & 0xFF) << 16 | (p & 0xFF00) | (p >> 16 & 0xFF);
            }
        }
        framebufferEnd(&fb);
    };

    int result = -1, held = 0;
    bool touching = false, dirty = true;
    while (appletMainLoop())
    {
        padUpdate(&pad);
        const u64 down = padGetButtonsDown(&pad), now = padGetButtons(&pad);
        if (down & HidNpadButton_Plus) break;
        // (A direction held goes on by itself after a third of a second.)
        const int dir = now & HidNpadButton_AnyUp ? -1 : now & HidNpadButton_AnyDown ? 1 : now & HidNpadButton_AnyLeft ? -2 : now & HidNpadButton_AnyRight ? 2 : 0;
        held = dir ? held + 1 : 0;
        if (held == 1 || (held > 20 && held % 4 == 0))
        {
            list.Move(dir == 2 || dir == -2 ? dir / 2 * std::max(2, RomList::Visible(canvas)) : dir);
            dirty = true;
        }
        bool start = (down & HidNpadButton_A) != 0;
        HidTouchScreenState ts = {};
        const bool finger = hidGetTouchScreenStates(&ts, 1) && ts.count > 0;
        if (finger && !touching)
        {
            // (A tap on a ROM chooses it; on the chosen one, starts it.)
            const int row = list.RowAt(canvas, (int)ts.touches[0].y);
            if (row >= 0)
            {
                start = row == list.selected;
                list.selected = row;
                list.note.clear();
                dirty = true;
            }
        }
        touching = finger;
        if (start && list.selected < (int)games.size())
        {
            list.note = problems[list.selected];
            dirty = true;
            if (list.note.empty())
            {
                list.note = "Starting...";
                show();
                result = list.selected;
                break;
            }
        }
        if (dirty) show();
        else svcSleepThread(16666667);
        dirty = false;
    }
    framebufferClose(&fb);
    return result;
}

std::string ReadLine(const std::string& path)
{
    std::ifstream f(path);
    std::string line;
    std::getline(f, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    return line;
}

// The first start beside FullDex: its RetroAchievements login carried over, nothing else of its settings.
void BringLoginIn(const std::string& own, const std::string& fulldex)
{
    if (Exists(own) || !Exists(fulldex)) return;
    std::ifstream in(fulldex);
    std::ofstream out(own);
    std::string line;
    while (std::getline(in, line))
        if (line.rfind("ra=", 0) == 0 || line.rfind("ra_user=", 0) == 0 || line.rfind("ra_token=", 0) == 0) out << line << "\n";
}

// This program started again as it ends (by the Homebrew Menu's loader).
bool StartAgain()
{
    if (g_self.empty() || !envHasNextLoad()) return false;
    const std::string cmd = g_self.find(' ') == std::string::npos ? g_self : "\"" + g_self + "\"";
    const Result rc = envSetNextLoad(g_self.c_str(), cmd.c_str());
    fprintf(stderr, "[switch] starting again: 0x%x\n", (unsigned)rc);
    return R_SUCCEEDED(rc);
}
}

// (Called by libnx as the program ends, while its services are still there.)
extern "C" void userAppExit(void) { Achievements::ShutdownNetwork(); }

bool Start(int& argc, char**& argv)
{
    // The folder the .nro was started from (the Homebrew Menu passes its path).
    std::string dir = "sdmc:/switch/baNXtte";
    if (argc > 0 && argv[0] && strncmp(argv[0], "sdmc:/", 6) == 0)
    {
        g_self = argv[0];
        const size_t slash = g_self.find_last_of('/');
        if (slash > 5) dir = g_self.substr(0, slash);
    }
    mkdir(dir.c_str(), 0777);
    mkdir((dir + "/roms").c_str(), 0777);
    chdir(dir.c_str());

    // Messages go to banxtte.log; the last session's is kept, as a game and the list are a start each.
    const std::string log = dir + "/banxtte.log", lastLog = dir + "/banxtte-previous.log";
    remove(lastLog.c_str());
    rename(log.c_str(), lastLog.c_str());
    freopen(log.c_str(), "w", stderr);
    setvbuf(stderr, nullptr, _IOLBF, 0);
    setenv("SSR_PERF", "1", 0);

    // Started from the album (applet mode) a program gets a few hundred MB of memory; a game needs more.
    const AppletType type = appletGetAppletType();
    if (type != AppletType_Application && type != AppletType_SystemApplication)
    {
        ShowMessage("  This needs the console's full memory.\n"
                    "  Hold R while starting any game, then start this from there\n"
                    "  instead of from the album.");
        return false;
    }
    if (argc >= 2) return true; // (arguments given, as with nxlink: used as they are)

    std::vector<Roms::Game> games = Roms::Find(dir);
    const std::string lastPath = dir + "/banxtte-last.txt", startPath = dir + "/banxtte-start";
    const std::string last = ReadLine(lastPath);
    int chosen = -1;
    for (size_t i = 0; i < games.size(); i++)
        if (games[i].rom == last) chosen = (int)i;

    // A ROM chosen from the list is played in a fresh start of the program: the list's framebuffer leaves
    // something behind that makes putting each picture together three times slower. So the choice is
    // noted, the program starts again, and that start plays it without showing the list.
    const bool play = Exists(startPath);
    remove(startPath.c_str());
    if (!play || chosen < 0 || !Problem(games[chosen]).empty())
    {
        chosen = PickRom(games, chosen, dir.substr(5) + "/roms/"); // (without "sdmc:")
        if (chosen < 0) return false;
        std::ofstream(lastPath) << games[chosen].rom << "\n";
        std::ofstream(startPath) << "1\n";
        if (StartAgain()) return false;
        remove(startPath.c_str()); // (no loader to start it again: played now)
    }

    const std::string cfg = dir + "/banxtte.cfg";
    if (!Exists(cfg)) rename((dir + "/ds-wide.cfg").c_str(), cfg.c_str()); // (its name before it was baNXtte)
    BringLoginIn(cfg, dir + "/settings.cfg");
    if (games[chosen].gba)
    {
        // (Its save is found by the player, which reads the whole ROM anyway: gba_player.cpp.)
        g_args = { g_self.empty() ? "banxtte" : g_self, games[chosen].rom, "--config", cfg };
        for (std::string& a : g_args) g_argv.push_back(a.data());
        g_argv.push_back(nullptr);
        argc = (int)g_args.size();
        argv = g_argv.data();
        return true;
    }

    // (A ROM not yet checked is, now: a hack plays with a save of its own.)
    Roms::ConfirmHack(games, (size_t)chosen, Roms::SavesFolder(dir),
        [](const Roms::Game& g, const std::string& name) { return Roms::SavePath(g, name); });
    const Roms::Game& game = games[chosen];
    Roms::BringSaveIn(game);
    fprintf(stderr, "[switch] %s (%s%s), save %s\n", game.rom.c_str(), game.code.c_str(), game.hack ? ", a hack" : "", Roms::SavePath(game).c_str());

    g_args = { g_self.empty() ? "banxtte" : g_self, game.rom, "--save", Roms::SavePath(game), "--config", cfg };
    if (game.hack) g_args.push_back("--rom-hack");
    const bool heartSilver = HeartSilver(game);
    const std::string funcsPath = heartSilver ? std::string() : FuncsPath(game);
    const bool funcs = !funcsPath.empty();
    if (funcs)
    {
        g_args.push_back("--funcs");
        g_args.push_back(funcsPath);
    }
    struct stat st;
#ifdef JIT_ENABLED
    if (funcs || heartSilver)
    {
        // melonDS's JIT (code translated for the Switch's processor as it runs), unless the
        // L is held while the game starts, or the last start with the JIT never got going (a
        // file made before the start and removed a few seconds into the game says so).
        // Fast memory (the DS's memory mapped where the JIT's code reads it directly, see
        // melonDS/src/ARMJIT_Memory.cpp) likewise: if a start with it did not get going, the
        // next start goes without it, and the one after tries it again.
        bool jit = true, fastMem = true;
        PadState pad;
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeDefault(&pad);
        padUpdate(&pad);
        if (jit && (padGetButtons(&pad) & HidNpadButton_L))
        {
            jit = false;
            fprintf(stderr, "[switch] L held: the interpreter this time\n");
        }
        const std::string marker = dir + "/banxtte-jit", fastMemMarker = dir + "/banxtte-fastmem";
        if (stat(fastMemMarker.c_str(), &st) == 0)
        {
            // (Fast memory is the likelier cause, so the JIT stays on this time.)
            remove(fastMemMarker.c_str());
            remove(marker.c_str());
            if (jit && fastMem)
            {
                fastMem = false;
                fprintf(stderr, "[switch] the last start with fast memory did not get going: "
                    "the JIT without it this time\n");
            }
        }
        if (jit && stat(marker.c_str(), &st) == 0)
        {
            jit = false;
            remove(marker.c_str());
            fprintf(stderr, "[switch] the last start with the JIT did not get going: the interpreter this time\n");
        }
        if (jit)
        {
            if (FILE* f = fopen(marker.c_str(), "wb")) fclose(f);
            g_jitMarker = marker;
            if (fastMem)
            {
                if (FILE* f = fopen(fastMemMarker.c_str(), "wb")) fclose(f);
                g_fastMemMarker = fastMemMarker;
            }
        }
        // (Read by the core, melonDS/src/ARMJIT_Memory.cpp, and by MakeConsole.)
        if (!fastMem) setenv("SSR_JIT_NOFASTMEM", "1", 1);
        g_args.push_back(jit ? "--jit" : "--interp");
    }
#else
    if (funcs) g_args.push_back("--interp");
#endif
    for (std::string& a : g_args) g_argv.push_back(a.data());
    g_argv.push_back(nullptr);
    argc = (int)g_args.size();
    argv = g_argv.data();
    return true;
}

void BackToList() { g_backToList = true; }

bool LocalCalendar(int64_t timestamp, std::tm& calendar)
{
    if (timestamp < 0) return false;
    TimeCalendarTime cal;
    TimeCalendarAdditionalInfo info;
    if (R_FAILED(timeToCalendarTimeWithMyRule(static_cast<u64>(timestamp), &cal, &info))) return false;
    calendar = {};
    calendar.tm_year = (int)cal.year - 1900;
    calendar.tm_mon = (int)cal.month - 1;
    calendar.tm_mday = cal.day;
    calendar.tm_hour = cal.hour;
    calendar.tm_min = cal.minute;
    calendar.tm_sec = cal.second;
    calendar.tm_wday = (int)info.wday;
    calendar.tm_yday = (int)info.yday;
    calendar.tm_isdst = info.DST ? 1 : 0;
    return true;
}

bool LocalTime(int& year, int& month, int& day, int& hour, int& minute, int& second)
{
    // newlib's localtime() gives UTC here; use the console's configured zone.
    u64 now = 0;
    if (R_FAILED(timeGetCurrentTime(TimeType_UserSystemClock, &now))) return false;
    std::tm calendar {};
    if (!LocalCalendar(static_cast<int64_t>(now), calendar)) return false;
    year = calendar.tm_year + 1900;
    month = calendar.tm_mon + 1;
    day = calendar.tm_mday;
    hour = calendar.tm_hour;
    minute = calendar.tm_min;
    second = calendar.tm_sec;
    return true;
}

static Thread g_emuThread;

bool StartThread(void (*entry)(void*), void* arg)
{
    if (R_FAILED(threadCreate(&g_emuThread, entry, arg, nullptr, 0x400000, 0x2C, 0))) return false;
    if (R_FAILED(threadStart(&g_emuThread)))
    {
        threadClose(&g_emuThread);
        return false;
    }
    return true;
}

void JoinThread()
{
    threadWaitForExit(&g_emuThread);
    threadClose(&g_emuThread);
}

void MoveMainThread()
{
    const Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 1 << 2);
    fprintf(stderr, "[switch] main thread to core 2: 0x%x\n", (unsigned)rc);
}

void JitStarted()
{
    if (!g_fastMemMarker.empty())
    {
        remove(g_fastMemMarker.c_str());
        g_fastMemMarker.clear();
    }
    if (g_jitMarker.empty()) return;
    remove(g_jitMarker.c_str());
    g_jitMarker.clear();
    fprintf(stderr, "[switch] the JIT is running\n");
}

void ForceExit()
{
    fflush(stderr);
    svcExitProcess();
    for (;;) {}
}

extern "C" void SsrJitRelease();

static bool g_fastNow = false, g_fastUsable = true;
static u32 g_fastBefore = 0;
void FastClock(bool on)
{
    // (One clock session at a time, closed straight away, and only when fast forward starts or
    // stops: pcv stops the console when it runs out of sessions, see the test log's clocks.)
    bool& now = g_fastNow; bool& usable = g_fastUsable;
    u32& before = g_fastBefore;
    if (on == now || !usable) return;
    now = on;
    if (!hosversionAtLeast(8, 0, 0) || R_FAILED(clkrstInitialize())) { usable = false; return; }
    ClkrstSession s;
    if (R_SUCCEEDED(clkrstOpenSession(&s, PcvModuleId_CpuBus, 3)))
    {
        const u32 fast = 1785000000;
        if (on)
        {
            u32 cur = 0;
            if (R_SUCCEEDED(clkrstGetClockRate(&s, &cur)) && cur && cur < fast && R_SUCCEEDED(clkrstSetClockRate(&s, fast)))
            {
                before = cur;
                fprintf(stderr, "[clock] processor %u -> 1785 MHz\n", cur / 1000000);
            }
        }
        else if (before)
        {
            clkrstSetClockRate(&s, before);
            fprintf(stderr, "[clock] processor back to %u MHz\n", before / 1000000);
            before = 0;
        }
        clkrstCloseSession(&s);
    }
    // The memory at 1600 MHz too (handheld has it at 1331; docked it is 1600 already), as the old
    // CPU BOOST had it: the emulation reads and writes a lot of memory.
    static u32 memBefore = 0;
    if (R_SUCCEEDED(clkrstOpenSession(&s, PcvModuleId_EMC, 3)))
    {
        const u32 fastMem = 1600000000;
        if (on)
        {
            u32 cur = 0;
            if (R_SUCCEEDED(clkrstGetClockRate(&s, &cur)) && cur && cur < fastMem && R_SUCCEEDED(clkrstSetClockRate(&s, fastMem)))
            {
                memBefore = cur;
                fprintf(stderr, "[clock] memory %u -> 1600 MHz\n", cur / 1000000);
            }
        }
        else if (memBefore)
        {
            clkrstSetClockRate(&s, memBefore);
            fprintf(stderr, "[clock] memory back to %u MHz\n", memBefore / 1000000);
            memBefore = 0;
        }
        clkrstCloseSession(&s);
    }
    clkrstExit();
}

void FastClockCheck()
{
    // (Every 10 seconds at most, one session closed straight away, as FastClock.)
    if (!g_fastNow || !g_fastUsable || !hosversionAtLeast(8, 0, 0) || R_FAILED(clkrstInitialize())) return;
    ClkrstSession s;
    if (R_SUCCEEDED(clkrstOpenSession(&s, PcvModuleId_CpuBus, 3)))
    {
        const u32 fast = 1785000000;
        u32 cur = 0;
        if (R_SUCCEEDED(clkrstGetClockRate(&s, &cur)) && cur && cur < fast && R_SUCCEEDED(clkrstSetClockRate(&s, fast)))
        {
            if (!g_fastBefore) g_fastBefore = cur;
            fprintf(stderr, "[clock] processor was %u MHz again: 1785 MHz\n", cur / 1000000);
        }
        clkrstCloseSession(&s);
    }
    clkrstExit();
}

void Finish()
{
    FastClock(false);
    JitStarted();    // (an ordinary exit: the JIT did start)
    SsrJitRelease(); // (its code memory given back: without that the loader cannot start this again)
    if (g_backToList) StartAgain();
    fflush(stderr);
}
}
#endif
