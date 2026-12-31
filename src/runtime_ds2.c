/* Dark Souls II: Scholar of the First Sin image hooks. */
#include "runtime_ds2.h"
#ifndef DCP_AOT_BACKEND
#include "guest_hook.h"
#include "vonline_invaders.h"
#include <stdio.h>
#include <string.h>
#include <zlib.h>

#include "sentinel_runtime.h"

static int gold_enabled;
static int sentinel_active;

static void GUEST_HOOK_ABI sentinel_role(GuestRegs *regs) {
    if (gold_enabled && is_gold_sign(regs->rdi)) {
        regs->rax = GOLD_SIGN_ROLE;
        regs->skip = 1;
    } else if (sentinel_active && is_sentinel(regs->rdi)) {
        regs->rax = SENTINEL_ROLE;
        regs->skip = 1;
    }
}

static void GUEST_HOOK_ABI sentinel_spawn(GuestRegs *regs) {
    if (sentinel_skip_spawn(regs->rdi)) regs->skip = 1;
}

static void GUEST_HOOK_ABI sentinel_tick(GuestRegs *regs) {
    sentinel_update((uint8_t *)regs->r15);
}
#endif

size_t runtime_ds2_hooks(uint8_t *image, uint64_t size, uint64_t entry, uint8_t *stubs, size_t room,
                         int mode, int chance, const char *app0, int signs, int gold) {
#ifndef DCP_AOT_BACKEND
    if (mode || signs) {
        const GuestImageId id = {40650812, 0x5dc2a0};
        GuestHook hooks[] = {
            {"sentinel_role", 0x4ac040, 11, {0}, sentinel_role},
            {"sentinel_spawn", 0x4ac0b0, 8, {0}, sentinel_spawn},
            {"sentinel_tick", 0x296420, 14, {0}, sentinel_tick},
        };
        const uint32_t crc[] = {0xccdf2c72, 0xf7ba9982, 0xe4c45216};
        size_t count = mode ? sizeof(hooks) / sizeof(hooks[0]) : 1;
        size_t bad;
        for (size_t i = 0; i < count; ++i) {
            GuestHook *h = &hooks[i];
            if (size != id.size || crc32(0, image + h->offset, h->length) != crc[i]) {
                puts("Co-op: unsupported image");
                return 0;
            }
            memcpy(h->original, image + h->offset, h->length);
        }
        GuestHookStatus status = guest_hooks_verify(image, size, entry, &id, hooks, count, &bad);
        if (status != GUEST_HOOK_OK) return 0;
        if (mode && !invader_prepare_sentinel(mode, chance)) mode = 0;
        sentinel_active = mode ? 1 : 0;
        gold_enabled = (signs && invader_prepare_signs(app0, signs, gold)) ? 1 : 0;
        if (!sentinel_active && !gold_enabled) return 0;
        if (!sentinel_active) count = 1;
        status = guest_hooks_install(image, size, entry, &id, hooks, count, stubs, room, &bad);
        if (status != GUEST_HOOK_OK) {
            fprintf(stderr, "Co-op: %s\n", guest_hook_status_text(status));
            sentinel_active = 0;
            gold_enabled = 0;
            invader_configure(NULL, 0);
            return 0;
        }
        if (sentinel_active) printf("Sentinels: %s, %d%%\n", mode == 2 ? "Way of Blue" : "Always", chance);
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
