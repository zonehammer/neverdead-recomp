// NeverDead: PlayStation and keyboard / mouse button icons, drawn (no art from
// any disc). Each icon is a 40x40 cell of the button font (prompts.cpp). The
// look follows the PS3 version's own icons: a black disc with a thin grey rim and
// the coloured symbol, black pills with white L1 / R1 / L2 / R2, black discs with
// white L3 / R3 / L / R, a black play arrow for Start and a black bar for Select.
// Keyboard keys are black key caps with the key name (or a mouse) in white.
#pragma once
#include "prompt_art.h"

#include <algorithm>
#include <cmath>

namespace nd::nd_button_art
{
    using nd::prompt_art::Box;
    using nd::prompt_art::Label;
    using nd::prompt_art::Rgba;
    using nd::prompt_art::Seg;
    using nd::prompt_art::Symbol;

    enum class Shape { Disc, Pill, Key, Start, Select };
    constexpr int kCell = 40;

    // Signed distance to a rounded rectangle (negative inside).
    inline float RoundRect(float x, float y, float x0, float y0, float x1, float y1, float r)
    {
        float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
        float hx = (x1 - x0) * 0.5f - r, hy = (y1 - y0) * 0.5f - r;
        float qx = std::fabs(x - cx) - hx, qy = std::fabs(y - cy) - hy;
        float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
        return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
    }

    // Signed distance to the Start arrow (a triangle pointing right).
    inline float Arrow(float x, float y)
    {
        const float ax = 9, ay = 8, bx = 33, by = 20, cx = 9, cy = 32;
        auto edge = [](float px, float py, float x0, float y0, float x1, float y1) {
            float ex = x1 - x0, ey = y1 - y0, len = std::sqrt(ex * ex + ey * ey);
            return ((px - x0) * ey - (py - y0) * ex) / len;   // > 0 outside (clockwise winding)
        };
        float d = std::max({ edge(x, y, ax, ay, bx, by), edge(x, y, bx, by, cx, cy), edge(x, y, cx, cy, ax, ay) });
        return d - 1.5f;   // slightly rounded corners
    }

    inline float ShapeDistance(Shape s, float x, float y)
    {
        switch (s)
        {
        case Shape::Disc: return std::sqrt((x - 20) * (x - 20) + (y - 20) * (y - 20)) - 18.5f;
        case Shape::Pill: return RoundRect(x, y, 2, 8.5f, 38, 31.5f, 9);
        case Shape::Key: return RoundRect(x, y, 2.5f, 3.5f, 37.5f, 36.5f, 6);
        case Shape::Start: return Arrow(x, y);
        default: return RoundRect(x, y, 5, 13, 35, 27, 4);   // Select
        }
    }

    // Draws one icon into a 40x40 RGBA cell (replacing it). label: white text or
    // a mouse; otherwise sym (a face button symbol in its colour), or nothing.
    inline void Draw(Rgba* cell, Shape shape, const Label* label, Symbol sym)
    {
        std::vector<Seg> segs;
        std::vector<Box> fills;
        float width = 0, ringR = 0;
        int sr = 240, sg = 240, sb = 240;
        bool content = false;
        if (label)
        {
            float bw = shape == Shape::Pill ? 30 : 28, bh = shape == Shape::Pill ? 18 : 24;
            nd::prompt_art::LabelStrokes(*label, 20, 20, bw, bh, segs, fills, width);
            width *= 1.15f;
            content = true;
        }
        else if (sym >= Symbol::Cross && sym <= Symbol::Triangle)
        {
            segs = nd::prompt_art::SymbolStrokes(sym, 20, 20, 17, width, ringR);
            width *= 1.1f;
            nd::prompt_art::SymbolColour(sym, sr, sg, sb);
            content = true;
        }
        for (int y = 0; y < kCell; y++)
            for (int x = 0; x < kCell; x++)
            {
                float px = x + 0.5f, py = y + 0.5f;
                float d = ShapeDistance(shape, px, py);
                float a = std::clamp(0.5f - d, 0.0f, 1.0f);   // anti-aliased edge
                Rgba& o = cell[y * kCell + x];
                if (a <= 0)
                {
                    o = { 0, 0, 0, 0 };
                    continue;
                }
                // Black body, a touch lighter towards the top; a thin grey rim.
                float t = std::clamp(py / kCell, 0.0f, 1.0f);
                float body = 46 - 30 * t;
                float rim = std::clamp(1.0f - std::fabs(d + 1.0f) / 1.1f, 0.0f, 1.0f);
                float l = body + (150 - body) * rim * (shape == Shape::Start || shape == Shape::Select ? 0.0f : 0.8f);
                float r = l, g = l, b = l;
                if (content)
                {
                    float c = nd::prompt_art::Coverage(float(x), float(y), segs, width, 20, 20, ringR, &fills);
                    r += (sr - r) * c, g += (sg - g) * c, b += (sb - b) * c;
                }
                o = { uint8_t(std::clamp(r, 0.0f, 255.0f)), uint8_t(std::clamp(g, 0.0f, 255.0f)),
                      uint8_t(std::clamp(b, 0.0f, 255.0f)), uint8_t(a * 255) };
            }
    }
}
