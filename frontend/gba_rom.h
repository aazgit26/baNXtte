// A GBA ROM as it is started: which game it is, the save that goes with it, and its widescreen patch put
// on (in memory; the file is left as it is). The patches, the list of games and the save names are FullDex's
// own (its gba/frontend/games.h), kept as they were so that saves made with it carry on.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "gba_patches.h" // made by gba/embed_patches.py: kWidePatches
#include "rom_files.h"

namespace GbaRom
{
struct Game
{
    std::string saveName;             // emerald.sav; a hack's is its file's name
    const WidePatch* wide = nullptr;  // null: played in the GBA's own shape
    std::string why;                  // why it has none, for the log
};

inline bool ApplyIps32(std::vector<uint8_t>& rom, const uint8_t* p, size_t n)
{
    size_t i = 5;
    while (i + 4 <= n)
    {
        if (!memcmp(p + i, "EEOF", 4) && i + 4 == n) return true;
        const size_t off = (size_t)p[i] << 24 | (size_t)p[i + 1] << 16 | (size_t)p[i + 2] << 8 | p[i + 3];
        i += 4;
        if (i + 2 > n) return false;
        size_t len = (size_t)(p[i] << 8 | p[i + 1]);
        i += 2;
        if (len)
        {
            if (i + len > n || off + len > (64u << 20)) return false;
            if (off + len > rom.size()) rom.resize(off + len, 0);
            memcpy(rom.data() + off, p + i, len);
            i += len;
        }
        else
        {
            if (i + 3 > n) return false;
            len = (size_t)(p[i] << 8 | p[i + 1]);
            if (off + len > (64u << 20)) return false;
            if (off + len > rom.size()) rom.resize(off + len, 0);
            memset(rom.data() + off, p[i + 2], len);
            i += 3;
        }
    }
    return false;
}
inline bool ApplyIps(std::vector<uint8_t>& rom, const uint8_t* p, size_t n)
{
    if (n >= 9 && !memcmp(p, "IPS32", 5)) return ApplyIps32(rom, p, n);
    if (n < 8 || memcmp(p, "PATCH", 5)) return false;
    size_t i = 5;
    while (i + 3 <= n)
    {
        if (!memcmp(p + i, "EOF", 3) && (i + 3 == n || i + 6 == n))
        {
            if (i + 6 == n) rom.resize((size_t)(p[i + 3] << 16 | p[i + 4] << 8 | p[i + 5])); // (Lunar IPS: cut to this size)
            return true;
        }
        const size_t off = (size_t)(p[i] << 16 | p[i + 1] << 8 | p[i + 2]);
        i += 3;
        if (i + 2 > n) return false;
        size_t len = (size_t)(p[i] << 8 | p[i + 1]);
        i += 2;
        if (len)
        {
            if (i + len > n) return false;
            if (off + len > rom.size()) rom.resize(off + len, 0);
            memcpy(rom.data() + off, p + i, len);
            i += len;
        }
        else
        {
            if (i + 3 > n) return false;
            len = (size_t)(p[i] << 8 | p[i + 1]);
            if (off + len > rom.size()) rom.resize(off + len, 0);
            memset(rom.data() + off, p[i + 2], len);
            i += 3;
        }
    }
    return false;
}

// Whether a ROM has everything a widescreen patch needs (its .safety list): the functions it
// replaces and the tables it reads exactly as in the original game, the functions it calls
// still there, and its space free. If not, `why` says what is in the way.
inline bool PatchFits(const std::vector<uint8_t>& rom, const WidePatch& patch, std::string& why)
{
    const char* s = patch.safety;
    while (*s)
    {
        const char* end = strchr(s, '\n');
        const std::string line(s, end ? end - s : strlen(s));
        s = end ? end + 1 : s + line.size();
        char kind[8] = {}, name[96] = {};
        unsigned off = 0, size = 0, crc = 0;
        const int got = sscanf(line.c_str(), "%7s %x %x %x %95s", kind, &off, &size, &crc, name);
        if (got < 3) continue;
        if (!strcmp(kind, "free"))
        {
            // (Past the end of a smaller ROM (Japanese Ruby and Sapphire are 8 MB) is free too:
            // the patch makes the ROM longer.)
            for (unsigned i = 0; i < size && off + i < rom.size(); i++)
                if (rom[off + i] != 0xFF)
                {
                    why = "its free space is in use";
                    return false;
                }
        }
        else if ((size_t)off + size > rom.size())
        {
            why = "too small";
            return false;
        }
        else if (got >= 4 && RomHacks::Crc32(0, rom.data() + off, size) != crc)
        {
            why = std::string("it changes ") + name;
            return false;
        }
    }
    return true;
}

// The games as sold, by their ROM's SHA-1.
struct Known
{
    const char* sha1;
    const char* save;
    const char* patch;
};
inline const std::vector<Known>& KnownGames()
{
    static const std::vector<Known> k = {
        { "f3ae088181bf583e55daf962a92bb46f4f1d07b7", "emerald", "emerald" },
        { "3b6c51d8fb6b513bdd01b7bda3ed8965bc985d58", "ultraviolet", "firered" },
        // (FireRed 1.0 and 1.1 share a save, as do LeafGreen's: the same game either way.)
        { "41cb23d8dccc8ebd7c649cd8fbb58eeace6e2fdc", "firered", "firered" },
        { "dd5945db9b930750cb39d00c84da8571feebf417", "firered", "firered11" },
        { "574fa542ffebb14be69902d1d36f1ec0a4afd71e", "leafgreen", "leafgreen" },
        { "7862c67bdecbe21d1d69ce082ce34327e1c6ed5e", "leafgreen", "leafgreen11" },
        // (English Ruby and Sapphire, US and Europe: versions 1.2, 1.1 and 1.0 share a save.)
        { "5b64eacf892920518db4ec664e62a086dd5f5bc8", "ruby", "ruby" },
        { "89b45fb172e6b55d51fc0e61989775187f6fe63c", "sapphire", "sapphire" },
        { "610b96a9c9a7d03d2bafb655e7560ccff1a6d894", "ruby", "ruby11" },
        { "4722efb8cd45772ca32555b98fd3b9719f8e60a9", "sapphire", "sapphire11" },
        { "f28b6ffc97847e94a6c21a63cacf633ee5c8df1e", "ruby", "ruby10" },
        { "3ccbbd45f8553c36463f13b938e833f652b793e4", "sapphire", "sapphire10" },
        // (German Ruby and Sapphire, version 1.1: their own saves, as a German save isn't an English one.)
        { "424740be1fc67a5ddb954794443646e6aeee2c1b", "rubyde", "rubyde" },
        { "7e6e034f9cdca6d2c4a270fdb50a94def5883d17", "sapphirede", "sapphirede" },
        // (French, Spanish, Italian and Japanese Ruby and Sapphire 1.1: their own saves too)
        { "ba888dfba231a231cbd60fe228e894b54fb1ed79", "rubyfr", "rubyfr" },
        { "9ac73481d7f5d150a018309bba91d185ce99fb7c", "rubyes", "rubyes" },
        { "015a5d380afe316a2a6fcc561798ebff9dfb3009", "rubyit", "rubyit" },
        { "971e0d670a95e5b32240b2deed20405b8daddf47", "rubyjp", "rubyjp" },
        { "860e93f5ea44f4278132f6c1ee5650d07b852fd8", "sapphirefr", "sapphirefr" },
        { "0fe9ad1e602e2fafa090aee25e43d6980625173c", "sapphirees", "sapphirees" },
        { "73edf67b9b82ff12795622dca412733755d2c0fe", "sapphireit", "sapphireit" },
        { "01f509671445965236ac4c6b5a354fe2f1e69f13", "sapphirejp", "sapphirejp" },
        // (Emerald's, FireRed's and LeafGreen's other languages, #161: their own saves too)
        { "ca666651374d89ca439007bed54d839eb7bd14d0", "emeraldfr", "emeraldfr" },
        { "61c2eb2b380b1a75f0c94b767a2d4c26cd7ce4e3", "emeraldde", "emeraldde" },
        { "fe1558a3dcb0360ab558969e09b690888b846dd9", "emeraldes", "emeraldes" },
        { "1692db322400c3141c5de2db38469913ceb1f4d4", "emeraldit", "emeraldit" },
        { "d7cf8f156ba9c455d164e1ea780a6bf1945465c2", "emeraldjp", "emeraldjp" },
        { "fc663907256f06a3a09e2d6b967bc9af4919f111", "fireredfr", "fireredfr" },
        { "18a3758ceeef2c77b315144be2c3910d6f1f69fe", "fireredde", "fireredde" },
        { "ab8f6bfe0ccdaf41188cd015c8c74c314d02296a", "fireredes", "fireredes" },
        { "66a9d415205321376b4318534c0dce5f69d28362", "fireredit", "fireredit" },
        { "4b5758c14d0a07b70ef3ef0bd7fa5e7ce6978672", "leafgreenfr", "leafgreenfr" },
        { "0802d1fb185ee3ed48d9a22afb25e66424076dac", "leafgreende", "leafgreende" },
        { "f9ebee5d228cb695f18ef2ced41630a09fa9eb05", "leafgreenes", "leafgreenes" },
        { "a1dfea1493d26d1f024be8ba1de3d193fcfc651e", "leafgreenit", "leafgreenit" },
    };
    return k;
}

inline std::string Sha1(const std::vector<uint8_t>& data)
{
    SHA1_CTX ctx;
    SHA1Init(&ctx);
    SHA1Update(&ctx, data.data(), (uint32_t)data.size());
    unsigned char bytes[20];
    SHA1Final(bytes, &ctx);
    char digest[41];
    for (int i = 0; i < 20; i++) snprintf(digest + 2 * i, 3, "%02x", bytes[i]);
    return digest;
}

// What a ROM is: one of the games as sold, or a hack (or any other GBA game), which has a save of its own.
// Hacks get widescreen when they left alone everything one of the patches needs.
inline Game Identify(const std::string& path, const std::vector<uint8_t>& rom)
{
    Game g;
    const std::string sha1 = Sha1(rom);
    for (const Known& k : KnownGames())
        if (sha1 == k.sha1)
        {
            g.saveName = std::string(k.save) + ".sav";
            for (const WidePatch& p : kWidePatches)
                if (!strcmp(p.name, k.patch)) g.wide = &p;
            return g;
        }
    std::string key;
    for (char c : RomHacks::Lower(RomHacks::Stem(path))) key += isalnum((unsigned char)c) ? c : '-';
    if (key.empty()) key = "game";
    for (const Known& k : KnownGames())
        if (key == k.save) { key = "hack-" + key; break; }
    // (Nor a DS game's: a platinum.gba is not Platinum.)
    for (const Roms::KnownGame& k : Roms::KnownGames())
        if (key + ".sav" == k.save) { key = "gba-" + key; break; }
    g.saveName = key + ".sav";
    const std::string code = rom.size() >= 0xB0 ? std::string((const char*)&rom[0xAC], 4) : std::string();
    for (const WidePatch& p : kWidePatches)
    {
        std::string why;
        if (PatchFits(rom, p, why)) { g.wide = &p; return g; }
    }
    g.why = "no widescreen patch fits it (" + code + ")";
    return g;
}

// A save from another emulator, beside the ROM with its name: copied in for a game with none yet. (A DS
// game's of the same name is bigger than any GBA save: not that.)
inline void BringSaveIn(const std::string& rom, const std::string& save)
{
    const std::string beside = rom.substr(0, rom.find_last_of('.')) + ".sav";
    uint64_t size = 0;
    long long when = 0;
    if (beside == save || RomHacks::Exists(save) || !RomHacks::Stat(beside, size, when) || size < 512 || size > 0x20100) return;
    const bool ok = RomHacks::CopyFile(beside, save);
    fprintf(stderr, "[gba] save %s %s %s\n", beside.c_str(), ok ? "copied to" : "could not be copied to", save.c_str());
}
}
