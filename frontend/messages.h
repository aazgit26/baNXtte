// What is shown over a game: a line of text at the top, and RetroAchievements' unlocks at the bottom.
// White on black, as the rest. For the DS and the GBA games.
#pragma once
#include <algorithm>
#include <deque>
#include <string>
#include <vector>
#include <SDL2/SDL.h>
#include "achievements.h"
#include "canvas.h"

inline void DrawMessage(Canvas& canvas, const std::string& message)
{
    const int sc = std::max(1, canvas.h / 360);
    const std::string text = Canvas::Fit(message, sc, canvas.w - 8 * sc);
    canvas.Fill(0, 0, Canvas::TextWidth(text, sc) + 8 * sc, Canvas::TextHeight(sc), 0xFF000000);
    canvas.Text(4 * sc, 0, text, sc, 0xFFFFFFFF);
}

// One unlock at a time, for a few seconds each.
struct UnlockBanner
{
    std::deque<Achievements::Unlock> next;
    Achievements::Unlock now;
    bool on = false;
    uint32_t start = 0;

    // True if it drew something.
    bool Draw(Canvas& canvas)
    {
        if (on && SDL_GetTicks() - start >= 4300) on = false;
        if (!on)
        {
            if (!Achievements::PopUnlock(now))
            {
                if (next.empty()) return false;
                now = std::move(next.front());
                next.pop_front();
            }
            on = true;
            start = SDL_GetTicks();
        }
        const int sc = std::max(1, canvas.h / 360), pad = 6 * sc, line = Canvas::TextHeight(sc);
        const std::string head = now.mastery ? "Game mastered" : "Achievement unlocked";
        const std::string name = Canvas::Fit(now.name.empty() ? now.title : now.name, sc, canvas.w * 2 / 3);
        const std::string points = now.mastery
            ? std::to_string(now.gamePoints) + " of " + std::to_string(now.gamePointsTotal) + " points"
            : std::to_string(now.points) + (now.points == 1 ? " point" : " points");
        std::vector<uint32_t> badge;
        int bw = 0, bh = 0;
        const bool hasBadge = !now.badge.empty() && Achievements::Badge(now.badge, false, badge, bw, bh) && bw > 0 && bh > 0;
        const int bs = hasBadge ? 3 * line : 0, left = hasBadge ? bs + pad : 0;
        const int w = left + std::max({ Canvas::TextWidth(head, sc), Canvas::TextWidth(name, sc), Canvas::TextWidth(points, sc) }) + 2 * pad;
        const int x = (canvas.w - w) / 2, y = canvas.h - 3 * line - 2 * pad - 12 * sc;
        canvas.Fill(x, y, w, 3 * line + 2 * pad, 0xFF000000);
        for (int yy = 0; yy < bs; yy++)
            for (int xx = 0; xx < bs; xx++)
                canvas.Fill(x + pad + xx, y + pad + yy, 1, 1, badge[(size_t)(yy * bh / bs) * bw + xx * bw / bs] | 0xFF000000u);
        const std::string* const lines[3] = { &head, &name, &points };
        for (int i = 0; i < 3; i++) canvas.Text(x + pad + left, y + pad + i * line, *lines[i], sc, 0xFFFFFFFF);
        return true;
    }
};
