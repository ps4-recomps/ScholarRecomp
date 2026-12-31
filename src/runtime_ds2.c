/* Dark Souls II: Scholar of the First Sin image hooks. */
#include "runtime_ds2.h"
#ifdef _WIN32
#include "guest_hook.h"
#include "vonline_invaders.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

/* Kind 2 uses the automatic spawn queue. Override only Glencour's
 * synthetic generator when the game resolves its multiplayer role. */
static void GUEST_HOOK_ABI sentinel_role(GuestRegs *regs) {
    const uint8_t *gen = *(const uint8_t **)(regs->rdi + 0x58);
    uint32_t registration;
    memcpy(&registration, gen + 8, sizeof(registration));
    if (registration == 85000002 && gen[3] == 225 && gen[132] == 2) {
        regs->rax = 1; /* cooperative NPC */
        regs->skip = 1;
    }
}
#endif

size_t runtime_ds2_hooks(uint8_t *image, uint64_t size, uint64_t entry, uint8_t *stubs, size_t room,
                         uint32_t (*frame_rate_cap)(void)) {
#ifdef _WIN32
    const char *spike = getenv("DCP_BLUE_SPIKE");
    if (spike && !strcmp(spike, "1")) {
        const GuestImageId id = {40650812, 0x5dc2a0};
        GuestHook hook = {"sentinel_role", 0x4ac040, 11, {0}, sentinel_role};
        size_t bad;
        if (size != id.size || crc32(0, image + hook.offset, 23) != 0x8f5b220f) {
            puts("Sentinel: unsupported role lookup");
            return 0;
        }
        memcpy(hook.original, image + hook.offset, hook.length);
        GuestHookStatus status = guest_hooks_verify(image, size, entry, &id, &hook, 1, &bad);
        if (status != GUEST_HOOK_OK || !invader_prepare_sentinel()) return 0;
        status = guest_hooks_install(image, size, entry, &id, &hook, 1, stubs, room, &bad);
        if (status != GUEST_HOOK_OK) {
            fprintf(stderr, "Sentinel: %s\n", guest_hook_status_text(status));
            invader_configure(NULL, 0);
            return 0;
        }
        puts("Sentinel: Lost Bastille spike armed");
        return guest_hook_stub_size();
    }
#endif
    (void)image;
    (void)size;
    (void)entry;
    (void)stubs;
    (void)room;
    (void)frame_rate_cap;
    return 0;
}
