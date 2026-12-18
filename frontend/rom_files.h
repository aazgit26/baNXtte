// The ROMs: which files are games this can play, and which save belongs to each DS game (gba_rom.h: the GBA ones). The rules for
// saves are FullDex's own (its launcher.h), kept as they were so that saves made with it carry on:
//   a clean game plays with its game's save (saves/black2.sav);
//   a ROM hack, or a second dump of the same game, gets one of its own (saves/hack-<file name>.sav),
//   so that two ROMs never write over each other's progress.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <string>
#include <vector>
#include <dirent.h>
#include <sys/stat.h>

#include "gamecode.h"
#include "regional_profiles.h"
#include "romhacks.h"

namespace Roms
{
struct Game
{
    std::string rom;      // the ROM's full path
    std::string folder;   // the program's folder: its saves are in saves/ there
    std::string code;     // the game code, e.g. IREO
    std::string saveName; // e.g. black2.sav
    bool known = false;   // one of the games this plays
    bool hack = false;    // a modified ROM of one: a save of its own, not the game's (baseSave)
    std::string baseSave;
    bool hasSave = false;
    bool gba = false;     // a GBA game: all it has here is rom and folder
    // As listed: the file's name without .nds or .gba.
    std::string Title() const { return RomHacks::Stem(rom); }
};

struct KnownGame
{
    const char* code;
    const char* name;
    const char* save;
};
inline const std::vector<KnownGame>& KnownGames()
{
    static const std::vector<KnownGame> games = [] {
    std::vector<KnownGame> list = {
        { "IRBO", "Pokemon Black", "black.sav" },
        { "IRBS", "Pokemon Black (ES)", "black-es.sav" },
        { "IRBF", "Pokemon Black (FR)", "black-fr.sav" },
        { "IRAO", "Pokemon White", "white.sav" },
        { "IRAS", "Pokemon White (ES)", "white-es.sav" },
        { "IRAF", "Pokemon White (FR)", "white-fr.sav" },
        { "IREO", "Pokemon Black 2", "black2.sav" },
        { "IRES", "Pokemon Black 2 (ES)", "black2-es.sav" },
        { "IREF", "Pokemon Black 2 (FR)", "black2-fr.sav" },
        { "IRDO", "Pokemon White 2", "white2.sav" },
        { "IRDS", "Pokemon White 2 (ES)", "white2-es.sav" },
        { "IRDF", "Pokemon White 2 (FR)", "white2-fr.sav" },
        { "IPKE", "Pokemon HeartGold", "heartgold.sav" },
        { "IPKF", "Pokemon HeartGold (FR)", "heartgold-fr.sav" },
        { "IPGE", "Pokemon SoulSilver", "soulsilver.sav" },
        { "IPGF", "Pokemon SoulSilver (FR)", "soulsilver-fr.sav" },
        { "CPUE", "Pokemon Platinum", "platinum.sav" },
        { "ADAE", "Pokemon Diamond (Experimental)", "diamond.sav" },
        { "APAE", "Pokemon Pearl (Experimental)", "pearl.sav" },
        { "CPUS", "Pokemon Platinum (ES)", "platinum-es.sav" },
        { "IPGS", "Pokemon SoulSilver (ES)", "soulsilver-es.sav" },
        { "IPKS", "Pokemon HeartGold (ES)", "heartgold-es.sav" },
        { "ADAS", "Pokemon Diamond (ES, Experimental)", "diamond-es.sav" },
        { "APAF", "Pokemon Pearl (FR, Experimental)", "pearl-fr.sav" },
        { "APAS", "Pokemon Pearl (ES, Experimental)", "pearl-es.sav" },
        { "APAD", "Pokemon Pearl (DE, Experimental)", "pearl-de.sav" },
        { "ADAD", "Pokemon Diamond (DE, Experimental)", "diamond-de.sav" },
        { "ADAI", "Pokemon Diamond (IT, Experimental)", "diamond-it.sav" },
        { "IPKI", "Pokemon HeartGold (IT)", "heartgold-it.sav" },
        { "CPUF", "Pokemon Platinum (FR)", "platinum-fr.sav" },
    };
    for (const auto& p : RegionalProfiles::profiles) list.push_back({p.code,p.name,p.save});
    return list;
    }();
    return games;
}
inline const KnownGame* Known(const std::string& code)
{
    for (const KnownGame& g : KnownGames())
        if (code == g.code) return &g;
    return nullptr;
}

inline std::string SavesFolder(const std::string& folder) { return folder + "/saves"; }
inline std::string SavePath(const Game& g, const std::string& name) { return SavesFolder(g.folder) + "/" + name; }
inline std::string SavePath(const Game& g) { return SavePath(g, g.saveName); }

// A hack's save, from its file name: hack-blaze-black-2-redux.sav (never the name of a game's own).
inline std::string HackSave(const std::string& rom)
{
    std::string k;
    for (char c : RomHacks::Lower(RomHacks::Stem(rom))) k += isalnum((unsigned char)c) ? c : '-';
    while (k.find("--") != std::string::npos) k.erase(k.find("--"), 1);
    if (!k.empty() && k.back() == '-') k.pop_back();
    if (!k.empty() && k.front() == '-') k.erase(0, 1);
    return "hack-" + (k.empty() ? std::string("game") : k) + ".sav";
}

inline void MakeHack(Game& g, const std::string& baseSave)
{
    g.hack = true;
    g.baseSave = baseSave;
    g.saveName = HackSave(g.rom);
}

// A save from another emulator or an older folder layout, for a game with none in saves/ yet:
// beside the program, or named after the ROM in saves/, beside the ROM or beside the program. It is
// copied in; the one found is left as it is. Not for a hack from the game's own name (it may be the
// clean game's), and never a file another known game's save is called.
inline void BringSaveIn(const Game& g)
{
    const std::string own = SavePath(g);
    if (RomHacks::Exists(own)) return;
    const std::string stem = g.Title() + ".sav";
    bool taken = stem == "game.sav";
    for (const KnownGame& k : KnownGames()) taken = taken || stem == k.save;
    std::vector<std::string> from = { g.folder + "/" + g.saveName };
    if (!taken)
    {
        from.push_back(SavesFolder(g.folder) + "/" + stem);
        from.push_back(g.rom.substr(0, g.rom.find_last_of('/')) + "/" + stem);
        from.push_back(g.folder + "/" + stem);
    }
    for (const std::string& f : from)
        if (RomHacks::Exists(f))
        {
            const bool ok = RomHacks::CopyFile(f, own);
            fprintf(stderr, "[roms] save %s %s %s\n", f.c_str(), ok ? "copied to" : "could not be copied to", own.c_str());
            return;
        }
}

// Whether a file is a GBA ROM: its header's fixed byte.
inline bool ReadGba(const std::string& rom, const std::string& folder, Game& g)
{
    FILE* f = fopen(rom.c_str(), "rb");
    if (!f) return false;
    uint8_t header[0xC0];
    const bool ok = fread(header, 1, sizeof header, f) == sizeof header && header[0xB2] == 0x96;
    fclose(f);
    g = Game();
    g.rom = rom;
    g.folder = folder;
    g.known = g.gba = true;
    return ok;
}

// Reads a ROM's game code. False if it is not a DS ROM.
inline bool ReadGame(const std::string& rom, const std::string& folder, RomHacks::Cache& cache, Game& g)
{
    FILE* f = fopen(rom.c_str(), "rb");
    if (!f) return false;
    uint8_t header[0x200];
    const bool ok = fread(header, 1, sizeof header, f) == sizeof header;
    fclose(f);
    if (!ok) return false;
    g = Game();
    g.rom = rom;
    g.folder = folder;
    g.code.assign((const char*)header + 0x0C, 4);
    for (char c : g.code)
        if (c < 0x20 || c > 0x7E) return false;
    g.saveName = HackSave(rom);
    if (const KnownGame* k = Known(g.code))
    {
        g.known = true;
        if (RomHacks::CheckDs(rom, g.code, cache, false) == RomHacks::Kind::Modified) MakeHack(g, k->save);
        else g.saveName = k->save;
    }
    g.hasSave = RomHacks::Exists(SavePath(g));
    return true;
}

inline void AdoptHackSaves(std::vector<Game>& games, const std::function<std::string(const Game&, const std::string&)>& savePath)
{
    for (Game& h : games)
    {
        if (!h.hack || h.baseSave.empty()) continue;
        bool cleanToo = false;
        for (const Game& g : games) cleanToo |= !g.hack && g.known && g.code == h.code && g.folder == h.folder;
        if (cleanToo) continue;
        const std::string own = savePath(h, h.saveName), base = savePath(h, h.baseSave);
        if (RomHacks::Exists(own) || !RomHacks::Exists(base)) continue;
        if (RomHacks::CopyFile(base, own))
        {
            fprintf(stderr, "[roms] %s: save %s copied to %s (its own from now on)\n", h.rom.c_str(), base.c_str(), own.c_str());
            h.hasSave = true;
        }
    }
}

// Two ROMs of one game, neither told apart as a hack: the one that is not a clean release plays as a
// hack; when none is, every one but the first by file name. wait: read the ROMs now.
inline bool SharesGameSave(const std::vector<Game>& games, size_t index, RomHacks::Cache& cache, bool wait)
{
    const Game& g = games[index];
    if (!g.known || g.hack || g.gba) return false;
    const std::string key = RomHacks::Cache::Key(g.rom, "ds-v5");
    std::string mine;
    if (wait) RomHacks::CheckDs(g.rom, g.code, cache, true);
    if (!cache.Get(key, mine) || mine == "clean") return false;
    for (size_t j = 0; j < games.size(); j++)
    {
        const Game& o = games[j];
        if (j == index || !o.known || o.hack || o.code != g.code || o.folder != g.folder || o.saveName != g.saveName) continue;
        if (wait) RomHacks::CheckDs(o.rom, o.code, cache, true);
        std::string theirs;
        if (!cache.Get(RomHacks::Cache::Key(o.rom, "ds-v5"), theirs)) continue;
        if (theirs == "clean" || o.rom < g.rom) return true;
    }
    return false;
}

inline void SplitSharedSaves(std::vector<Game>& games, RomHacks::Cache& cache, const std::function<std::string(const Game&, const std::string&)>& savePath)
{
    std::vector<size_t> split;
    for (size_t i = 0; i < games.size(); i++)
        if (SharesGameSave(games, i, cache, false)) split.push_back(i);
    for (size_t i : split)
    {
        Game& g = games[i];
        const KnownGame* k = Known(g.code);
        if (!k) continue;
        g.hack = true;
        g.baseSave = k->save;
        g.saveName = HackSave(g.rom);
        const std::string own = savePath(g, g.saveName), base = savePath(g, g.baseSave);
        if (!RomHacks::Exists(own) && RomHacks::Exists(base) && RomHacks::CopyFile(base, own))
            fprintf(stderr, "[roms] %s: shared %s with another copy of its game; a copy is its own save now (%s)\n", g.rom.c_str(), base.c_str(), own.c_str());
        g.hasSave = RomHacks::Exists(own);
        fprintf(stderr, "[roms] %s: another ROM of %s is in the list; this one plays as a hack\n", g.rom.c_str(), k->name);
    }
}

// Before a game starts: its ROM checked for certain (waiting while it is read, the first time), so
// that a hack never plays with its game's save.
inline void ConfirmHack(std::vector<Game>& games, size_t index, const std::string& cacheFolder,
                        const std::function<std::string(const Game&, const std::string&)>& savePath)
{
    Game& g = games[index];
    if (!g.known || g.hack) return;
    const KnownGame* k = Known(g.code);
    if (!k) return;
    RomHacks::Cache cache;
    cache.Load(cacheFolder + "/rom-check.txt");
    bool hack = RomHacks::CheckDs(g.rom, g.code, cache, true) == RomHacks::Kind::Modified;
    // A regional release (Japanese, Korean, German, Italian ...) plays only as its validated dump:
    // a hack of one that kept its quick fingerprint (HeartGold Origins, IPKJ, #134) was refused at
    // the start with "has not been validated". Checked whole here, it plays as a hack instead.
    const std::string regionalKey = RomHacks::Cache::Key(g.rom, "regional-v1");
    std::string regionalVerdict;
    if (!hack && cache.Get(regionalKey, regionalVerdict)) hack = regionalVerdict == "modified";
    else if (!hack)
        if (const RegionalProfiles::Profile* p = RegionalProfiles::Find(g.code.c_str()))
        {
            // (Read in pieces, not whole: Black 2 is 512 MB, more than a Switch can spare.)
            if (FILE* f = fopen(g.rom.c_str(), "rb"))
            {
                fseek(f, 0, SEEK_END);
                const long n = ftell(f);
                fseek(f, 0, SEEK_SET);
                if (n > 0 && (size_t)n != p->bytes) hack = true;
                else if (n > 0)
                {
                    std::vector<uint8_t> buf(1 << 20);
                    SHA1_CTX ctx;
                    SHA1Init(&ctx);
                    bool header = true, ok = true;
                    size_t got;
                    while ((got = fread(buf.data(), 1, buf.size(), f)) > 0)
                    {
                        if (header && (got < 0x20 || memcmp(buf.data() + 12, p->code, 4) != 0 || buf[30] != p->revision)) { ok = false; break; }
                        header = false;
                        SHA1Update(&ctx, buf.data(), (uint32_t)got);
                    }
                    if (ok)
                    {
                        unsigned char bytes[20];
                        SHA1Final(bytes, &ctx);
                        char digest[41] = {};
                        static const char hex[] = "0123456789abcdef";
                        for (int i = 0; i < 20; i++) { digest[2 * i] = hex[bytes[i] >> 4]; digest[2 * i + 1] = hex[bytes[i] & 15]; }
                        hack = strcmp(digest, p->sha1) != 0;
                    }
                    else hack = true;
                }
                fclose(f);
                cache.Put(regionalKey, hack ? "modified" : "clean");
            }
        }
    if (!hack) hack = SharesGameSave(games, index, cache, true);
    cache.Save(false);
    if (!hack) return;
    g.hack = true;
    g.baseSave = k->save;
    g.saveName = HackSave(g.rom);
    g.hasSave = RomHacks::Exists(savePath(g, g.saveName));
    AdoptHackSaves(games, savePath);
}

// The ROMs in the program's folder, its roms/ and its hacks/ (where FullDex put the ones it patched).
inline std::vector<Game> Find(const std::string& folder)
{
    std::vector<Game> games;
    RomHacks::MakeDir(SavesFolder(folder));
    RomHacks::Cache cache;
    cache.Load(SavesFolder(folder) + "/rom-check.txt");
    for (const std::string& dir : { folder, folder + "/roms", folder + "/hacks" })
    {
        DIR* d = opendir(dir.c_str());
        if (!d) continue;
        std::vector<std::string> names;
        while (dirent* e = readdir(d))
            if (e->d_name[0] != '.' && (RomHacks::EndsWithCi(e->d_name, ".nds") || RomHacks::EndsWithCi(e->d_name, ".gba"))) names.push_back(e->d_name);
        closedir(d);
        for (const std::string& n : names)
        {
            Game g;
            const bool ok = RomHacks::EndsWithCi(n, ".gba") ? ReadGba(dir + "/" + n, folder, g) : ReadGame(dir + "/" + n, folder, cache, g);
            if (ok) games.push_back(std::move(g));
        }
    }
    const auto path = [](const Game& g, const std::string& name) { return SavePath(g, name); };
    SplitSharedSaves(games, cache, path);
    AdoptHackSaves(games, path);
    cache.Save();
    std::stable_sort(games.begin(), games.end(), [](const Game& a, const Game& b) {
        return RomHacks::Lower(a.Title()) < RomHacks::Lower(b.Title());
    });
    return games;
}
}
