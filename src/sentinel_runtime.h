#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>

// Offline NPC generators normally resolve to roles 1, 2 and 8.
// Keep native role 3 (Heir of the Sun) for gold summon signs so DS2 preserves the
// full Gold Phantom banner and native Sunlight Medal boss-clear reward (lot 10040).
// DS2's session validator (0x10bb280) gates role 5 on an online P2P red slot, so
// host automatic Blue Sentinel defenders on unused co-op role 4 (blue-tinted in regulation).
// Roles 6, 7, 10, 11, 12, and 13 all pass 0x10bb280 offline cleanly for Wave 3 covenants & duels.
enum {
    GOLD_SIGN_ROLE = 3,
    SENTINEL_ROLE = 4,
    ARBITER_ROLE = 6,
    RED_SIGN_ROLE = 7,
    BLOOD_INVADER_ROLE = 10,
    BELL_KEEPER_ROLE = 11,
    RAT_KING_ROLE = 12,
    DRAGON_SIGN_ROLE = 13,
};

static atomic_bool invaded;

static inline int is_gold_sign(uintptr_t object) {
    const uint8_t *gen = *(const uint8_t **)(object + 0x58);
    if (!gen || gen[132] != 1) return 0;
    uint32_t registration;
    memcpy(&registration, gen + 8, sizeof(registration));
    return registration >= 99999000 && registration < 99999064 && (registration & 1);
}

static inline int duel_sign_role(uintptr_t object) {
    const uint8_t *gen = *(const uint8_t **)(object + 0x58);
    if (!gen || gen[132] != 1) return 0;
    uint32_t registration;
    memcpy(&registration, gen + 8, sizeof(registration));
    if (registration >= 99999200 && registration < 99999264)
        return (registration & 1) ? DRAGON_SIGN_ROLE : RED_SIGN_ROLE;
    return 0;
}

static inline int covenant_invader_role(uintptr_t object) {
    const uint8_t *gen = *(const uint8_t **)(object + 0x58);
    if (!gen || gen[132] != 2) return 0;
    uint32_t registration;
    memcpy(&registration, gen + 8, sizeof(registration));
    if (registration == 99999996) return ARBITER_ROLE;
    if (registration == 99999997) return BLOOD_INVADER_ROLE;
    if (registration == 99999994) return BELL_KEEPER_ROLE;
    if (registration == 99999995) return RAT_KING_ROLE;
    return 0;
}

static int is_sentinel(uintptr_t object) {
    const uint8_t *gen = *(const uint8_t **)(object + 0x58);
    if (!gen) return 0;
    uint32_t registration;
    memcpy(&registration, gen + 8, sizeof(registration));
    return registration == 99999999 && gen[3] == 225 && gen[132] == 2;
}

static inline int vonline_resolve_role(uintptr_t object, int gold_en, int sentinel_en,
                                       int duel_en, int cov_en, uint64_t *out_role) {
    if (gold_en && is_gold_sign(object)) {
        *out_role = GOLD_SIGN_ROLE;
        return 1;
    }
    if (duel_en) {
        int role = duel_sign_role(object);
        if (role) {
            *out_role = (uint64_t)role;
            return 1;
        }
    }
    if (sentinel_en && is_sentinel(object)) {
        *out_role = SENTINEL_ROLE;
        return 1;
    }
    if (cov_en) {
        int role = covenant_invader_role(object);
        if (role) {
            *out_role = (uint64_t)role;
            return 1;
        }
    }
    return 0;
}

static int sentinel_skip_spawn(uintptr_t object) {
    if (!is_sentinel(object)) return 0;
    if (!atomic_load(&invaded)) return 1;
    puts("Sentinels: requesting defender");
    return 0;
}

// Just before the five local phantom slots update, check for a live red
// invader (standard Dark Spirit 8 or Brotherhood of Blood Aura 10).
// Voluntary duels (7/13), Blue Arbiters (6), Bell Keepers (11), and Rat King (12)
// do not summon Way of Blue defenders, matching original DS2 rules.
static void sentinel_update(uint8_t *slots) {
    uint8_t *guard = NULL;
    int red = 0;
    for (unsigned i = 0; i < 5; ++i) {
        uint8_t *slot = slots + i * 0x4c;
        uint32_t state, next;
        memcpy(&state, slot + 0x14, sizeof(state));
        memcpy(&next, slot + 0x18, sizeof(next));
        if ((slot[8] == 8 || slot[8] == BLOOD_INVADER_ROLE) && (next == 1 || next == 2)) red = 1;
        if (slot[8] == SENTINEL_ROLE && state == 2 && next == 2) guard = slot;
    }
    atomic_store(&invaded, red);
    if (guard && !red) {
        float remaining;
        memcpy(&remaining, guard + 0x1c, sizeof(remaining));
        if (remaining > 1.f) {
            puts("Sentinels: returning defender");
            remaining = 1.f;
            memcpy(guard + 0x1c, &remaining, sizeof(remaining));
        }
    }
}
