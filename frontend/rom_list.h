// The ROM list: white text on black, a file a line, the chosen one inverted. Drawn on a Canvas, so
// that the Switch (switch_platform.cpp) and the tests (tests/plain_ui.cpp) show the same thing.
#pragma once
#include <algorithm>
#include <string>
#include <vector>
#include "canvas.h"

struct RomList
{
    static constexpr uint32_t Black = 0xFF000000, White = 0xFFFFFFFF, Grey = 0xFF808080;

    struct Row { std::string title; bool playable; };
    std::vector<Row> rows;
    std::string romsFolder; // (named when there are none)
    std::string note;       // one line over the buttons (why a ROM does not start)
    int selected = 0, top = 0;

    static int Scale(const Canvas& c) { return std::max(1, c.h / 360); }
    static int RowHeight(const Canvas& c) { return Canvas::TextHeight(Scale(c)) + 2 * Scale(c); }
    static int Margin(const Canvas& c) { return 16 * Scale(c); }
    static int Visible(const Canvas& c) { return std::max(1, (c.h - 2 * Margin(c) - 2 * RowHeight(c)) / RowHeight(c)); }

    // by: rows down (up: negative). One step past either end goes round to the other; a page stops there.
    void Move(int by)
    {
        const int n = (int)rows.size();
        if (!n) return;
        note.clear();
        if (by == 1 || by == -1) selected = (selected + by + n) % n;
        else selected = std::clamp(selected + by, 0, n - 1);
    }
    // The row at a point of the canvas, or -1.
    int RowAt(const Canvas& c, int y) const
    {
        const int r = y < Margin(c) ? -1 : (y - Margin(c)) / RowHeight(c);
        return r >= 0 && r < Visible(c) && top + r < (int)rows.size() ? top + r : -1;
    }

    void Draw(Canvas& c)
    {
        const int s = Scale(c), rh = RowHeight(c), m = Margin(c), seen = Visible(c);
        c.Fill(0, 0, c.w, c.h, Black);
        if (rows.empty())
        {
            c.Text(m, m, "No ROMs found.", s, White);
            c.Text(m, m + rh, Canvas::Fit("Put .nds and .gba files in " + romsFolder, s, c.w - 2 * m), s, White);
        }
        top = std::clamp(top, std::max(0, selected - seen + 1), std::max(0, selected));
        for (int i = 0; i < seen && top + i < (int)rows.size(); i++)
        {
            const Row& r = rows[top + i];
            const bool on = top + i == selected;
            const int y = m + i * rh;
            if (on) c.Fill(m - 4 * s, y, c.w - 2 * m + 8 * s, rh, r.playable ? White : Grey);
            c.Text(m, y + s, Canvas::Fit(r.title, s, c.w - 2 * m), s, on ? Black : r.playable ? White : Grey);
        }
        const int line = c.h - m - Canvas::TextHeight(s);
        if (!note.empty()) c.Text(m, line - rh, Canvas::Fit(note, s, c.w - 2 * m), s, White);
        c.Text(m, line, rows.empty() ? "+ Exit" : "A Play   + Exit", s, White);
        if ((int)rows.size() > seen)
        {
            const std::string at = std::to_string(selected + 1) + "/" + std::to_string(rows.size());
            c.Text(c.w - m - Canvas::TextWidth(at, s), line, at, s, White);
        }
    }
};
