// NeverDead's own picture effects and their strength sliders (0 to 200 percent,
// 100 = the game's own look), shared by the launcher, the F1 menu and
// neverdead.ini. The order is that of xe::gpu::NdEffect (Xenia patch).
#pragma once

namespace nd::effects
{
    struct Effect
    {
        const char* key;
        const char* name;
        const char* help;
    };
    inline constexpr Effect kEffects[] = {
        { "effect_bloom", "Bloom", "The glow around bright things. 100% is the game's own, 0% is off." },
        { "effect_depth_of_field", "Depth of field", "The blur over things out of focus. 100% is the game's own, 0% is off." },
        { "effect_tint", "Colour tint", "The red flash when Bryce is hurt, and other tinted moments. 100% is the game's own, 0% is off." },
        { "effect_ambient_shadows", "Ambient shadows", "The soft dark in corners and creases. 100% is the game's own, 0% is off." },
        { "effect_fog", "Fog", "The haze over things far away. 100% is the game's own, 0% is off." },
        { "effect_light_shafts", "Light shafts", "The beams that lamps and windows throw. 100% is the game's own, 0% is off." },
        { "effect_light_glow", "Light glow", "The halo and haze around lamps. 100% is the game's own, 0% is off." },
    };
    inline constexpr int kCount = int(sizeof(kEffects) / sizeof(kEffects[0]));
    inline constexpr int kMax = 200, kStep = 5;
}
