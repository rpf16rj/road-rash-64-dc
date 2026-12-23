/* Road Rash 64: start menu options. The hook points, record layouts and bike list come from the
 * offline cheats of linkssy2/RoadRash64Recompiled (GPL-3.0, native/src/rr64_offline_modifiers*).
 * Everything is applied where the game reads its data; the unlocked levels and bikes exist only in
 * memory, so the saved progress stays as it was. */
#include "recomp.h"
#include "dc_menu.h"
#include <stdio.h>

enum {
    CH_HEALTH = 1, CH_BIKE = 2, CH_WEAPONS = 4, CH_HITS = 8, CH_MOON = 16, CH_FREEZE = 32,
};

static uint32_t s_cheats = 0;
static int      s_unlocked = 0;

extern "C" void dc_cheats_menu(void) {
    static const dc_menu_item items[] = {
        { "Vida infinita",          CH_HEALTH },
        { "Moto indestrut\xEDvel",     CH_BIKE },
        { "Todas as armas",         CH_WEAPONS },
        { "Pancadas 4x mais fortes", CH_HITS },
        { "Gravidade lunar",        CH_MOON },
        { "Rivais parados",         CH_FREEZE },
    };
    s_unlocked = dc_menu_run("ROAD RASH 64", items, 6, &s_cheats);
}

#define G(a) ((gpr)(int32_t)(a))
#define W(a) ((uint32_t)MEM_W(0, G(a)))
#define H(a) ((uint32_t)MEM_HU(0, G(a)))

static constexpr uint32_t ACTORS = 0x800D8570u, ACTOR_SIZE = 0x118u;
static constexpr uint32_t A_BIKE = 0xE0u, A_RIDER = 0xE4u, A_ROUTE = 0xE8u;

static inline bool ram(uint32_t a) { return a >= 0x80000400u && a < 0x80800000u - 0x900u && !(a & 3u); }
static inline float F(uint8_t* rdram, uint32_t a) { union { uint32_t u; float f; } v = { W(a) }; return v.f; }

static bool live_mode(uint32_t m) {
    return m == 0x09 || m == 0x0A || m == 0x12 || m == 0x13 || m == 0x17 || m == 0x18 || m == 0x1C || m == 0x1D;
}
static bool racing(uint8_t* rdram) { return live_mode(W(0x800A1810u)) && live_mode(W(0x800A1814u)); }

/* The actor that owns a bike or rider record, or 0. */
static uint32_t actor_of(uint8_t* rdram, uint32_t part) {
    if (!ram(part)) return 0;
    uint32_t a = W(part + 4);
    if (a < ACTORS || a >= ACTORS + 14u * ACTOR_SIZE || (a - ACTORS) % ACTOR_SIZE || !H(a + 0x24)) return 0;
    return a;
}
static bool is_player(uint8_t* rdram, uint32_t actor) { return actor && H(actor + 0x26) == 0 && W(actor + 8) < 4; }

/* Bikes the player can choose: the 20 of the shop, the scooter and the two of the Insanity level. */
static constexpr uint32_t N_BIKES = 23;
static uint32_t bike_entry(uint32_t i) { return i < 20 ? 0x800A66F4u + i * 8 : 0x800A6834u + (i - 20) * 8; }
static constexpr uint32_t SHOP = 0x80000200u;   /* 184 bytes between the exception vectors and the boot flags */

static bool thrash_list(uint8_t* rdram) { return s_unlocked && W(0x800A6690u) < 7; }   /* 7: only police */

extern "C" {

/* Every frame: all the levels and their reversed copies can be chosen. */
void dc_cheat_frame(uint8_t* rdram, recomp_context* ctx) {
    if (s_unlocked) for (int i = 0; i < 15; i++) MEM_H(2 * i, G(0x800A5334u)) = 1;
#ifdef DC_CHEAT_LOG   /* test builds */
    static uint32_t n = 0, air = 0;
    static float last[14][3], run[14];
    static uint32_t hits = 0; static float hp0 = 0;
    static uint32_t sel[4];
    uint32_t now[4] = { W(0x800A6690u), W(0x800A66B0u), W(0x800A1810u), W(ACTORS + 0x18) };
    for (int k = 0; k < 4; k++) if (now[k] != sel[k]) {
        for (int j = 0; j < 4; j++) sel[j] = now[j];
        printf("[SEL] nivel %lu moto %lu modo %lx modelo %lu\n", (unsigned long)sel[0], (unsigned long)sel[1], (unsigned long)sel[2], (unsigned long)sel[3]);
        break;
    }
    if (!racing(rdram)) return;
    uint32_t bike = W(ACTORS + A_BIKE), rider = W(ACTORS + A_RIDER);
    if (!ram(bike) || !ram(rider)) return;
    for (int i = 0; i < 14; i++) {
        uint32_t a = ACTORS + i * ACTOR_SIZE, b = W(a + A_BIKE);
        if (!H(a + 0x24) || !ram(b)) continue;
        float d = 0;
        for (int k = 0; k < 3; k++) { float p = F(rdram, b + 0x404u + 4 * k), e = p - last[i][k]; last[i][k] = p; d += e * e; }
        if (n) run[i] += __builtin_sqrtf(d);
    }
    if (W(bike + 0x100u) == 8) air++;
    float hp = F(rdram, rider + 0x310u); if (hp < hp0) hits++; hp0 = hp;
    if (n++ % 150u == 0) {
        int w = 0; for (int i = 2; i <= 14; i++) w += H(bike + 0x838u + i * 2);
        printf("[LOG] q %lu vida %d/%d perdas %lu moto %d/%d armas %d ar %lu dist", (unsigned long)n, (int)hp,
               (int)F(rdram, rider + 0x30Cu), (unsigned long)hits, (int)F(rdram, bike + 0x4F8u), (int)F(rdram, bike + 0x4FCu), w, (unsigned long)air);
        for (int i = 0; i < 14; i++) if (H(ACTORS + i * ACTOR_SIZE + 0x24)) printf(" %d", (int)run[i]);
        printf("\n");
    }
#endif
}

/* Number of bikes in the lists (campaign: the shop), and the record of the chosen one. */
uint32_t dc_cheat_bikes(uint8_t* rdram, uint32_t stock, int campaign) {
    return (campaign ? s_unlocked != 0 : thrash_list(rdram)) ? N_BIKES : stock;
}
uint32_t dc_cheat_bike(uint8_t* rdram, uint32_t cursor, uint32_t stock) {
    uint32_t i = W(cursor);
    return thrash_list(rdram) && i < N_BIKES ? bike_entry(i) : stock;
}
uint32_t dc_cheat_shop(uint8_t* rdram, uint32_t stock, uint32_t i) {
    if (!s_unlocked || i >= N_BIKES) return stock;
    for (uint32_t k = 0; k < N_BIKES; k++) {
        MEM_W(8 * k, G(SHOP)) = W(bike_entry(k));
        MEM_W(8 * k + 4, G(SHOP)) = W(bike_entry(k) + 4);
    }
    return SHOP + i * 8;
}

/* Damage to the player's rider and to the player's bike. */
int dc_cheat_rider(uint8_t* rdram, uint32_t rider) {
    return (s_cheats & CH_HEALTH) && racing(rdram) && is_player(rdram, actor_of(rdram, rider)) && F(rdram, rider + 0x310u) > 0;
}
int dc_cheat_bike_damage(uint8_t* rdram, uint32_t bike) {
    return (s_cheats & CH_BIKE) && racing(rdram) && is_player(rdram, actor_of(rdram, bike)) && F(rdram, bike + 0x4F8u) > 0;
}

/* Hits given by the player: damage and push. */
int dc_cheat_hits(uint8_t* rdram, uint32_t rider) {
    return (s_cheats & CH_HITS) && racing(rdram) && is_player(rdram, actor_of(rdram, rider));
}

/* Equipment of a racer at the start: the player gets the maximum of each weapon. */
void func_80037920(uint8_t* rdram, recomp_context* ctx);
void dc_cheat_weapons(uint8_t* rdram, recomp_context* ctx) {
    uint32_t slot = (uint32_t)ctx->r21, actor = ACTORS + slot * ACTOR_SIZE;
    if (!(s_cheats & CH_WEAPONS) || slot >= W(0x800A6578u) || slot >= 4) return;
    if (W(actor + 0x20) == 7 || W(actor + 0x18) == 31) return;   /* police */
    uint32_t bike = W(actor + A_BIKE), rider = W(actor + A_RIDER);
    if (!ram(bike) || !ram(rider) || W(rider + 0x584u) != bike) return;
    uint32_t selected = W(rider + 0x5B0u);
    static recomp_context call;   /* a copy: the game's registers stay as they are, and its stack is valid */
    call = *ctx;
    call.f_odd = &call.f0.u32h;
    for (uint32_t w = 2; w <= 14; w++)
        for (uint32_t q = H(bike + 0x838u + w * 2); q < 4; q++) {
            call.r4 = G(rider); call.r5 = w;
            func_80037920(rdram, &call);
        }
    MEM_W(0x5B0, G(rider)) = selected;
}

/* Weight of a bike or rider: one sixth while in the air. */
float dc_cheat_gravity(uint8_t* rdram, uint32_t body, int is_rider, float g) {
    if (!(s_cheats & CH_MOON) || !racing(rdram) || !ram(body)) return g;
    if (is_rider) {
        if (!H(body + 0x57Cu))
            return F(rdram, body + 0x228u) < 0 && F(rdram, body + 0x22Cu) < 0 ? g / 6.0f : g;
        body = W(body + 0x584u);
        if (!ram(body)) return g;
    }
    return W(body + 0x100u) == 8 ? g / 6.0f : g;
}

/* A rival on its bike stays where it is; one that was knocked down recovers as usual. */
int dc_cheat_freeze(uint8_t* rdram, uint32_t actor) {
    if (!(s_cheats & CH_FREEZE) || !racing(rdram)) return 0;
    if (!H(actor + 0x24) || H(actor + 0x26) != 1 || W(actor + 8) != 0xFFFFFFFFu) return 0;
    uint32_t bike = W(actor + A_BIKE), rider = W(actor + A_RIDER), route = W(actor + A_ROUTE);
    if (!ram(bike) || !ram(rider) || !ram(route)) return 0;
    if (!H(bike + 0x7F8u) || !H(rider + 0x57Cu) || H(bike + 0x7F6u) || H(rider + 0x57Eu)) return 0;
    if (H(route + 0x4C) || H(route + 0x4E) || H(route + 0x50) || H(route + 0x52)) return 0;
    for (int k = 0; k < 3; k++) { MEM_W(0x178 + 4 * k, G(bike)) = 0; MEM_W(0x1A0 + 4 * k, G(bike)) = 0; }
    MEM_W(0x184, G(bike)) = 0;
    return 1;
}

} // extern "C"
