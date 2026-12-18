// The software-drawn overlay (messages, the pause menu, the ROM list): an ARGB buffer the size of
// the output, filled boxes and one fixed-width bitmap font. Nothing else.
#pragma once
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>
#include "font_spleen.h"

struct Canvas
{
    int w = 0, h = 0;
    std::vector<uint32_t> px; // ARGB; alpha 0 means "show the game underneath"
    // The rectangle drawn into since the last Clear: only that part is cleared and sent to the screen.
    int x0d = 0, y0d = 0, x1d = 0, y1d = 0;

    void Resize(int nw, int nh)
    {
        if (nw == w && nh == h) return;
        w = nw;
        h = nh;
        px.assign((size_t)w * h, 0);
        x0d = y0d = 0;
        x1d = w;
        y1d = h;
    }
    bool Dirty() const { return x1d > x0d && y1d > y0d; }
    void Clear()
    {
        for (int y = y0d; y < y1d; y++)
            std::fill(px.begin() + (size_t)y * w + x0d, px.begin() + (size_t)y * w + x1d, 0);
        x0d = w;
        y0d = h;
        x1d = y1d = 0;
    }
    void Fill(int x, int y, int rw, int rh, uint32_t argb)
    {
        const int x0 = std::max(0, x), y0 = std::max(0, y), x1 = std::min(w, x + rw), y1 = std::min(h, y + rh);
        if (x1 <= x0 || y1 <= y0) return;
        x0d = std::min(x0d, x0);
        y0d = std::min(y0d, y0);
        x1d = std::max(x1d, x1);
        y1d = std::max(y1d, y1);
        for (int yy = y0; yy < y1; yy++)
            std::fill(px.begin() + (size_t)yy * w + x0, px.begin() + (size_t)yy * w + x1, argb);
    }

    // Text sizes: `scale` 1 is 8 x 16 pixels a letter, 2 is 16 x 32 (its own sharper drawing), and so on.
    static int TextWidth(const std::string& s, int scale) { return Letters(s) * 8 * scale; }
    static int TextHeight(int scale) { return 16 * scale; }
    void Text(int x, int y, const std::string& s, int scale, uint32_t argb)
    {
        const bool big = scale % 2 == 0;
        const int k = big ? scale / 2 : scale, gw = big ? 16 : 8, gh = big ? 32 : 16;
        for (size_t at = 0; at < s.size(); x += gw * k)
        {
            const int g = Glyph(Next(s, at));
            for (int r = 0; r < gh; r++)
            {
                const unsigned bits = big ? Spleen::Big[g][r] : Spleen::Small[g][r];
                for (int c = 0; bits && c < gw;)
                {
                    if (!(bits >> (gw - 1 - c) & 1)) { c++; continue; }
                    int e = c + 1;
                    while (e < gw && (bits >> (gw - 1 - e) & 1)) e++;
                    Fill(x + c * k, y + r * k, (e - c) * k, k, argb);
                    c = e;
                }
            }
        }
    }
    // As much of the text as fits in `width` pixels, ending in "..." when cut.
    static std::string Fit(const std::string& s, int scale, int width)
    {
        const int room = std::max(0, width / (8 * scale));
        if (Letters(s) <= room) return s;
        std::string out;
        size_t at = 0;
        for (int i = 0; i + 3 < room && at < s.size(); i++)
        {
            const size_t from = at;
            Next(s, at);
            out.append(s, from, at - from);
        }
        return out + "...";
    }

private:
    // The next UTF-8 letter of s at `at` (moved past it); a byte that is not UTF-8 is one letter.
    static uint32_t Next(const std::string& s, size_t& at)
    {
        const unsigned char c = (unsigned char)s[at++];
        const int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (!more) return c;
        uint32_t v = c & (0x3F >> more);
        for (int i = 0; i < more; i++)
        {
            if (at >= s.size() || ((unsigned char)s[at] & 0xC0) != 0x80) return '?';
            v = v << 6 | ((unsigned char)s[at++] & 0x3F);
        }
        return v;
    }
    static int Letters(const std::string& s)
    {
        int n = 0;
        for (size_t at = 0; at < s.size(); n++) Next(s, at);
        return n;
    }
    static int Glyph(uint32_t c)
    {
        if (c >= 0x20 && c < 0x7F) return (int)c - 0x20;
        if (c >= 0xA0 && c < 0x100) return (int)c - 0xA0 + 95;
        return '?' - 0x20;
    }
};
