// The pause menu: the frame rate (30 or 60), the 3D resolution and RetroAchievements; in a GBA game, which has
// no 3D, RetroAchievements alone. White text on see-through black, over the paused game. It only keeps what is
// shown and chosen; main.cpp and gba_player.cpp do what Update says.
#pragma once
#include <algorithm>
#include <cctype>
#include <string>
#include <vector>
#include "achievements.h"
#include "canvas.h"

struct PauseMenu
{
    // Buttons pressed since the last frame (held directions repeat: main.cpp).
    struct Input
    {
        bool up = false, down = false, left = false, right = false;
        bool a = false, b = false, x = false, plus = false, minus = false;
        int tapX = -1, tapY = -1; // a finger put down, in pixels of the canvas
        bool Any() const { return up || down || left || right || a || b || x || plus || minus || tapX >= 0; }
    };
    enum class Action { None, Close, Fps, SharperRes, SofterRes, AchievementsOn, LogIn, LogOut, RomList };
    enum Page { Main, Account, List, Typing };

    static constexpr uint32_t Black = 0xFF000000, White = 0xFFFFFFFF, Grey = 0xFFA8A8A8;
    static constexpr uint32_t Shade = 0xC0000000; // behind it all: black, the paused game showing through

    bool ds = true; // false: a GBA game
    bool open = false;
    Page page = Main;
    int selected = 0, top = 0;
    bool askLeave = false; // (- pressed once: again goes to the ROM list)
    bool fps60 = true;     // shown; kept up to date by main.cpp
    int lines = 288;       // the 3D resolution
    bool raOn = false;
    bool wideMapNote = false; // (a game whose wide map loading RetroAchievements turns off)
    std::vector<Achievements::Row> list;
    // Logging in: the user name, then the password (drawn as stars; cleared by main.cpp once sent).
    std::string typed, user;
    bool password = false;
    int layer = 1, keyRow = 1, keyCol = 0;

    void Open()
    {
        open = true;
        Go(Main, 0);
    }
    void Close()
    {
        open = false;
        askLeave = false;
        Forget();
    }
    void Forget()
    {
        std::fill(typed.begin(), typed.end(), '\0');
        typed.clear();
    }

    Action Update(const Input& in, const Canvas& c)
    {
        if (page == Typing) return Type(in, c);
        const bool leaving = askLeave;
        if (in.Any()) askLeave = false;
        if (in.plus) return Action::Close;
        if (page == Main && in.minus)
        {
            if (leaving) return Action::RomList;
            askLeave = true;
            return Action::None;
        }
        const int n = (int)Rows().size();
        bool choose = in.a;
        if (in.tapY >= 0)
        {
            const int r = in.tapY < Margin(c) + HeadHeight(c) ? -1 : (in.tapY - Margin(c) - HeadHeight(c)) / RowHeight(c) + top;
            if (r < 0 || r >= n) return in.tapY < Margin(c) + HeadHeight(c) ? Back() : Action::None;
            selected = r;
            choose = true;
        }
        if (in.up && n) selected = (selected + n - 1) % n;
        if (in.down && n) selected = (selected + 1) % n;
        if (page == List)
        {
            if (in.left) selected = std::max(0, selected - Visible(c));
            if (in.right) selected = std::max(0, std::min(n - 1, selected + Visible(c)));
        }
        if (in.b) return Back();
        const bool change = choose || in.left || in.right;
        if (page == Main)
        {
            if (ds && selected == 0 && change) return Action::Fps;
            if (ds && selected == 1 && change) return in.left ? Action::SofterRes : Action::SharperRes;
            if (selected == (ds ? 2 : 0) && choose) Go(Account, 0);
        }
        else if (page == Account)
        {
            if (selected == 0 && change) return Action::AchievementsOn;
            if (selected == 1 && choose)
            {
                if (Achievements::LoggedIn()) return Action::LogOut;
                password = false;
                Forget();
                layer = 1;
                keyRow = 1;
                keyCol = 0;
                page = Typing;
            }
            if (selected == 2 && choose)
            {
                list = Achievements::List();
                if (!list.empty()) Go(List, 0);
            }
        }
        return Action::None;
    }

    // Everything Draw shows, as text: drawn again only when it changes.
    std::string Key() const
    {
        std::string k = std::to_string(page) + "/" + std::to_string(selected) + "/" + std::to_string(askLeave) + "/" + std::to_string(layer) +
                        "/" + std::to_string(keyRow) + "," + std::to_string(keyCol) + "/" + std::to_string(typed.size()) + "/" + std::to_string(password);
        if (page == Typing && !password) k += "/" + typed;
        if (page != Typing && page != List)
            for (const Row& r : Rows()) k += "\n" + r.label + "\t" + r.value;
        return k + "\n" + Note();
    }

    void Draw(Canvas& c)
    {
        const int s = Scale(c), rh = RowHeight(c), m = Margin(c), right = c.w - m;
        c.Fill(0, 0, c.w, c.h, Shade);
        if (page == Typing) return DrawKeys(c);
        const std::vector<Row> rows = Rows();
        static const char* const titles[] = { "Paused", "RetroAchievements", "Achievements" };
        c.Text(m, m, titles[page], s, White);
        const int seen = Visible(c), n = (int)rows.size();
        selected = std::clamp(selected, 0, std::max(0, n - 1));
        top = std::clamp(top, std::max(0, selected - seen + 1), std::max(0, selected));
        for (int i = 0; i < seen && top + i < n; i++)
        {
            const Row& r = rows[top + i];
            const bool on = top + i == selected;
            const int y = m + HeadHeight(c) + i * rh;
            const uint32_t ink = on ? Black : r.dim ? Grey : White;
            if (on) c.Fill(m - 4 * s, y, c.w - 2 * m + 8 * s, rh, White);
            const std::string v = Canvas::Fit(r.value, s, (c.w - 2 * m) * 6 / 10);
            const int vw = Canvas::TextWidth(v, s);
            c.Text(m, y + s, Canvas::Fit(r.label, s, right - m - vw - 16 * s), s, ink);
            c.Text(right - vw, y + s, v, s, ink);
        }
        const std::string note = Note();
        const int hintY = c.h - m - Canvas::TextHeight(s);
        // (The note: up to three lines over the buttons.)
        const std::vector<std::string> lines = Wrap(note, (c.w - 2 * m) / (8 * s), 3);
        for (size_t i = 0; i < lines.size(); i++)
            c.Text(m, hintY - 8 * s - (int)(lines.size() - i) * rh, lines[i], s, White);
        c.Text(m, hintY, page == Main ? ds ? "A Change   B Close   - ROM list" : "A Choose   B Close   - ROM list" : page == List ? "Left/Right Page   B Back   + Close" : "A Choose   B Back   + Close", s, White);
    }

private:
    struct Row { std::string label, value; bool dim = false; };

    static int Scale(const Canvas& c) { return std::max(1, c.h / 360); }
    static int RowHeight(const Canvas& c) { return Canvas::TextHeight(Scale(c)) + 2 * Scale(c); }
    static int Margin(const Canvas& c) { return 16 * Scale(c); }
    static int HeadHeight(const Canvas& c) { return RowHeight(c) * 3 / 2; }
    static int Visible(const Canvas& c) { return std::max(1, (c.h - 2 * Margin(c) - HeadHeight(c) - RowHeight(c) * 9 / 2) / RowHeight(c)); }

    void Go(Page p, int row)
    {
        page = p;
        selected = row;
        top = 0;
    }
    Action Back()
    {
        if (page == Main) return Action::Close;
        if (page == List) Go(Account, 2);
        else Go(Main, ds ? 2 : 0);
        return Action::None;
    }
    // The server's lines are in capitals (achievements.cpp): "12 OF 50 UNLOCKED" as a sentence.
    static std::string Sentence(std::string t)
    {
        for (size_t i = 1; i < t.size(); i++) t[i] = (char)std::tolower((unsigned char)t[i]);
        return t;
    }
    std::vector<Row> Rows() const
    {
        std::vector<Row> r;
        if (page == Main)
        {
            if (ds) r.push_back({ "Frame rate", fps60 ? "60 FPS" : "30 FPS" });
            if (ds) r.push_back({ "3D resolution", std::to_string(lines) + (lines == 192 ? "p (DS)" : "p") });
            r.push_back({ "RetroAchievements", raOn ? "On" : "Off" });
        }
        else if (page == Account)
        {
            const bool in = Achievements::LoggedIn();
            r.push_back({ "RetroAchievements", raOn ? "On" : "Off" });
            r.push_back({ in ? "Log out" : "Log in", in ? Achievements::AccountLine() : Sentence(Achievements::AccountLine()) });
            r.push_back({ "Achievements", raOn ? Sentence(Achievements::GameLine()) : "-", !Achievements::Active() });
        }
        else if (page == List)
            for (const Achievements::Row& a : list)
                r.push_back({ a.title, a.unlocked ? "Unlocked" : a.progress.empty() ? std::to_string(a.points) + " pts" : a.progress, !a.unlocked });
        return r;
    }
    std::string Note() const
    {
        if (page == Main) return askLeave ? "Press - again for the ROM list. Anything not saved in the game is lost." : std::string();
        if (page == Account && !Achievements::LoggedIn() && !Achievements::Detail().empty()) return Sentence(Achievements::Detail());
        // (Wide map loading gives the game more memory than a DS has, which RetroAchievements cannot read.)
        if (page == Account && raOn && ds && wideMapNote) return "Wide map loading is off in this game while this is on, from the next start.";
        if (page == List && selected >= 0 && selected < (int)list.size()) return list[selected].description;
        return {};
    }
    static std::vector<std::string> Wrap(const std::string& t, int width, int most)
    {
        std::vector<std::string> out;
        std::string line;
        for (size_t at = 0; at < t.size();)
        {
            size_t end = t.find(' ', at);
            if (end == std::string::npos) end = t.size();
            const std::string word = t.substr(at, end - at);
            at = end + 1;
            if (!line.empty() && (int)(line.size() + 1 + word.size()) > width)
            {
                out.push_back(line);
                line.clear();
            }
            line += (line.empty() ? "" : " ") + word;
        }
        if (!line.empty()) out.push_back(line);
        if ((int)out.size() > most) { out.resize(most); out.back() += "..."; }
        return out;
    }

    // ---- the keyboard
    static constexpr int KeyRows = 4, KeyCols = 10;
    static const char* const* Keys(int layer)
    {
        static const char* const layers[3][KeyRows] = {
            { "1234567890", "QWERTYUIOP", "ASDFGHJKL-", "ZXCVBNM_.@" },
            { "1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm_.@" },
            { "!\"#$%&'()*", "+,-./:;<=>", "?@[\\]^_`{|", "}~        " } };
        return layers[layer];
    }
    static void KeyPlace(const Canvas& c, int& x, int& y, int& cell)
    {
        const int s = Scale(c);
        cell = 40 * s;
        x = (c.w - KeyCols * cell) / 2;
        y = Margin(c) + RowHeight(c) * 7 / 2;
    }
    Action Type(const Input& in, const Canvas& c)
    {
        if (in.up) keyRow = (keyRow + KeyRows - 1) % KeyRows;
        if (in.down) keyRow = (keyRow + 1) % KeyRows;
        if (in.left) keyCol = (keyCol + KeyCols - 1) % KeyCols;
        if (in.right) keyCol = (keyCol + 1) % KeyCols;
        if (in.x) layer = (layer + 2) % 3; // (small letters, capitals, signs)
        bool press = in.a;
        if (in.tapX >= 0)
        {
            int x, y, cell;
            KeyPlace(c, x, y, cell);
            const int col = in.tapX < x ? -1 : (in.tapX - x) / cell, row = in.tapY < y ? -1 : (in.tapY - y) / cell;
            press = col >= 0 && col < KeyCols && row >= 0 && row < KeyRows;
            if (press) { keyCol = col; keyRow = row; }
        }
        if (press && typed.size() < 64) typed += Keys(layer)[keyRow][keyCol];
        if (in.b)
        {
            if (!typed.empty()) typed.pop_back();
            else Go(Account, 1); // (nothing left to delete: not logging in)
        }
        if (in.plus && !typed.empty())
        {
            if (password)
            {
                Go(Account, 1);
                return Action::LogIn; // (user and typed)
            }
            user = typed;
            Forget();
            password = true;
        }
        return Action::None;
    }
    void DrawKeys(Canvas& c)
    {
        const int s = Scale(c), m = Margin(c), rh = RowHeight(c);
        c.Text(m, m, password ? "RetroAchievements password" : "RetroAchievements user name", s, White);
        const std::string shown = (password ? std::string(typed.size(), '*') : typed) + "_";
        const size_t room = (size_t)std::max(1, (c.w - 2 * m) / (8 * s));
        c.Text(m, m + rh * 3 / 2, shown.size() > room ? shown.substr(shown.size() - room) : shown, s, White);
        int x, y, cell;
        KeyPlace(c, x, y, cell);
        for (int r = 0; r < KeyRows; r++)
            for (int k = 0; k < KeyCols; k++)
            {
                const bool on = r == keyRow && k == keyCol;
                if (on) c.Fill(x + k * cell, y + r * cell, cell, cell, White);
                c.Text(x + k * cell + (cell - 8 * s) / 2, y + r * cell + (cell - 16 * s) / 2, std::string(1, Keys(layer)[r][k]), s, on ? Black : White);
            }
        c.Text(m, c.h - m - Canvas::TextHeight(s), std::string("A Type   B ") + (typed.empty() ? "Cancel" : "Delete") + "   X Shift/Symbols   + " + (password ? "Log in" : "Next"), s, White);
    }
};
