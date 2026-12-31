#include "sentinel_runtime.h"

int check_sentinel_slots(void) {
    uint8_t slots[5 * 0x4c] = {0}, gen[160] = {0};
    struct { uint8_t pad[0x58]; const uint8_t *generator; } object = {{0}, gen};
    const uintptr_t request = (uintptr_t)&object;
    if (sentinel_skip_spawn(request)) return 0;
#ifdef _WIN32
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
#endif
    const uint32_t registration = 99999999;
    memcpy(gen + 8, &registration, sizeof(registration));
    gen[3] = 225;
    gen[132] = 2;
    if (!sentinel_skip_spawn(request)) return 0;

    uint8_t *white = slots, *blue = slots + 0x4c, *red = slots + 4 * 0x4c;
    float timer = 120.f;
    white[8] = 1;
    white[0x14] = white[0x18] = 2;
    memcpy(white + 0x1c, &timer, sizeof(timer));
    memcpy(blue, white, 0x4c);
    blue[8] = 3;
    uint8_t *gold = slots + 2 * 0x4c;
    memcpy(gold, white, 0x4c);
    gold[8] = 4;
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
