/* Dark Souls II: Scholar of the First Sin image hooks. */
#include "runtime_ds2.h"
#ifdef _WIN32
#include "guest_hook.h"
#include "vonline_invaders.h"
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>
#include <zlib.h>

// Offline NPC generators normally resolve to roles 1, 2 and 8. Reserve
// the separate cooperative role 3 for the synthetic automatic summon.
static atomic_bool invaded;

static int is_sentinel(GuestRegs *regs) {
    const uint8_t *gen = *(const uint8_t **)(regs->rdi + 0x58);
    uint32_t registration;
    memcpy(&registration, gen + 8, sizeof(registration));
    return registration == 99999999 && gen[3] == 225 && gen[132] == 2;
}

static void GUEST_HOOK_ABI sentinel_role(GuestRegs *regs) {
    if (is_sentinel(regs)) {
        regs->rax = 3;
        regs->skip = 1;
    }
}

static void GUEST_HOOK_ABI sentinel_spawn(GuestRegs *regs) {
    if (is_sentinel(regs)) {
        if (!atomic_load(&invaded)) {
            regs->skip = 1;
            return;
        }
        puts("Sentinels: requesting defender");
    }
}

// Just before the five local phantom slots update, check for a live
// invader. Once it leaves, shorten only the defender's active timer.
// The game handles the return message, animation and slot cleanup.
static void GUEST_HOOK_ABI sentinel_tick(GuestRegs *regs) {
    uint8_t *slots = (uint8_t *)regs->r15;
    uint8_t *guard = NULL;
    int red = 0;
    for (unsigned i = 0; i < 5; ++i) {
        uint8_t *slot = slots + i * 0x4c;
        uint32_t state, next;
        memcpy(&state, slot + 0x14, sizeof(state));
        memcpy(&next, slot + 0x18, sizeof(next));
        if (slot[8] == 8 && (next == 1 || next == 2)) red = 1;
        if (slot[8] == 3 && state == 2 && next == 2) guard = slot;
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
#endif

size_t runtime_ds2_hooks(uint8_t *image, uint64_t size, uint64_t entry, uint8_t *stubs, size_t room,
                         int mode, int chance) {
#ifdef _WIN32
    if (mode) {
        const GuestImageId id = {40650812, 0x5dc2a0};
        GuestHook hooks[] = {
            {"sentinel_role", 0x4ac040, 11, {0}, sentinel_role},
            {"sentinel_spawn", 0x4ac0b0, 8, {0}, sentinel_spawn},
            {"sentinel_tick", 0x296420, 14, {0}, sentinel_tick},
        };
        const uint32_t crc[] = {0xccdf2c72, 0xf7ba9982, 0xe4c45216};
        const size_t count = sizeof(hooks) / sizeof(hooks[0]);
        size_t bad;
        for (size_t i = 0; i < count; ++i) {
            GuestHook *h = &hooks[i];
            if (size != id.size || crc32(0, image + h->offset, h->length) != crc[i]) {
                puts("Sentinels: unsupported image");
                return 0;
            }
            memcpy(h->original, image + h->offset, h->length);
        }
        GuestHookStatus status = guest_hooks_verify(image, size, entry, &id, hooks, count, &bad);
        if (status != GUEST_HOOK_OK || !invader_prepare_sentinel(mode, chance)) return 0;
        status = guest_hooks_install(image, size, entry, &id, hooks, count, stubs, room, &bad);
        if (status != GUEST_HOOK_OK) {
            fprintf(stderr, "Sentinels: %s\n", guest_hook_status_text(status));
            invader_configure(NULL, 0);
            return 0;
        }
        printf("Sentinels: %s, %d%%\n", mode == 2 ? "Way of Blue" : "Always", chance);
        return count * guest_hook_stub_size();
    }
#endif
    (void)image;
    (void)size;
    (void)entry;
    (void)stubs;
    (void)room;
    (void)mode;
    (void)chance;
    return 0;
}
