#pragma once
// Small helpers with no game code in them, so they can be tested on their own.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace kip {
    struct Box {
        float x, y, w, h;  // bottom-left corner + size
    };

    inline bool overlaps(Box const& a, Box const& b, float margin) {
        return a.x < b.x + b.w + margin && b.x < a.x + a.w + margin &&
               a.y < b.y + b.h + margin && b.y < a.y + a.h + margin;
    }

    // Picks a place for a button (w x h) on a screen of size (screenW x screenH) where it doesn't touch any
    // obstacle. Tries the corners and edge middles first, then scans the screen. Returns the button's CENTER.
    inline std::pair<float, float> pickFreeSpot(float screenW, float screenH, float w, float h,
                                                std::vector<Box> const& obstacles, float margin = 6.f, float inset = 8.f) {
        auto freeAt = [&](float cx, float cy) {
            Box me{cx - w / 2, cy - h / 2, w, h};
            if (me.x < 0 || me.y < 0 || me.x + w > screenW || me.y + h > screenH) return false;
            return std::none_of(obstacles.begin(), obstacles.end(), [&](Box const& o) { return overlaps(me, o, margin); });
        };
        float left = inset + w / 2, right = screenW - inset - w / 2;
        float bottom = inset + h / 2, top = screenH - inset - h / 2;
        float midX = screenW / 2, midY = screenH / 2;
        std::pair<float, float> preferred[] = {
            {left, top}, {right, top}, {left, bottom}, {right, bottom},
            {midX, top}, {midX, bottom}, {left, midY}, {right, midY},
        };
        for (auto [cx, cy] : preferred) {
            if (freeAt(cx, cy)) return {cx, cy};
        }
        // Everything near the edges is taken: scan the whole screen, nearest to the top-left first.
        std::pair<float, float> best{left, top};
        float bestScore = 1e30f;
        for (float cy = top; cy >= bottom; cy -= 10.f) {
            for (float cx = left; cx <= right; cx += 10.f) {
                if (!freeAt(cx, cy)) continue;
                float score = (cx - left) + (top - cy);
                if (score < bestScore) { bestScore = score; best = {cx, cy}; }
            }
        }
        return best;
    }

    // "12.5", "-30", " 4 " -> number. Anything else (empty, "abc", "1.2.3", "nan") -> nothing.
    inline std::optional<float> parseCoord(std::string text) {
        auto notSpace = [](unsigned char c) { return !std::isspace(c); };
        text.erase(text.begin(), std::find_if(text.begin(), text.end(), notSpace));
        text.erase(std::find_if(text.rbegin(), text.rend(), notSpace).base(), text.end());
        if (text.empty()) return std::nullopt;
        char* end = nullptr;
        double v = std::strtod(text.c_str(), &end);
        if (end != text.c_str() + text.size() || !std::isfinite(v) || std::fabs(v) > 1e7) return std::nullopt;
        return static_cast<float>(v);
    }

    // 150 -> "150", 12.5 -> "12.5", 3.14159 -> "3.14"
    inline std::string formatCoord(float v) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.2f", v);
        std::string s = buf;
        if (s.find('.') != std::string::npos) {
            while (s.back() == '0') s.pop_back();
            if (s.back() == '.') s.pop_back();
        }
        return s == "-0" ? "0" : s;
    }
}
