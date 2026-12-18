// Tests of the ROM list, the pause menu and the save rules, without a Switch or a game:
//   cmake --build build --target plain_ui && build/plain_ui <an empty folder>
// Writes pictures of each screen there (list.ppm, pause.ppm, ...) and fails on a wrong answer.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include "pause_menu.h"
#include "rom_files.h"
#include "rom_list.h"

// The account and the game's set, as the menu asks for them (achievements.cpp is not linked).
static bool g_in = false, g_active = false;
namespace Achievements
{
bool LoggedIn() { return g_in; }
bool Active() { return g_active; }
std::string AccountLine() { return g_in ? "Player" : "NOT LOGGED IN"; }
std::string GameLine() { return g_active ? "2 OF 3 UNLOCKED" : "NONE FOR THIS ROM"; }
std::string Detail() { return g_in ? "" : "WRONG USER NAME OR PASSWORD"; }
std::vector<Row> List()
{
    std::vector<Row> l(3);
    l[0].title = "First Steps"; l[0].description = "Choose your first partner."; l[0].points = 5; l[0].unlocked = true;
    l[1].title = "Half the Dex"; l[1].description = "Catch a good many Pok\xC3\xA9mon, all without once using a Master Ball, in one save file from start to finish."; l[1].points = 25; l[1].progress = "81/246";
    l[2].title = "Champion"; l[2].description = "Beat the Pok\xC3\xA9mon League."; l[2].points = 50;
    return l;
}
}

static int g_failed = 0;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAILED line %d: %s\n", __LINE__, #x); g_failed++; } } while (0)

static std::string g_out;
static void Picture(const Canvas& c, const char* name)
{
    std::ofstream f(g_out + "/" + name + ".ppm", std::ios::binary);
    f << "P6\n" << c.w << " " << c.h << "\n255\n";
    for (uint32_t p : c.px)
    {
        const char rgb[3] = { (char)(p >> 16), (char)(p >> 8), (char)p };
        f.write(rgb, 3);
    }
}

static void Rom(const std::string& path, const char* code, size_t size = 0x8000)
{
    std::vector<char> d(size, 0);
    memcpy(&d[0x0C], code, 4);
    std::ofstream(path, std::ios::binary).write(d.data(), (std::streamsize)d.size());
}
static void Text(const std::string& path, const std::string& t) { std::ofstream(path, std::ios::binary) << t; }
static std::string Text(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

static void Lists()
{
    Canvas c;
    c.Resize(1280, 720);
    RomList list;
    list.romsFolder = "/switch/baNXtte/roms/";
    list.Draw(c);
    Picture(c, "list-empty");
    list.Move(1); // (nothing to move to)
    CHECK(list.selected == 0);
    const char* names[] = { "Pokemon - Black Version 2 (USA, Europe)", "Pokemon - HeartGold Version (USA)", "Pokemon - Platinum Version (USA) (Rev 1)",
                            "Pokemon - SoulSilver Version (USA)", "Pok\xC3\xA9mon_Renegade Platinum v1.3.0", "Mario Kart DS" };
    for (int i = 0; i < 6; i++) list.rows.push_back({ names[i], i != 5 });
    list.Move(1);
    list.Draw(c);
    Picture(c, "list");
    list.Move(-1);
    list.Move(-1);
    CHECK(list.selected == 5); // (round to the end)
    list.note = "Not a Pokemon DS game this plays (AMCE).";
    list.Draw(c);
    Picture(c, "list-unplayable");
    for (int i = 0; i < 40; i++) list.rows.push_back({ "A ROM with a file name far too long to fit on one line of the screen, number " + std::to_string(i) + ".something", true });
    list.Move(100);
    CHECK(list.selected == 45 && list.note.empty());
    list.Draw(c);
    Picture(c, "list-long");
    CHECK(list.RowAt(c, RomList::Margin(c) + 1) == list.top);
    CHECK(list.RowAt(c, 0) == -1 && list.RowAt(c, 719) == -1);
    CHECK(list.top + RomList::Visible(c) == 46);
    list.Move(1);
    list.Draw(c);
    CHECK(list.selected == 0 && list.top == 0);
}

static void Menus()
{
    using A = PauseMenu::Action;
    Canvas c;
    c.Resize(1280, 720);
    PauseMenu m;
    PauseMenu::Input none, a, b, down, plus, minus, x;
    a.a = true; b.b = true; down.down = true; plus.plus = true; minus.minus = true; x.x = true;
    m.Open();
    m.Draw(c);
    Picture(c, "pause");
    CHECK(m.Update(a, c) == A::Fps);
    CHECK(m.Update(minus, c) == A::None && m.askLeave);
    m.Draw(c);
    Picture(c, "pause-leave");
    CHECK(m.Update(none, c) == A::None && m.askLeave);
    CHECK(m.Update(down, c) == A::None && !m.askLeave); // (anything else pressed: not leaving)
    PauseMenu::Input left, right;
    left.left = true; right.right = true;
    CHECK(m.Update(a, c) == A::SharperRes && m.Update(right, c) == A::SharperRes && m.Update(left, c) == A::SofterRes);
    CHECK(m.Update(minus, c) == A::None);
    CHECK(m.Update(minus, c) == A::RomList);
    m.Update(down, c);
    CHECK(m.Update(a, c) == A::None && m.page == PauseMenu::Account);
    m.Draw(c);
    Picture(c, "account");
    CHECK(m.Update(a, c) == A::AchievementsOn);
    m.Update(down, c);
    CHECK(m.Update(a, c) == A::None && m.page == PauseMenu::Typing);
    m.Update(a, c);
    m.Update(x, c); // (signs, the other way round from small letters: capitals)
    m.Update(a, c);
    CHECK(m.typed == "qQ");
    m.Draw(c);
    Picture(c, "typing-name");
    m.Update(plus, c);
    CHECK(m.password && m.user == "qQ" && m.typed.empty());
    CHECK(m.Update(plus, c) == A::None && m.page == PauseMenu::Typing); // (no password yet)
    m.Update(x, c);
    m.Update(a, c);
    m.Draw(c);
    Picture(c, "typing-password");
    CHECK(m.Key().find(m.typed + "\n") == std::string::npos || m.typed.size() == 1);
    CHECK(m.Update(plus, c) == A::LogIn && m.typed.size() == 1);
    m.Forget();
    CHECK(m.typed.empty());
    m.raOn = g_in = g_active = true;
    m.Update(down, c);
    m.Draw(c);
    Picture(c, "account-in");
    CHECK(m.Update(a, c) == A::None && m.page == PauseMenu::List);
    m.Update(down, c);
    m.Draw(c);
    Picture(c, "achievements");
    m.Update(b, c);
    CHECK(m.page == PauseMenu::Account && m.selected == 2);
    m.Update(b, c);
    CHECK(m.page == PauseMenu::Main && m.selected == 2);
    CHECK(m.Update(b, c) == A::Close);
    CHECK(m.Update(plus, c) == A::Close);
    PauseMenu::Input tap;
    tap.tapX = 300;
    tap.tapY = 32 + 54 + 5; // (the first row)
    CHECK(m.Update(tap, c) == A::Fps);
}

static void Saves()
{
    namespace fs = std::filesystem;
    const std::string dir = g_out + "/card";
    fs::remove_all(dir);
    fs::create_directories(dir + "/roms");
    fs::create_directories(dir + "/saves");
    const auto path = [](const Roms::Game& g, const std::string& n) { return Roms::SavePath(g, n); };
    auto find = [](const std::vector<Roms::Game>& l, const char* title) { for (const auto& g : l) if (g.Title() == title) return g; return Roms::Game(); };

    // One ROM (of a size no release has, so a hack), with the game's save: adopted by the hack, the game's kept.
    Rom(dir + "/roms/My Platinum.nds", "CPUE");
    Rom(dir + "/roms/Kart.nds", "AMCE");
    Text(dir + "/roms/notes.txt", "no");
    Text(dir + "/saves/platinum.sav", "PLAT");
    std::vector<Roms::Game> games = Roms::Find(dir);
    CHECK(games.size() == 2 && games[0].Title() == "Kart" && !games[0].known);
    for (size_t i = 0; i < games.size(); i++) Roms::ConfirmHack(games, i, Roms::SavesFolder(dir), path);
    Roms::Game plat = find(games, "My Platinum");
    CHECK(plat.known && plat.hack && plat.saveName == "hack-my-platinum.sav");
    CHECK(Text(Roms::SavePath(plat)) == "PLAT" && Text(dir + "/saves/platinum.sav") == "PLAT");

    // Two ROMs of one game never share a save, whichever way they are read.
    Rom(dir + "/roms/Other Platinum.nds", "CPUE", 0x9000);
    games = Roms::Find(dir);
    for (size_t i = 0; i < games.size(); i++) Roms::ConfirmHack(games, i, Roms::SavesFolder(dir), path);
    CHECK(find(games, "My Platinum").saveName != find(games, "Other Platinum").saveName);

    // A save beside the ROM is copied in, once, and the original left.
    Rom(dir + "/roms/Pearl Copy.nds", "APAE");
    Text(dir + "/roms/Pearl Copy.sav", "FROM-MELONDS");
    games = Roms::Find(dir);
    for (size_t i = 0; i < games.size(); i++) Roms::ConfirmHack(games, i, Roms::SavesFolder(dir), path);
    Roms::Game pearl = find(games, "Pearl Copy");
    Roms::BringSaveIn(pearl);
    CHECK(Text(Roms::SavePath(pearl)) == "FROM-MELONDS" && Text(dir + "/roms/Pearl Copy.sav") == "FROM-MELONDS");
    Text(Roms::SavePath(pearl), "PLAYED-ON");
    Roms::BringSaveIn(pearl);
    CHECK(Text(Roms::SavePath(pearl)) == "PLAYED-ON");
    // Not a file that is another game's save.
    Rom(dir + "/roms/black2.nds", "IREF");
    Text(dir + "/roms/black2.sav", "ENGLISH");
    games = Roms::Find(dir);
    Roms::BringSaveIn(find(games, "black2"));
    CHECK(!RomHacks::Exists(Roms::SavePath(find(games, "black2"))));
}

static void Gba()
{
    // In the list beside the DS games; a file that only has the name is not.
    const std::string dir = g_out + "/gba";
    std::filesystem::create_directories(dir + "/roms");
    Rom(dir + "/roms/B Platinum.nds", "CPUE");
    std::string rom(0x400, '\0');
    rom[0xB2] = (char)0x96;
    Text(dir + "/roms/A Emerald.gba", rom);
    Text(dir + "/roms/C Ruby.GBA", rom);
    Text(dir + "/roms/Notes.gba", "not a ROM");
    const std::vector<Roms::Game> games = Roms::Find(dir);
    CHECK(games.size() == 3);
    if (games.size() == 3)
    {
        CHECK(games[0].gba && games[0].known && games[0].Title() == "A Emerald");
        CHECK(!games[1].gba && games[1].code == "CPUE");
        CHECK(games[2].gba && games[2].Title() == "C Ruby");
    }
    // Its pause menu: RetroAchievements alone.
    Canvas c;
    c.Resize(1280, 720);
    PauseMenu m;
    m.ds = false;
    m.Open();
    m.Draw(c);
    Picture(c, "pause-gba");
    PauseMenu::Input right, a, b, minus;
    right.right = a.a = b.b = minus.minus = true;
    CHECK(m.Update(right, c) == PauseMenu::Action::None && m.page == PauseMenu::Main);
    CHECK(m.Update(a, c) == PauseMenu::Action::None && m.page == PauseMenu::Account);
    CHECK(m.Update(a, c) == PauseMenu::Action::AchievementsOn);
    CHECK(m.Update(b, c) == PauseMenu::Action::None && m.page == PauseMenu::Main && m.selected == 0);
    CHECK(m.Update(minus, c) == PauseMenu::Action::None);
    CHECK(m.Update(minus, c) == PauseMenu::Action::RomList);
}

int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    g_out = argv[1];
    Lists();
    Menus();
    Saves();
    Gba();
    if (!g_failed) fprintf(stderr, "plain_ui: all passed\n");
    return g_failed ? 1 : 0;
}
