// Rubi's outfit colour (outfit_colour in neverdead.ini): her clothes' textures are
// recoloured where the GPU emulation first reads them (the texture hook).
// They're DXT1/DXT5: each 4x4 block's colours are two end colours and 2-bit
// picks between them, so recolouring a block is recolouring its two colours -
// the same for every mip level, and no untiling. Her top shares its texture
// with her skin and tattoos, so only its red is recoloured there.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace nd::outfit
{
    enum Colour { kOriginal, kRed, kBlue, kBlack, kWhite, kGreen, kPurple, kPink, kCount };
    inline const char* const kNames[kCount] = { "Original", "Red", "Blue", "Black", "White", "Green", "Purple", "Pink" };

    struct Hsv { float h, s, v; };

    inline Hsv ToHsv(float r, float g, float b)
    {
        float mx = std::max({ r, g, b }), mn = std::min({ r, g, b }), d = mx - mn;
        float h = 0;
        if (d > 1e-6f)
        {
            if (mx == r) h = std::fmod((g - b) / d, 6.0f);
            else if (mx == g) h = (b - r) / d + 2;
            else h = (r - g) / d + 4;
            h *= 60;
            if (h < 0) h += 360;
        }
        return { h, mx > 0 ? d / mx : 0, mx };
    }

    inline void FromHsv(Hsv c, float& r, float& g, float& b)
    {
        float C = c.v * c.s, X = C * (1 - std::fabs(std::fmod(c.h / 60, 2.0f) - 1)), m = c.v - C;
        float rr = 0, gg = 0, bb = 0;
        int seg = int(c.h / 60) % 6;
        switch (seg)
        {
        case 0: rr = C; gg = X; break;
        case 1: rr = X; gg = C; break;
        case 2: gg = C; bb = X; break;
        case 3: gg = X; bb = C; break;
        case 4: rr = X; bb = C; break;
        default: rr = C; bb = X; break;
        }
        r = rr + m; g = gg + m; b = bb + m;
    }

    inline void From565(uint16_t c, float& r, float& g, float& b)
    {
        r = ((c >> 11) & 31) / 31.0f;
        g = ((c >> 5) & 63) / 63.0f;
        b = (c & 31) / 31.0f;
    }

    inline uint16_t To565(float r, float g, float b)
    {
        auto q = [](float v, int max) { return int(std::clamp(v, 0.0f, 1.0f) * max + 0.5f); };
        return uint16_t(q(r, 31) << 11 | q(g, 63) << 5 | q(b, 31));
    }

    // Skin (her hands, feet, face) stays: warm, fairly saturated and light.
    // Lips and other strong reds stay too.
    inline bool Skin(float r, float g, float b)
    {
        Hsv c = ToHsv(r, g, b);
        if ((c.h <= 15 || c.h >= 340) && c.s > 0.4f && c.v > 0.25f)
            return true;
        return c.h >= 5 && c.h <= 34 && c.s >= 0.25f && c.s <= 0.7f && c.v >= 0.45f;
    }

    inline void Recolour(float& r, float& g, float& b, Colour to)
    {
        Hsv c = ToHsv(r, g, b);
        switch (to)
        {
        case kBlack:
            c.v *= 0.32f;
            c.s *= 0.25f;
            break;
        case kWhite:
            c.v = 0.5f + 0.5f * c.v;
            c.s *= 0.12f;
            break;
        default:
        {
            static const float kHue[kCount] = { 0, 2, 218, 0, 0, 115, 278, 330 };
            c.h = kHue[to];
            // Her trousers are dull brown leather: give the new colour some
            // strength (not neon).
            c.s = std::clamp(0.15f + c.s, 0.0f, 0.7f);
            c.v = std::min(1.0f, c.v * 1.05f);
            break;
        }
        }
        FromHsv(c, r, g, b);
    }

    // Fracture: Jet's skin tone (skin_colour). Normal tones scale brightness and
    // warmth; the alien ones take a new hue with the skin's shading kept.
    enum SkinTone { kSkinOriginal, kSkinPale, kSkinTan, kSkinBrown, kSkinDark, kSkinGreen, kSkinBlue, kSkinGrey,
                    kSkinPurple, kSkinRed, kSkinGold, kSkinInferno, kSkinCount };
    inline const char* const kSkinNames[kSkinCount] = { "Original", "Pale", "Tan", "Brown", "Dark", "Alien green",
                                                        "Alien blue", "Alien grey", "Alien purple", "Alien red", "Gold", "Inferno" };

    inline void RecolourSkin(float& r, float& g, float& b, int to)
    {
        Hsv c = ToHsv(r, g, b);
        switch (to)
        {
        case kSkinPale: c.v = std::min(1.0f, c.v * 1.18f + 0.04f); c.s *= 0.62f; break;
        case kSkinTan: c.h = 24; c.s = std::min(0.8f, c.s * 1.15f); c.v *= 0.86f; break;
        case kSkinBrown: c.h = 22; c.s = std::min(0.8f, c.s * 1.2f); c.v *= 0.62f; break;
        case kSkinDark: c.h = 18; c.s = std::min(0.75f, c.s * 1.1f); c.v *= 0.4f; break;
        case kSkinGreen: c.h = 105; c.s = std::clamp(c.s * 1.1f, 0.3f, 0.7f); break;
        case kSkinBlue: c.h = 205; c.s = std::clamp(c.s * 1.1f, 0.3f, 0.7f); break;
        case kSkinGrey: c.h = 210; c.s *= 0.15f; c.v *= 0.9f; break;
        case kSkinPurple: c.h = 275; c.s = std::clamp(c.s * 1.1f, 0.3f, 0.65f); break;
        case kSkinRed: c.h = 356; c.s = std::clamp(c.s * 1.3f, 0.45f, 0.8f); c.v *= 0.9f; break;
        case kSkinGold: c.h = 43; c.s = std::clamp(c.s * 1.4f, 0.5f, 0.85f); c.v = std::min(1.0f, c.v * 1.1f); break;
        case kSkinInferno:
        {
            // Burning: the skin goes charred (dark red-black) and its darker
            // detail - creases, pores, stubble - glows like embers / lava
            // cracks, orange to yellow (matches the Fire suit).
            float glow = std::clamp((0.64f - c.v) / 0.4f, 0.0f, 1.0f);
            glow = glow * glow * (3 - 2 * glow);
            c.h = 6 + 40 * glow;
            c.s = std::clamp(0.85f + 0.1f * glow, 0.0f, 1.0f);
            c.v = std::min(1.0f, 0.16f + 0.1f * c.v + 0.8f * glow);
            break;
        }
        default: break;
        }
        FromHsv(c, r, g, b);
    }

    // Her hair is near black (brightness up to about 0.25): a new colour is
    // the colour scaled by its brightness, lifted so the strands still show.
    enum Hair { kHairOriginal, kBlonde, kPlatinum, kRedHair, kPinkHair, kBlueHair, kPurpleHair, kGreenHair, kBrownHair, kHairCount };
    inline const char* const kHairNames[kHairCount] = { "Original", "Blonde", "Platinum", "Red", "Pink", "Blue", "Purple", "Green", "Brown" };

    inline void RecolourHair(float& r, float& g, float& b, int to)
    {
        static const float kTint[kHairCount][3] = {
            { 1, 1, 1 }, { 0.95f, 0.78f, 0.42f }, { 0.93f, 0.91f, 0.86f }, { 0.78f, 0.14f, 0.08f }, { 0.96f, 0.42f, 0.68f },
            { 0.16f, 0.36f, 0.92f }, { 0.55f, 0.24f, 0.86f }, { 0.16f, 0.66f, 0.30f }, { 0.48f, 0.30f, 0.16f },
        };
        float v = std::max({ r, g, b });
        float f = std::clamp(0.22f + v * 4.5f, 0.0f, 1.2f);
        const float* t = kTint[std::clamp(to, 0, int(kHairCount) - 1)];
        // Past full brightness, towards white (highlights).
        float w = std::max(0.0f, f - 1.0f);
        r = std::min(1.0f, t[0] * f + w);
        g = std::min(1.0f, t[1] * f + w);
        b = std::min(1.0f, t[2] * f + w);
    }

    // Which blocks to recolour.
    enum class Pick { kNotSkin, kRed, kAll, kCamo, kOrange, kSkin };


    inline bool Picked(Pick pick, float r, float g, float b)
    {
        switch (pick)
        {
        case Pick::kAll:
            return true;
        case Pick::kRed:
        {
            // Her top: a deep red (her skin is orange-pink, h about 20).
            Hsv c = ToHsv(r, g, b);
            return (c.h >= 335 || c.h <= 10) && c.s >= 0.4f;
        }
        case Pick::kSkin:
        {
            // Skin: warm, from pale to deep (not the white teeth / eyes, not dark gear).
            Hsv c = ToHsv(r, g, b);
            return (c.h <= 40 || c.h >= 345) && c.s >= 0.16f && c.s <= 0.75f && c.v >= 0.14f;
        }
        case Pick::kCamo:
        {
            // Fracture, Jet Brody's armour: the red panels.
            Hsv c = ToHsv(r, g, b);
            return (c.h >= 340 || c.h <= 16) && c.s >= 0.35f && c.v >= 0.12f;
        }
        case Pick::kOrange:
        {
            // ... and the dark grey plates (near-neutral, not the white markings).
            Hsv c = ToHsv(r, g, b);
            return c.s < 0.22f && c.v >= 0.06f && c.v < 0.62f;
        }
        default:
            return !Skin(r, g, b);
        }
    }

    // Recolours one DXT colour block (8 bytes, little-endian colours) in place.
    // `alwaysFour`: DXT3/5 colour blocks, always 4 colours whatever their order.
    inline void RecolourColourBlock(uint8_t* p, int to, Pick pick, bool alwaysFour, bool hair = false)
    {
        uint16_t c0 = uint16_t(p[0] | p[1] << 8), c1 = uint16_t(p[2] | p[3] << 8);
        float r0, g0, b0, r1, g1, b1;
        From565(c0, r0, g0, b0);
        From565(c1, r1, g1, b1);
        // Fracture's armour: each end colour on its own (a block that straddles
        // camo and a stripe keeps the stripe - no blocky edges).
        bool perEnd = pick == Pick::kCamo || pick == Pick::kSkin;   // Fracture's red panels / skin
        bool pick0 = true, pick1 = true;
        if (perEnd)
        {
            pick0 = Picked(pick, r0, g0, b0);
            pick1 = Picked(pick, r1, g1, b1);
            if (!pick0 && !pick1)
                return;
        }
        else if (!Picked(pick, (r0 + r1) / 2, (g0 + g1) / 2, (b0 + b1) / 2))
            return;
        if (perEnd && pick == Pick::kSkin)
        {
            if (pick0)
                RecolourSkin(r0, g0, b0, to);
            if (pick1)
                RecolourSkin(r1, g1, b1, to);
        }
        else if (perEnd)
        {
            // Fracture's suit colour 8 = Fire: deep red in the shadows, through
            // orange, to yellow where the panels are brightest.
            auto fire = [](float& r, float& g, float& b) {
                Hsv c = ToHsv(r, g, b);
                float t = std::clamp((c.v - 0.15f) / 0.55f, 0.0f, 1.0f);
                c.h = 2 + 48 * t * t;
                c.s = std::clamp(0.95f - 0.25f * t, 0.0f, 1.0f);
                c.v = std::min(1.0f, 0.25f + c.v * 1.25f);
                FromHsv(c, r, g, b);
            };
            if (pick0)
                to == kCount ? fire(r0, g0, b0) : Recolour(r0, g0, b0, Colour(to));
            if (pick1)
                to == kCount ? fire(r1, g1, b1) : Recolour(r1, g1, b1, Colour(to));
        }
        else if (pick == Pick::kOrange)
        {
            // Fracture's grey plates: a shade, not a colour (1 darker, 2 lighter).
            auto shade = [&](float& r, float& g, float& b) {
                float k = to == 1 ? 0.45f : 1.0f;
                float add = to == 2 ? 0.28f : 0.0f;
                r = std::min(1.0f, r * k + add * (1 - r));
                g = std::min(1.0f, g * k + add * (1 - g));
                b = std::min(1.0f, b * k + add * (1 - b));
            };
            shade(r0, g0, b0);
            shade(r1, g1, b1);
        }
        else if (hair)
        {
            RecolourHair(r0, g0, b0, to);
            RecolourHair(r1, g1, b1, to);
        }
        else
        {
            Recolour(r0, g0, b0, Colour(to));
            Recolour(r1, g1, b1, Colour(to));
        }
        uint16_t n0 = To565(r0, g0, b0), n1 = To565(r1, g1, b1);
        uint32_t bits = uint32_t(p[4] | p[5] << 8 | p[6] << 16 | uint32_t(p[7]) << 24);
        if (!alwaysFour)
        {
            bool fourColour = c0 > c1;
            // Keep the block's mode (4 colours, or 3 + transparent): swap the
            // colours and their indices if their order flipped.
            if (fourColour ? n0 <= n1 : n0 > n1)
            {
                if (n0 == n1)
                {
                    // Both the same colour: a 4-colour block that's all colour 0.
                    if (n0 == 0)
                        n0 = 1;
                    n1 = uint16_t(n0 - 1);
                    bits = 0;
                }
                else
                {
                    std::swap(n0, n1);
                    uint32_t out = 0;
                    for (int k = 0; k < 16; k++)
                    {
                        uint32_t idx = (bits >> (2 * k)) & 3;
                        if (fourColour)
                            idx = idx ^ 1;               // 0<->1, 2<->3
                        else if (idx < 2)
                            idx ^= 1;                    // 0<->1; 2 (mid) and 3 (transparent) stay
                        out |= idx << (2 * k);
                    }
                    bits = out;
                }
            }
        }
        p[0] = uint8_t(n0); p[1] = uint8_t(n0 >> 8);
        p[2] = uint8_t(n1); p[3] = uint8_t(n1 >> 8);
        p[4] = uint8_t(bits); p[5] = uint8_t(bits >> 8); p[6] = uint8_t(bits >> 16); p[7] = uint8_t(bits >> 24);
    }

    // Recolours DXT1 (8-byte blocks) or DXT5 (16-byte blocks: alpha, then colour) data.
    inline void RecolourDxt(uint8_t* blocks, size_t bytes, bool dxt5, int to, Pick pick, bool hair = false)
    {
        size_t stride = dxt5 ? 16 : 8;
        for (size_t i = 0; i + stride <= bytes; i += stride)
            RecolourColourBlock(blocks + i + (dxt5 ? 8 : 0), to, pick, dxt5, hair);
    }

    inline void RecolourDxt1(uint8_t* blocks, size_t count, Colour to)
    {
        RecolourDxt(blocks, count * 8, false, to, Pick::kNotSkin);
    }
}
