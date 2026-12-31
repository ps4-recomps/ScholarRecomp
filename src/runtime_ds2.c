/* Dark Souls II: Scholar of the First Sin image hooks. */
#include "runtime_ds2.h"
#ifdef _WIN32
#include "guest_hook.h"
#include "vonline_invaders.h"
#include <stdio.h>
#include <string.h>
#include <zlib.h>

#include "sentinel_runtime.h"

static int gold_role;

static void GUEST_HOOK_ABI sentinel_role(GuestRegs *regs) {
    if (gold_role && is_gold_sign(regs->rdi)) {
        regs->rax = gold_role;
        regs->skip = 1;
    } else if (is_sentinel(regs->rdi)) {
        regs->rax = 3;
        regs->skip = 1;
    }
}

static void GUEST_HOOK_ABI sentinel_spawn(GuestRegs *regs) {
    const uint8_t *gen = *(const uint8_t **)(regs->rdi + 0x58);
    if (gen) {
        uint32_t reg;
        memcpy(&reg, gen + 8, sizeof(reg));
        if (gen[132] == 1 || gen[132] == 3)
            printf("Signs: request %u kind %u\n", reg, gen[132]);
    }
    if (sentinel_skip_spawn(regs->rdi)) regs->skip = 1;
}

static void GUEST_HOOK_ABI sentinel_tick(GuestRegs *regs) {
    sentinel_update((uint8_t *)regs->r15);
}
#endif

size_t runtime_ds2_hooks(uint8_t *image, uint64_t size, uint64_t entry, uint8_t *stubs, size_t room,
                         int mode, int chance, const char *app0, int signs, int gold) {
#ifdef _WIN32
    if (mode || signs) {
        const GuestImageId id = {40650812, 0x5dc2a0};
        GuestHook hooks[] = {
            {"sentinel_role", 0x4ac040, 11, {0}, sentinel_role},
            {"sentinel_spawn", 0x4ac0b0, 8, {0}, sentinel_spawn},
            {"sentinel_tick", 0x296420, 14, {0}, sentinel_tick},
        };
        const uint32_t crc[] = {0xccdf2c72, 0xf7ba9982, 0xe4c45216};
        size_t count = mode ? sizeof(hooks) / sizeof(hooks[0]) : 2;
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
        if (status != GUEST_HOOK_OK) return 0;
        if (mode && !invader_prepare_sentinel(mode, chance)) mode = 0;
        if (signs && invader_prepare_signs(app0, signs, gold)) gold_role = mode ? 4 : 3;
        if (!mode && !gold_role) return 0;
        if (!mode) count = 2;
        status = guest_hooks_install(image, size, entry, &id, hooks, count, stubs, room, &bad);
        if (status != GUEST_HOOK_OK) {
            fprintf(stderr, "Sentinels: %s\n", guest_hook_status_text(status));
            invader_configure(NULL, 0);
            return 0;
        }
        if (mode) printf("Sentinels: %s, %d%%\n", mode == 2 ? "Way of Blue" : "Always", chance);
        return count * guest_hook_stub_size();
    }
#endif
    (void)image;
    (void)size;
    (void)entry;
    (void)stubs;
    (void)room;
    (void)app0;
    (void)signs;
    (void)gold;
    (void)mode;
    (void)chance;
    return 0;
}
