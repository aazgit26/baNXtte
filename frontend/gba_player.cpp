// See gba_player.h.
#include "gba_player.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <vector>

#include <SDL2/SDL.h>

#include <mgba/flags.h>
#include <mgba/core/config.h>
#include <mgba/core/core.h>
#include <mgba/core/log.h>
#include <mgba/internal/gba/gba.h>
#include <mgba-util/audio-buffer.h>
#include <mgba-util/audio-resampler.h>
#include <mgba-util/vfs.h>

#include "achievements.h"
#include "canvas.h"
#include "fast_forward_audio.h"
#include "gba_rom.h"
#include "input.h"
#include "messages.h"
#include "pause_menu.h"
#include "save_backups.h"
#include "settings.h"
#ifdef __SWITCH__
#include "switch_platform.h"
#endif

namespace GbaPlayer
{
namespace
{
constexpr int GbaW = 240, GbaH = 160;
constexpr int MaxExtra = 112; // columns added at each side: the most the widescreen patches support
constexpr int MaxW = GbaW + 2 * MaxExtra;
constexpr double Fps = 60.0;  // (the GBA's 59.73, run at the screen's rate)

void Quiet(struct mLogger*, int, enum mLogLevel level, const char* format, va_list args)
{
    if (!(level & mLOG_FATAL)) return;
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
}
struct mLogger g_quiet = { Quiet, nullptr };

// The GBA's memory as RetroAchievements numbers it: the internal work RAM, the external, the save.
uint32_t ReadMemory(void* userdata, uint32_t address, uint8_t* buffer, uint32_t bytes)
{
    auto* core = (struct mCore*)userdata;
    if (!core || !core->board) return 0;
    auto* gba = (struct GBA*)core->board;
    const uint8_t* const iwram = (const uint8_t*)gba->memory.iwram;
    const uint8_t* const ewram = (const uint8_t*)gba->memory.wram;
    const struct GBASavedata& sd = gba->memory.savedata;
    // (Flash: the bank the game has in view, as on the GBA.)
    const uint8_t* const save = sd.currentBank ? sd.currentBank : sd.data;
    const uint32_t saveSize = sd.currentBank ? 0x10000 : sd.data ? (uint32_t)std::min<size_t>(GBASavedataSize(&sd), 0x10000) : 0;
    uint32_t n = 0;
    for (; n < bytes; n++)
    {
        const uint32_t a = address + n;
        if (a < 0x8000 && iwram) buffer[n] = iwram[a];
        else if (a >= 0x8000 && a < 0x48000 && ewram) buffer[n] = ewram[a - 0x8000];
        else if (a >= 0x48000 && a - 0x48000 < saveSize) buffer[n] = save[a - 0x48000];
        else break;
    }
    return n;
}

struct Sound
{
    SDL_AudioDeviceID device = 0;
    SDL_AudioSpec have{};
    struct mAudioBuffer out{};
    struct mAudioResampler resampler{};
    std::vector<int16_t> samples;
    FastForwardAudio fast;
    bool wasFast = false;

    void Open()
    {
        SDL_AudioSpec want{};
        want.freq = 48000;
        want.format = AUDIO_S16SYS;
        want.channels = 2;
#ifdef __SWITCH__
        want.samples = 2048; // (with 512 its sound thread ran dry: FullDex)
#else
        want.samples = 512;
#endif
        device = SDL_OpenAudioDevice(nullptr, 0, &want, &have, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
        if (!device)
        {
            fprintf(stderr, "[gba] no sound: %s\n", SDL_GetError());
            return;
        }
        mAudioBufferInit(&out, 16384, 2);
        mAudioResamplerInit(&resampler, mINTERPOLATOR_SINC);
        samples.resize(16384 * 2);
        SDL_PauseAudioDevice(device, 0);
    }
    void Pause(bool on)
    {
        if (!device) return;
        SDL_PauseAudioDevice(device, on);
        if (on) SDL_ClearQueuedAudio(device);
    }
    void Close()
    {
        if (!device) return;
        SDL_CloseAudioDevice(device);
        mAudioResamplerDeinit(&resampler);
        mAudioBufferDeinit(&out);
        device = 0;
    }
    // After each frame: what it made, at the device's rate, bent by up to half a percent to keep
    // the device's queue about four frames long.
    void Frame(struct mCore* core, bool ff)
    {
        struct mAudioBuffer* made = core->getAudioBuffer(core);
        if (!device)
        {
            mAudioBufferClear(made);
            return;
        }
        if (ff != wasFast) fast.Clear();
        wasFast = ff;
        const double frame = have.freq / Fps * 4, queued = SDL_GetQueuedAudioSize(device);
        const double target = std::max(frame * 4, have.samples * 8.0);
        const double bend = ff ? 0 : std::clamp((target - queued) / target * 0.005, -0.005, 0.005);
        const double ratio = mCoreCalculateFramerateRatio(core, Fps); // (59.73 / 60)
        mAudioResamplerSetSource(&resampler, made, core->audioSampleRate(core) / ratio, true);
        mAudioResamplerSetDestination(&resampler, &out, have.freq * (1 + bend));
        mAudioResamplerProcess(&resampler);
        const int room = (int)samples.size() / 2;
        int n = (int)mAudioBufferRead(&out, samples.data(), room);
        if (ff)
        {
            fast.Push(samples.data(), n, have.freq);
            n = fast.PullFrames(samples.data(), std::min((int)std::max(0.0, (target * 1.5 - queued) / 4), room), have.freq);
        }
        if (n > 0 && queued < std::max(frame * 10, target * 3)) SDL_QueueAudio(device, samples.data(), (Uint32)n * 4);
    }
};

// The picture, its pixels square and sharp: enlarged a whole number of times, then smoothly to the screen's size.
struct Screen
{
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_Texture *picture = nullptr, *big = nullptr, *overlay = nullptr;
    int bigScale = 0, overlayW = 0, overlayH = 0;
    int w = 1280, h = 720;

    bool Open()
    {
        if (!getenv("SDL_RENDER_DRIVER")) SDL_SetHint(SDL_HINT_RENDER_DRIVER, "opengles2");
#ifdef __SWITCH__
        const Uint32 flags = SDL_WINDOW_FULLSCREEN_DESKTOP;
#else
        const Uint32 flags = SDL_WINDOW_RESIZABLE;
#endif
        window = SDL_CreateWindow("baNXtte", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, w, h, flags);
        if (!window) return false;
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC | SDL_RENDERER_TARGETTEXTURE);
        if (!renderer) renderer = SDL_CreateRenderer(window, -1, 0);
        if (!renderer) return false;
        picture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, MaxW, GbaH);
        SDL_GetRendererOutputSize(renderer, &w, &h);
        return picture != nullptr;
    }
    void Close()
    {
        for (SDL_Texture* t : { picture, big, overlay })
            if (t) SDL_DestroyTexture(t);
        if (renderer) SDL_DestroyRenderer(renderer);
        if (window) SDL_DestroyWindow(window);
    }
    // How many columns at each side make the GBA's picture the screen's shape.
    int Extra() const { return std::clamp((int)std::lround((GbaH * (double)w / h - GbaW) / 2), 0, MaxExtra); }

    void Game(const uint32_t* px, int pw, bool fresh)
    {
        const SDL_Rect from = { 0, 0, pw, GbaH };
        if (fresh) SDL_UpdateTexture(picture, &from, px, MaxW * 4);
        const double scale = std::min((double)w / pw, (double)h / GbaH);
        SDL_Rect to = { 0, 0, (int)std::lround(pw * scale), (int)std::lround(GbaH * scale) };
        // (A pixel or two short of an edge, as 284 columns are on a 16:9 screen: to the edge.)
        if (w - to.w <= w / 100) to.w = w;
        to.x = (w - to.w) / 2;
        to.y = (h - to.h) / 2;
        const int n = std::clamp((int)std::ceil(scale), 1, 8);
        if (!big || bigScale != n)
        {
            if (big) SDL_DestroyTexture(big);
            big = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, MaxW * n, GbaH * n);
            if (big) SDL_SetTextureScaleMode(big, SDL_ScaleModeLinear);
            bigScale = n;
            fresh = true;
        }
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_SetTextureScaleMode(picture, SDL_ScaleModeNearest);
        if (big)
        {
            const SDL_Rect enlarged = { 0, 0, pw * n, GbaH * n };
            SDL_SetRenderTarget(renderer, big);
            SDL_RenderClear(renderer);
            SDL_RenderCopy(renderer, picture, &from, &enlarged);
            SDL_SetRenderTarget(renderer, nullptr);
            SDL_RenderClear(renderer);
            SDL_RenderCopy(renderer, big, &enlarged, &to);
        }
        else
        {
            SDL_RenderClear(renderer);
            SDL_RenderCopy(renderer, picture, &from, &to);
        }
    }
    void Over(const Canvas& c, bool fresh)
    {
        if (!overlay || overlayW != c.w || overlayH != c.h)
        {
            if (overlay) SDL_DestroyTexture(overlay);
            overlay = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, c.w, c.h);
            if (!overlay) return;
            SDL_SetTextureBlendMode(overlay, SDL_BLENDMODE_BLEND);
            overlayW = c.w;
            overlayH = c.h;
            fresh = true;
        }
        if (fresh) SDL_UpdateTexture(overlay, nullptr, c.px.data(), c.w * 4);
        SDL_RenderCopy(renderer, overlay, nullptr, nullptr);
    }
    void Save(const std::string& path)
    {
        SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
        if (!s) return;
        SDL_RenderReadPixels(renderer, nullptr, s->format->format, s->pixels, s->pitch);
        SDL_SaveBMP(s, path.c_str());
        SDL_FreeSurface(s);
    }
};

// The GBA's buttons. + is the pause menu, as in the DS games, so START and SELECT are X and Y: where the
// DS games have their menu and the registered item. - is SELECT too.
uint32_t GameKeys(const PadState& p)
{
    uint32_t k = PadKeys(p, true) & ~(1u << KEY_START | 1u << KEY_X | 1u << KEY_Y);
    if (p.btn[PAD_X]) k |= 1u << KEY_START;
    if (p.btn[PAD_Y]) k |= 1u << KEY_SELECT;
    return k;
}

void MergeScript(const std::vector<ScriptEvent>& script, uint32_t frame, PadState& ps)
{
    for (const ScriptEvent& e : script)
    {
        if (frame < e.start || frame > e.end) continue;
        for (int i = 0; i < PAD_COUNT; i++) ps.btn[i] |= (e.padButtons >> i & 1) != 0;
        if (e.lx) ps.lx = e.lx;
        if (e.ly) ps.ly = e.ly;
        if (e.rt) ps.rt = e.rt;
    }
}
}

int Play(const Options& o, bool& toList)
{
    toList = false;
    // ---- the ROM and its save
    std::vector<uint8_t> rom;
    if (!RomHacks::ReadAll(o.rom, rom, 32u << 20) || rom.size() < 0xC0)
    {
        fprintf(stderr, "[gba] cannot read %s\n", o.rom.c_str());
        return 1;
    }
    const GbaRom::Game game = GbaRom::Identify(o.rom, rom);
    const std::string fingerprint = Achievements::FingerprintGba(rom); // (of the ROM as sold: the patch is not part of it)
    const size_t slash = o.config.find_last_of('/');
    const std::string folder = slash == std::string::npos ? "." : o.config.substr(0, slash);
    std::string save = o.save;
    if (save.empty())
    {
        RomHacks::MakeDir(folder + "/saves");
        save = folder + "/saves/" + game.saveName;
        GbaRom::BringSaveIn(o.rom, save);
    }
    bool wide = game.wide != nullptr;
    if (wide)
    {
        std::vector<uint8_t> patched = rom;
        wide = GbaRom::ApplyIps(patched, game.wide->ips, game.wide->ipsSize);
        if (wide) rom.swap(patched);
    }
    fprintf(stderr, "[gba] %s, save %s, widescreen: %s\n", o.rom.c_str(), save.c_str(), wide ? game.wide->name : game.why.c_str());
    if (!o.noSave) BackupSave(save);

    // ---- the window, the sound, the controllers
    Settings cfg;
    cfg.ds = false;
    cfg.Load(o.config, save);
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0)
    {
        fprintf(stderr, "[gba] SDL: %s\n", SDL_GetError());
        return 1;
    }
    Screen screen;
    if (!screen.Open())
    {
        fprintf(stderr, "[gba] no window: %s\n", SDL_GetError());
        screen.Close();
        SDL_Quit();
        return 1;
    }
#ifdef __SWITCH__
    SDL_ShowCursor(SDL_DISABLE);
#endif
    Pads pads;
    for (int i = 0; i < SDL_NumJoysticks(); i++) pads.Open(i);

    // ---- the console
    mLogSetDefaultLogger(&g_quiet);
    struct mCore* core = mCoreCreate(mPLATFORM_GBA);
    if (!core || !core->init(core))
    {
        fprintf(stderr, "[gba] the core did not start\n");
        screen.Close();
        SDL_Quit();
        return 1;
    }
    std::vector<uint32_t> video((size_t)MaxW * GbaH, 0xFF000000u);
    int extra = -1;
    mCoreInitConfig(core, nullptr);
    struct mCoreOptions opts{};
    opts.useBios = false; // (mGBA's own stands in for the GBA's)
    opts.skipBios = true;
    opts.volume = 0x100;
    opts.sampleRate = 48000;
    opts.audioBuffers = 4096;
    mCoreConfigLoadDefaults(&core->config, &opts);
    mCoreConfigSetDefaultValue(&core->config, "idleOptimization", "detect");
    extra = wide ? screen.Extra() : 0;
    mCoreConfigSetIntValue(&core->config, "gba.wideExtra", extra);
    mCoreLoadConfig(core);
    core->setVideoBuffer(core, (mColor*)video.data(), MaxW);
    core->setAudioBufferSize(core, 4096);
    struct VFile* file = VFileMemChunk(rom.data(), rom.size());
    if (!file || !core->loadROM(core, file))
    {
        fprintf(stderr, "[gba] not a ROM the core takes\n");
        mCoreConfigDeinit(&core->config);
        core->deinit(core);
        screen.Close();
        SDL_Quit();
        return 1;
    }
    rom.clear();
    rom.shrink_to_fit(); // (the core has its copy)
    std::string message;
    uint32_t messageUntil = 0;
    if (!o.noSave)
    {
        struct VFile* sv = VFileOpen(save.c_str(), O_CREAT | O_RDWR);
        if (!sv || !core->loadSave(core, sv))
        {
            fprintf(stderr, "[gba] the save %s cannot be opened\n", save.c_str());
            message = "The save file cannot be opened: nothing will be saved.";
            messageUntil = 600;
        }
    }
    core->reset(core);
    Sound sound;
    sound.Open();

    // ---- RetroAchievements
    Achievements::SetBadgeFolder(folder + "/ra-badges");
    const bool ra = Achievements::Available();
    if (ra)
    {
        Achievements::BeginSession(&cfg.ra, std::string("baNXtte/") + SSR_RA_VERSION, [&]() { cfg.Save(o.config); });
        Achievements::SetGameMemory(ReadMemory, core, fingerprint);
    }

    const std::vector<ScriptEvent> script = o.script.empty() ? std::vector<ScriptEvent>() : LoadScript(o.script);
    PauseMenu menu;
    menu.ds = false;
    Canvas canvas;
    UnlockBanner banner;
    std::string drawnMenu;
    PadState was;
    int held[4] = {};
    bool running = true, swallow = true, hadOverlay = false;
    const double tick = 1.0 / (double)SDL_GetPerformanceFrequency();
    double next = SDL_GetPerformanceCounter() * tick;

    for (uint32_t frame = 0; running; frame++)
    {
        PauseMenu::Input in;
        bool toggle = false;
        uint32_t taps = 0; // (pressed and let go between two frames)
        SDL_Event e;
        while (SDL_PollEvent(&e))
        {
            if (e.type == SDL_QUIT) running = false;
            else if (e.type == SDL_JOYDEVICEADDED || e.type == SDL_CONTROLLERDEVICEADDED) pads.Open(e.jdevice.which);
            else if (e.type == SDL_JOYDEVICEREMOVED && pads.Close(e.jdevice.which))
            {
                if (pads.Empty() && !menu.open) toggle = true; // (nobody at the controls)
            }
            else if (e.type == SDL_FINGERDOWN && menu.open)
            {
                in.tapX = (int)(e.tfinger.x * screen.w);
                in.tapY = (int)(e.tfinger.y * screen.h);
            }
            else if (e.type == SDL_CONTROLLERBUTTONDOWN && e.cbutton.button < PAD_COUNT)
            {
                int b = e.cbutton.button;
#ifdef __SWITCH__
                static const int labelled[] = { PAD_B, PAD_A, PAD_Y, PAD_X }; // (as ReadPad)
                if (b <= PAD_Y) b = labelled[b];
#endif
                taps |= 1u << b;
            }
        }
        SDL_GetRendererOutputSize(screen.renderer, &screen.w, &screen.h);
        canvas.Resize(screen.w, screen.h);

        // ---- the buttons, and the pause menu
        PadState ps = ReadPad(pads);
        for (int i = 0; i < PAD_COUNT; i++) ps.btn[i] |= (taps >> i & 1) != 0;
        MergeScript(script, frame, ps);
        const auto pressed = [&](int b) { return ps.btn[b] && !was.btn[b]; };
        toggle |= pressed(PAD_START);
        if (menu.open)
        {
            const bool now[4] = { ps.btn[PAD_UP] || ps.ly < -0.5f, ps.btn[PAD_DOWN] || ps.ly > 0.5f,
                                  ps.btn[PAD_LEFT] || ps.lx < -0.5f, ps.btn[PAD_RIGHT] || ps.lx > 0.5f };
            bool* const go[4] = { &in.up, &in.down, &in.left, &in.right };
            for (int i = 0; i < 4; i++)
            {
                held[i] = now[i] ? held[i] + 1 : 0;
                *go[i] = held[i] == 1 || (held[i] > 24 && held[i] % 4 == 0);
            }
            in.a = pressed(PAD_A);
            in.b = pressed(PAD_B);
            in.x = pressed(PAD_X);
            in.minus = pressed(PAD_BACK);
            in.plus = toggle;
            menu.raOn = cfg.ra.on;
            switch (menu.Update(in, canvas))
            {
            case PauseMenu::Action::Close:
                menu.Close();
                swallow = true;
                sound.Pause(false);
                break;
            case PauseMenu::Action::AchievementsOn:
                if (!ra) break;
                Achievements::SetOn(!cfg.ra.on);
                cfg.Save(o.config);
                break;
            case PauseMenu::Action::LogIn:
                Achievements::Login(menu.user, menu.typed);
                menu.Forget();
                break;
            case PauseMenu::Action::LogOut: Achievements::Logout(); break;
            case PauseMenu::Action::RomList:
                toList = true;
                running = false;
                break;
            default: break;
            }
            menu.raOn = cfg.ra.on;
        }
        else if (toggle)
        {
            menu.raOn = cfg.ra.on;
            menu.Open();
            drawnMenu.clear();
            std::fill(held, held + 4, 1 << 20); // (a direction held since before goes nowhere until pressed again)
            sound.Pause(true);
        }
        was = ps;
        // (What closed the menu, or started the game from the list, is not the game's.)
        bool any = false;
        for (bool b : ps.btn) any |= b;
        if (!any) swallow = false;

        // ---- the game
        const bool fast = !menu.open && !swallow && ps.rt > 0.5f;
#ifdef __SWITCH__
        SwitchPlatform::FastClock(fast);
#endif
        if (!menu.open && running)
        {
            const int want = wide ? screen.Extra() : 0;
            if (want != extra)
            {
                extra = want;
                mCoreConfigSetIntValue(&core->config, "gba.wideExtra", extra);
                core->reloadConfigOption(core, "gba.wideExtra", nullptr);
            }
            core->setKeys(core, swallow ? 0 : GameKeys(ps));
            for (int i = 0; i < (fast ? cfg.fastSpeed : 1); i++)
            {
                core->runFrame(core);
                if (ra) Achievements::DoFrame();
                sound.Frame(core, fast);
            }
            for (int y = 0; y < GbaH; y++) // (its colours come without alpha)
                for (int x = 0; x < GbaW + 2 * extra; x++) video[(size_t)y * MaxW + x] |= 0xFF000000u;
        }
        if (ra) Achievements::Pump(menu.open);
        if (frame >= messageUntil && Achievements::PopMessage(message)) messageUntil = frame + 120;

        // ---- the picture
        screen.Game(video.data(), GbaW + 2 * extra, !menu.open);
        if (menu.open)
        {
            const std::string key = menu.Key() + "\n" + std::to_string(canvas.w);
            const bool fresh = key != drawnMenu;
            if (fresh)
            {
                canvas.Clear();
                menu.Draw(canvas);
                drawnMenu = key;
            }
            screen.Over(canvas, fresh);
            hadOverlay = true;
        }
        else
        {
            if (hadOverlay) canvas.Clear();
            hadOverlay = false;
            if (frame < messageUntil) { DrawMessage(canvas, message); hadOverlay = true; }
            if (banner.Draw(canvas)) hadOverlay = true;
            if (hadOverlay) screen.Over(canvas, true);
        }
        if (!o.shotDir.empty() && o.shotEvery && frame % o.shotEvery == 0)
        {
            char name[32];
            snprintf(name, sizeof name, "/gba-%05u.bmp", frame);
            screen.Save(o.shotDir + name);
        }
        SDL_RenderPresent(screen.renderer);
        // 60 a second: the screen's refresh sees to it (vsync), or this does where that is faster or missing.
        next += 1.0 / Fps;
        const double now = SDL_GetPerformanceCounter() * tick;
        if (next - now > 0.002) SDL_Delay((Uint32)((next - now) * 1000));
        else if (now - next > 1.0 / Fps) next = now;
        if (o.frames && frame + 1 >= o.frames) running = false;
    }

    // ---- the end: the save written first
#ifdef __SWITCH__
    SwitchPlatform::FastClock(false);
#endif
    if (ra) Achievements::EndSession();
    mCoreConfigDeinit(&core->config);
    core->unloadROM(core);
    core->deinit(core);
    sound.Close();
    screen.Close();
    SDL_Quit();
    return 0;
}
}
