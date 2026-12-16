// NeverDead cheats: the game's own development cheats, left in the retail exe,
// plus a toughness setting. Off by default; F1 > Cheats and the launcher.
//
// The engine keeps a set of named cheat flags per creature (its cheat
// component, handle at creature->vbase+16). The creature base class registers
// the names with their hashes (sub_82518AF8 -> sub_8268D070); sub_8268D8C0
// (set, hash) asks whether one is on, sub_8268D6F8 turns one on and
// sub_8268D7E0 off. The console command Cheat.ActivateCheat (sub_8268DBF8)
// walks the list of the players' creatures (0x828903D8: node->data->+8 is the
// creature's set) and turns the cheat on in each. The same is done here, so
// only Bryce gets them, never the enemies. Checks found in the code:
//  - Indismemberable  0x60CCE029  sub_8251E960: no limb can come off.
//  - ImunityToDamage  0x19D600AE  sub_8251B140 (taking damage): no damage.
//  - InfiniteHealth   0xD00DBCC4  sub_82518D48 (the per-frame cheat tick):
//                                 health (+76) refilled from its maximum (+80).
//  - InfiniteAmmo     0x0D41F336  sub_82646168 / sub_826463C8 (guns).
//  - KillAllAI        0x4004C0AF  sub_82518D48: kills every enemy once, then
//                                 the game turns it off again.
// (AutoDodge is registered but nothing reads it.)
//
// Toughness: sub_8251B140(creature, damage info) is where a creature takes a
// hit; the info's first float is the damage. Compared with the creature's
// maximum health it decides whether limbs come off (sub_8251BF68) and how
// much health goes. For Bryce it is divided by toughness / 100 for the call.
//
// The flags are applied from the cheat tick (sub_82518D48, run for every
// creature each frame on the game's thread), at most every 50 ms.
#include "game.h"
#if GAME_ND
#include "kernel/kernel.h"
#include "log.h"
#include "options.h"
#include "photo.h"
#include "ppc_context.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <string>

extern "C" void __imp__sub_82518D48(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_8251B140(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_82522DA8(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_8252F698(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_824E1268(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_8268D6F8(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_8268D7E0(PPCContext& ctx, uint8_t* base);

namespace nd::cheats
{
    namespace
    {
        constexpr uint32_t kPlayerList = 0x828903D8;
        constexpr int kMaxPlayers = 4;
        std::atomic<uint32_t> s_playerSets[kMaxPlayers] = {};
        std::atomic<bool> s_killAll{ false };
        std::atomic<bool> s_busy{ false };

        struct Cheat
        {
            uint32_t hash;
            const char* name;
            bool (*wanted)();
            bool applied;
        };
        Cheat s_cheats[] = {
            { 0x60CCE029, "No limb loss (Indismemberable)", [] { return options::NoLimbLoss(); }, false },
            { 0x19D600AE, "No damage (ImunityToDamage)", [] { return options::GodMode(); }, false },
            { 0xD00DBCC4, "Infinite health (InfiniteHealth)", [] { return options::InfiniteHealth(); }, false },
            { 0x0D41F336, "Infinite ammo (InfiniteAmmo)", [] { return options::InfiniteAmmo(); }, false },
        };
        constexpr uint32_t kKillAllAI = 0x4004C0AF;

        // Calls a guest function on a scratch frame well below the caller's stack.
        void Call(void (*fn)(PPCContext&, uint8_t*), PPCContext& c, uint8_t* base, uint32_t sp, uint32_t r3, uint32_t r4)
        {
            c.r1.u64 = sp;
            c.r3.u64 = r3;
            c.r4.u64 = r4;
            fn(c, base);
        }

        int PlayerSets(PPCContext& ctx, uint8_t* base, uint32_t* out)
        {
            PPCContext c = ctx;
            uint32_t sp = (ctx.r1.u32 - 4096) & ~15u;
            uint32_t it = sp + 112;   // the iterator, in our frame as in sub_8268DBF8
            Call(__imp__sub_82522DA8, c, base, sp, it, kPlayerList);
            int n = 0;
            for (int guard = 0; guard < 16; guard++)
            {
                uint32_t node = Ld32(it + 8);
                if (!node)
                    break;
                uint32_t entry = Ld32(node);
                uint32_t set = entry ? Ld32(entry + 8) : 0;
                if (set && n < kMaxPlayers)
                    out[n++] = set;
                Call(__imp__sub_8252F698, c, base, sp, it, 0);
            }
            Call(__imp__sub_824E1268, c, base, sp, it, 0);
            return n;
        }

        void Tick(PPCContext& ctx, uint8_t* base)
        {
            using clock = std::chrono::steady_clock;
            static clock::time_point last;
            auto now = clock::now();
            bool kill = s_killAll.load(std::memory_order_relaxed);
            if (!kill && now - last < std::chrono::milliseconds(50))
                return;
            if (s_busy.exchange(true))
                return;
            last = now;
            uint32_t sets[kMaxPlayers];
            int n = PlayerSets(ctx, base, sets);
            for (int i = 0; i < kMaxPlayers; i++)
                s_playerSets[i].store(i < n ? sets[i] : 0, std::memory_order_relaxed);
            if (n)
            {
                PPCContext c = ctx;
                uint32_t sp = (ctx.r1.u32 - 4096) & ~15u;
                for (Cheat& ch : s_cheats)
                {
                    bool want = ch.wanted();
                    if (!want && !ch.applied)
                        continue;
                    for (int i = 0; i < n; i++)
                        Call(want ? __imp__sub_8268D6F8 : __imp__sub_8268D7E0, c, base, sp, sets[i], ch.hash);
                    if (want != ch.applied)
                    {
                        Log("Cheats: %s %s (%d player%s)", ch.name, want ? "on" : "off", n, n == 1 ? "" : "s");
                        ch.applied = want;
                    }
                }
                if (kill && s_killAll.exchange(false))
                {
                    for (int i = 0; i < n; i++)
                        Call(__imp__sub_8268D6F8, c, base, sp, sets[i], kKillAllAI);
                    Log("Cheats: kill all enemies (KillAllAI)");
                    photo::SetToast("All enemies killed");
                }
            }
            s_busy = false;
        }

        bool IsPlayerSet(uint32_t set)
        {
            if (!set)
                return false;
            for (auto& s : s_playerSets)
                if (s.load(std::memory_order_relaxed) == set)
                    return true;
            return false;
        }
    }

    void KillAllEnemies() { s_killAll = true; }
}

PPC_FUNC(sub_82518D48)
{
    nd::cheats::Tick(ctx, base);
    __imp__sub_82518D48(ctx, base);
}

PPC_FUNC(sub_8251B140)
{
    int tough = nd::options::Toughness();
    uint32_t creature = ctx.r3.u32, info = ctx.r4.u32;
    if (tough > 100 && creature && info)
    {
        uint32_t vbase = nd::Ld32(nd::Ld32(creature + 4) + 4) + creature;
        if (nd::cheats::IsPlayerSet(nd::Ld32(vbase + 16)))
        {
            uint32_t bits = nd::Ld32(info);
            float damage, scaled;
            std::memcpy(&damage, &bits, 4);
            scaled = damage * 100.0f / float(tough);
            uint32_t scaledBits;
            std::memcpy(&scaledBits, &scaled, 4);
            nd::St32(info, scaledBits);
            static std::atomic<int> logged{ 0 };
            if (damage > 0 && logged.fetch_add(1) < 5)
                nd::Log("Cheats: toughness %d%%: damage to Bryce %.2f -> %.2f", tough, damage, scaled);
            __imp__sub_8251B140(ctx, base);
            nd::St32(info, bits);   // the caller may pass the same hit to others
            return;
        }
    }
    __imp__sub_8251B140(ctx, base);
}
#endif
