// The paint, ink and torn paper the F1 menu and the launcher are made of, in the
// manner of the game's own menus and the Immortal Edition art: a torn band of
// yellow paint, yellow brush strokes, chalky white boxes, purple ink, a dark wall
// of old paper. Everything is computed here - nothing comes from the game's files.
// Plain C++17 with no platform code (the game's renderer bridge uses it too).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace nd::ink
{
    struct Rng
    {
        uint32_t s;
        explicit Rng(uint32_t seed) : s(seed * 2654435761u ^ 0x5A17B10Du) { if (!s) s = 1; for (int i = 0; i < 4; i++) Next(); }
        float Next()   // 0..1
        {
            s ^= s << 13;
            s ^= s >> 17;
            s ^= s << 5;
            return float(s >> 8) / 16777216.0f;
        }
        float In(float lo, float hi) { return lo + (hi - lo) * Next(); }
    };

    inline float Noise(float x, float y, uint32_t seed)
    {
        const int xi = int(std::floor(x)), yi = int(std::floor(y));
        const float fx = x - xi, fy = y - yi, sx = fx * fx * (3 - 2 * fx), sy = fy * fy * (3 - 2 * fy);
        auto v = [&](int a, int b) {
            uint32_t h = uint32_t(xi + a) * 374761393u + uint32_t(yi + b) * 668265263u + seed * 2246822519u;
            h = (h ^ (h >> 13)) * 1274126177u;
            return float((h ^ (h >> 16)) & 0xFFFF) / 65535.0f;
        };
        const float top = v(0, 0) + (v(1, 0) - v(0, 0)) * sx, low = v(0, 1) + (v(1, 1) - v(0, 1)) * sx;
        return top + (low - top) * sy;
    }
    inline float Fbm(float x, float y, uint32_t seed, int octaves = 4)
    {
        float sum = 0, amp = 1, total = 0;
        for (int o = 0; o < octaves; o++)
        {
            sum += Noise(x, y, seed + uint32_t(o) * 17) * amp;
            total += amp;
            x *= 2.17f, y *= 2.17f, amp *= 0.55f;
        }
        return sum / total;
    }
    inline float Clamp01(float v) { return std::min(std::max(v, 0.0f), 1.0f); }

    // A greyscale picture, 0..1.
    struct Mask
    {
        int w = 0, h = 0;
        std::vector<float> a;
        Mask() = default;
        Mask(int w_, int h_) : w(std::max(1, w_)), h(std::max(1, h_)), a(size_t(w) * h) {}
        float& At(int x, int y) { return a[size_t(y) * w + x]; }
        float Get(int x, int y) const { return x < 0 || y < 0 || x >= w || y >= h ? 0.0f : a[size_t(y) * w + x]; }
    };
    struct Colour { uint8_t r, g, b; };
    struct Image
    {
        int w = 0, h = 0;
        std::vector<uint8_t> rgba;   // straight alpha
    };

    constexpr Colour kYellow{ 255, 208, 12 }, kPurple{ 104, 46, 176 }, kBlack{ 10, 8, 10 }, kChalk{ 232, 232, 228 };

    // A mask in one colour, dirtied by `grime` (0 = flat).
    inline Image Tint(const Mask& m, Colour c, float grime = 0.0f, uint32_t seed = 1, float scale = 1)
    {
        Image out;
        out.w = m.w, out.h = m.h;
        out.rgba.resize(m.a.size() * 4);
        for (int y = 0; y < m.h; y++)
            for (int x = 0; x < m.w; x++)
            {
                const size_t i = size_t(y) * m.w + x;
                float tone = 1;
                if (grime > 0 && m.a[i] > 0)
                    tone -= grime * Clamp01((Fbm(x / (26 * scale), y / (9 * scale), seed, 4) - 0.50f) * 3.2f);
                out.rgba[i * 4] = uint8_t(c.r * tone);
                out.rgba[i * 4 + 1] = uint8_t(c.g * tone);
                out.rgba[i * 4 + 2] = uint8_t(c.b * tone);
                out.rgba[i * 4 + 3] = uint8_t(Clamp01(m.a[i]) * 255);
            }
        return out;
    }

    // The stroke under the chosen option: dry bristles at the left, solid paint, a point at the right.
    inline Mask Stroke(int w, int h, uint32_t seed)
    {
        Mask m(w, h);
        const float k = h / 60.0f, tail = std::min(w * 0.22f, 74 * k), tip = std::min(w * 0.2f, 150 * k);
        for (int y = 0; y < m.h; y++)
        {
            const float v = (y + 0.5f) / m.h * 2 - 1;   // -1 the top .. 1 the foot
            // Where this row of bristles touches down.
            const float bristle = Noise(3.5f, y / (2.6f * k), seed + 1), broad = Noise(1.5f, y / (9 * k), seed + 2);
            const float start = tail * (0.15f + 0.85f * Clamp01(std::abs(v - 0.15f) * 0.75f + (broad - 0.4f) * 0.8f)) * (0.35f + 0.65f * bristle);
            for (int x = 0; x < m.w; x++)
            {
                const float fx = x + 0.5f;
                const float rough = Fbm(x / (34 * k), v * 0.6f + 5, seed + 3, 4), fine = Noise(x / (5 * k), v > 0 ? 9.0f : 2.0f, seed + 4);
                float half = 0.70f + 0.30f * rough + 0.10f * fine;
                float middle = 0.02f;
                if (const float t = (fx - (w - tip)) / tip; t > 0)   // narrowing to the point, a little below the middle
                {
                    half *= std::pow(std::max(0.0f, 1 - t), 0.62f);
                    middle += 0.16f * t;
                }
                float a = Clamp01((half - std::abs(v - middle)) * m.h * 0.45f);
                a *= Clamp01((fx - start) / (2.2f * k));
                // Streaks where the brush ran dry: at both ends, and thin ones along the edges.
                const float streak = Noise(x / (95 * k), y / (1.7f * k), seed + 5);
                const float dry = Clamp01(1 - fx / (tail * 1.15f)) * 0.62f + Clamp01((fx - (w - tip * 1.6f)) / (tip * 1.6f)) * 0.26f +
                                  Clamp01(std::abs(v) - 0.6f) * 0.35f;
                a *= Clamp01((streak - dry) * 7 + 0.35f);
                m.At(x, y) = a;
            }
        }
        return m;
    }

    // A strip of chalky paint from the left edge, its end scraped off in thin lines.
    inline Mask Strip(int w, int h, uint32_t seed)
    {
        Mask m(w, h);
        const float k = h / 34.0f;
        for (int y = 0; y < m.h; y++)
        {
            const float v = (y + 0.5f) / m.h;
            const float reach = w * (0.80f - 0.10f * v) + 30 * k * Noise(0.5f, y / (2.2f * k), seed);
            const float line = Noise(7.5f, y / (1.6f * k), seed + 1), end = w * (0.86f + 0.14f * Noise(2.5f, y / (2 * k), seed + 2));
            for (int x = 0; x < m.w; x++)
            {
                const float edge = std::min(v - 0.05f * Fbm(x / (22 * k), 1, seed + 3), 0.90f + 0.10f * Fbm(x / (18 * k), 8, seed + 4) - v);
                float a = Clamp01(edge * m.h * 0.8f) * Clamp01((reach - x) / (1.5f * k));
                if (line > 0.62f && x < end && v > 0.3f)
                    a = std::max(a, Clamp01((line - 0.62f) * 6) * Clamp01((end - x) / (60 * k)));
                m.At(x, y) = a;
            }
        }
        return m;
    }

    // A painted box (a value, an arrow's square): straight, with chipped edges.
    inline Mask Box(int w, int h, uint32_t seed)
    {
        Mask m(w, h);
        const float k = h / 30.0f;
        for (int y = 0; y < m.h; y++)
            for (int x = 0; x < m.w; x++)
            {
                auto chip = [&](float along, float row) { return 2.6f * k * std::pow(Fbm(along / (13 * k), row, seed, 3), 2.0f) * 2; };
                const float in = std::min({ x + 1.0f - chip(float(y), 3), m.w - x - chip(float(y), 5), y + 1.0f - chip(float(x), 7), m.h - y - chip(float(x), 9) });
                m.At(x, y) = Clamp01(in);
            }
        return m;
    }

    inline void Disc(Mask& m, float cx, float cy, float r, float stretch = 1, float angle = 0)
    {
        const float c = std::cos(angle), s = std::sin(angle), reach = r * std::max(1.0f, stretch) + 2;
        for (int y = std::max(0, int(cy - reach)); y <= std::min(m.h - 1, int(cy + reach)); y++)
            for (int x = std::max(0, int(cx - reach)); x <= std::min(m.w - 1, int(cx + reach)); x++)
            {
                const float dx = x - cx, dy = y - cy, a = (dx * c + dy * s) / stretch, b = -dx * s + dy * c;
                m.At(x, y) = std::max(m.At(x, y), Clamp01(r + 0.5f - std::hypot(a, b)));
            }
    }

    // Flicked ink, 6 x 6 radii: flat, as in the art. way: the direction it was thrown.
    inline Mask Splat(int radius, uint32_t seed, float way = -0.6f)
    {
        Rng rng(seed);
        const float r = float(std::max(2, radius));
        Mask m(int(r * 6), int(r * 6));
        const float c = m.w * 0.5f, co = std::cos(way), si = std::sin(way);
        for (int y = 0; y < m.h; y++)
            for (int x = 0; x < m.w; x++)
            {
                const float dx = x - c, dy = y - c, along = (dx * co + dy * si) / (r * 1.5f), across = (-dx * si + dy * co) / (r * 0.8f);
                const float d = std::hypot(along, across);
                if (d > 2)
                    continue;
                const float nx = d > 0 ? along / d : 0, ny = d > 0 ? across / d : 0;
                const float spikes = Noise(nx * 6 + 40, ny * 6 + 40, seed + 21), lobes = Noise(nx * 1.7f + 9, ny * 1.7f + 9, seed + 20);
                float a = Clamp01((0.25f + lobes * 0.42f + spikes * spikes * 0.75f - d) * r * 0.8f);
                a *= Clamp01((Noise(along * 1.6f, across * 9, seed + 22) - 0.13f - 0.22f * d) * 9);   // dry brush
                m.At(x, y) = a;
            }
        for (int i = 0; i < 46; i++)
        {
            const float side = rng.In(-0.75f, 0.75f) * rng.Next(), a = way + side + (rng.Next() < 0.3f ? 3.1416f : 0);
            const float far_ = r * rng.In(0.8f, 2.7f), size = r * (0.012f + 0.085f * std::pow(rng.Next(), 3.0f));
            Disc(m, c + std::cos(a) * far_, c + std::sin(a) * far_, size, rng.In(1.2f, 4.0f), a);
        }
        return m;
    }

    // ---- The torn band of paint along the top ----
    // Where its lower edge is, for a page 1920 units wide (k pixels to a unit).
    inline float BandEdge(float x)   // units
    {
        auto at = [](float t, float a, float b) { t = Clamp01(t); return a + (b - a) * t * t * (3 - 2 * t); };
        float y = 148 + 6 * std::sin(x * 0.008f);
        y = at((x - 620) / 360, y, 172);
        if (x > 1000)
            y = at((x - 1000) / 250, 172, 78);
        if (x > 1250)
            y = at((x - 1250) / 620, 78, 24);
        return y + (Fbm(x / 34, 1.5f, 61, 5) - 0.5f) * 46 + (Fbm(x / 5, 4.5f, 62, 3) - 0.5f) * 11;
    }
    inline Mask Band(int w, float k, float from = 0)   // from: the unit its left edge is at
    {
        Mask m(w, int(std::ceil(212 * k)));
        for (int x = 0; x < m.w; x++)
        {
            const float ux = x / k + from, edge = BandEdge(ux) * k;
            for (int y = 0; y < m.h; y++)
            {
                const float uy = y / k;
                float a = Clamp01(edge - y);
                // Scratches through the paint, and dry lines near the torn edge.
                const float scratch = Noise(ux / 120, uy / 1.5f, 63) * Noise(ux / 420, uy / 14, 64);
                a *= 1 - Clamp01((scratch - 0.66f) * 9) * 0.85f;
                const float near_ = Clamp01(1 - (edge - y) / (26 * k));
                a *= 1 - Clamp01((Noise(ux / 60, uy / 2.2f, 65) - 0.70f) * 8) * near_;
                m.At(x, y) = a;
            }
        }
        return m;
    }

    // ---- The wall of old paper behind it all ----
    inline Image Wall(int w, int h)
    {
        Image out;
        out.w = w, out.h = h;
        out.rgba.resize(size_t(w) * h * 4);
        const float k = h / 1080.0f, page = w / k;   // the page is `page` units wide: 1920, or more on wide screens
        // Sheets, each cut off by a torn line: (x, y) a point on it, (dx, dy) the way to its inside.
        struct Sheet { float x, y, dx, dy, tone; int kind; };
        const Sheet sheets[] = {
            { 250, 420, -0.80f, 0.60f, 0.62f, 1 },            // halftone, lower left
            { 560, 900, -0.62f, -0.10f, 0.80f, 2 },           // print, behind the list
            { page - 330, 300, 0.97f, -0.24f, 0.78f, 3 },     // a map, right
            { page - 210, 760, 0.86f, 0.51f, 1.00f, 1 },      // halftone, lower right
            { 150, 240, -0.93f, -0.36f, 1.00f, 0 },           // a corner, upper left
        };
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
            {
                const float ux = (x + 0.5f) / k, uy = (y + 0.5f) / k;
                const float stain = Fbm(ux / 260, uy / 260, 7, 4), fibre = Fbm(ux / 9, uy / 9, 8, 2);
                float tone = 0.06f + 0.05f * stain;   // what lies behind the sheets
                int i = 0;
                for (const Sheet& s : sheets)
                {
                    i++;
                    const float along = (ux - s.x) * -s.dy + (uy - s.y) * s.dx;
                    const float inside = (ux - s.x) * s.dx + (uy - s.y) * s.dy + (Fbm(along / 130, float(i), 70, 4) - 0.5f) * 170 +
                                         (Fbm(along / 14, float(i), 71, 3) - 0.5f) * 16;
                    if (inside < -14)
                        continue;
                    if (inside < 0)
                    {
                        tone *= 0.55f + 0.45f * Clamp01(-inside / 14);   // its shadow
                        continue;
                    }
                    float t = s.tone * (0.16f + 0.30f * stain + 0.10f * fibre);
                    if (s.kind == 1)   // dots
                    {
                        const float a = (ux + uy) / 7.4f, b = (ux - uy) / 7.4f;
                        const float dot = std::hypot(a - std::floor(a) - 0.5f, b - std::floor(b) - 0.5f);
                        t *= 1 - 0.55f * Clamp01((0.22f + 0.34f * Fbm(ux / 120, uy / 120, 9, 3) - dot) * 7 * std::min(1.0f, k * 1.4f));
                    }
                    else if (s.kind == 2)   // lines of print, too worn to read
                    {
                        const float px = ux * 0.997f + uy * 0.08f, py = uy - ux * 0.08f;
                        const bool head = Noise(1, std::floor(py / 150), 10) > 0.55f;
                        const float line = head ? 74.0f : 21.0f, row = std::floor(py / line), in = py / line - row;
                        const float word = Noise(px / (line * 1.4f), row * 3.1f, 11), letter = Noise(px / (line * 0.22f), row * 7.7f, 12);
                        if (in > 0.22f && in < 0.74f && word > 0.28f && letter > 0.42f && std::fmod(px + 4000, 330.0f) > 26)
                            t *= 0.45f + 0.4f * Fbm(ux / 40, uy / 40, 13, 2);
                    }
                    else if (s.kind == 3)   // contour lines
                    {
                        const float level = Fbm(ux / 210, uy / 210, 14, 3) * 15, f = level - std::floor(level);
                        t *= 1 - 0.42f * Clamp01(1 - std::abs(f - 0.5f) * 13);
                    }
                    t += 0.22f * s.tone * Clamp01(1 - inside / (2.5f + 5 * Noise(along / 22, float(i), 72)));   // the torn white of its edge
                    tone = t;
                }
                // Creases and dirt; darker towards the middle and the foot.
                tone *= 1 - 0.5f * Clamp01((Noise(ux / 3, uy / 260, 15) * Noise(ux / 300, uy / 500, 16) - 0.62f) * 8);
                tone *= 0.55f + 0.9f * Fbm(ux / 420 + 3, uy / 420, 17, 3);
                tone *= 1 - 0.30f * Clamp01((uy - 700) / 380);
                uint8_t* p = &out.rgba[(size_t(y) * w + x) * 4];
                p[0] = uint8_t(255 * Clamp01(tone * 0.60f));
                p[1] = uint8_t(255 * Clamp01(tone * 0.44f));
                p[2] = uint8_t(255 * Clamp01(tone * 0.15f + 0.008f));
                p[3] = 255;
            }
        return out;
    }

    // Wears lettering drawn at `size` pixels, as printed on rough paper. Works on a w x h picture.
    inline void Wear(Mask& m, float size, uint32_t seed, float amount = 1)
    {
        for (int y = 0; y < m.h; y++)
            for (int x = 0; x < m.w; x++)
                if (float& a = m.At(x, y); a > 0)
                {
                    const float n = Fbm(x / (size * 0.16f), y / (size * 0.10f), seed, 4), fine = Noise(x / (size * 0.035f), y / (size * 0.035f), seed + 9);
                    a *= 1 - amount * Clamp01((n * 0.72f + fine * 0.28f - 0.60f) * 9);
                }
    }
}
