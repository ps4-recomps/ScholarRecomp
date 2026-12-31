#include "sentinel_runtime.h"

int check_sentinel_slots(void) {
    uint8_t slots[5 * 0x4c] = {0}, gen[160] = {0};
    struct { uint8_t pad[0x58]; const uint8_t *generator; } object = {{0}, gen};
    const uintptr_t request = (uintptr_t)&object;
    if (sentinel_skip_spawn(request)) return 0;

    gen[132] = 1;
    uint32_t sign = 99999001;
    memcpy(gen + 8, &sign, sizeof(sign));
    if (!is_gold_sign(request) || is_sentinel(request) || sentinel_skip_spawn(request)) return 0;
    sign = 99999000;
    memcpy(gen + 8, &sign, sizeof(sign));
    if (is_gold_sign(request)) return 0;
    sign = 81200000;
    memcpy(gen + 8, &sign, sizeof(sign));
    if (is_gold_sign(request)) return 0;

    // Wave 3 duel sign roles (Red Sign 7, Dragon Eye 13)
    uint64_t resolved = 0;
    sign = 99999200;
    memcpy(gen + 8, &sign, sizeof(sign));
    if (duel_sign_role(request) != RED_SIGN_ROLE) return 0;
    if (!vonline_resolve_role(request, 1, 1, 1, 1, &resolved) || resolved != RED_SIGN_ROLE) return 0;
    if (vonline_resolve_role(request, 1, 1, 0, 1, &resolved)) return 0;
    sign = 99999201;
    memcpy(gen + 8, &sign, sizeof(sign));
    if (duel_sign_role(request) != DRAGON_SIGN_ROLE) return 0;
    if (!vonline_resolve_role(request, 1, 1, 1, 1, &resolved) || resolved != DRAGON_SIGN_ROLE) return 0;

    // Wave 3 covenant invader roles (Arbiter 6, BoB Aura 10, Bell Keeper 11, Rat King 12)
    gen[132] = 2;
    const uint32_t cov_regs[4] = {99999996, 99999997, 99999994, 99999995};
    const int cov_roles[4] = {ARBITER_ROLE, BLOOD_INVADER_ROLE, BELL_KEEPER_ROLE, RAT_KING_ROLE};
    for (int i = 0; i < 4; ++i) {
        memcpy(gen + 8, &cov_regs[i], sizeof(cov_regs[i]));
        if (covenant_invader_role(request) != cov_roles[i]) return 0;
        if (!vonline_resolve_role(request, 1, 1, 1, 1, &resolved) || resolved != (uint64_t)cov_roles[i])
            return 0;
        if (vonline_resolve_role(request, 1, 1, 1, 0, &resolved)) return 0;
    }

    const uint32_t registration = 99999999;
    memcpy(gen + 8, &registration, sizeof(registration));
    gen[3] = 225;
    gen[132] = 2;
    if (!sentinel_skip_spawn(request)) return 0;

    uint8_t *white = slots, *blue = slots + 0x4c, *gold = slots + 2 * 0x4c, *red = slots + 4 * 0x4c;
    float timer = 120.f;
    white[8] = 1;
    white[0x14] = white[0x18] = 2;
    memcpy(white + 0x1c, &timer, sizeof(timer));
    memcpy(blue, white, 0x4c);
    blue[8] = SENTINEL_ROLE;
    memcpy(gold, white, 0x4c);
    gold[8] = GOLD_SIGN_ROLE;

    // Blue Arbiters, Red/Dragon duelists, Bell Keepers, and Rat King must NOT trigger Sentinels.
    const uint8_t non_sentinel_roles[5] = {ARBITER_ROLE, RED_SIGN_ROLE, BELL_KEEPER_ROLE,
                                           RAT_KING_ROLE, DRAGON_SIGN_ROLE};
    for (int i = 0; i < 5; ++i) {
        red[8] = non_sentinel_roles[i];
        red[0x18] = 2;
        sentinel_update(slots);
        if (!sentinel_skip_spawn(request)) return 0;
    }
    memcpy(blue + 0x1c, &timer, sizeof(timer));

    // Both standard Red (8) and Brotherhood of Blood Aura (10) DO trigger Blue Sentinels.
    red[8] = BLOOD_INVADER_ROLE;
    red[0x18] = 2;
    sentinel_update(slots);
    if (sentinel_skip_spawn(request) || memcmp(blue + 0x1c, &timer, sizeof(timer))) return 0;

    red[8] = 8;
    red[0x18] = 2;
    sentinel_update(slots);
    if (sentinel_skip_spawn(request) || memcmp(blue + 0x1c, &timer, sizeof(timer))) return 0;
    red[0x18] = 3;
    sentinel_update(slots);
    if (!sentinel_skip_spawn(request) || memcmp(white + 0x1c, &timer, sizeof(timer))) return 0;
    if (memcmp(gold + 0x1c, &timer, sizeof(timer))) return 0;
    memcpy(&timer, blue + 0x1c, sizeof(timer));
    return timer == 1.f;
}
