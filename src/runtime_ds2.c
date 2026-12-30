/* Dark Souls II: Scholar of the First Sin image hooks (placeholder for Phase 0+ patches). */
#include "runtime_ds2.h"

size_t runtime_ds2_hooks(uint8_t *image, uint64_t size, uint64_t entry, uint8_t *stubs, size_t room,
                         uint32_t (*frame_rate_cap)(void)) {
    (void)image;
    (void)size;
    (void)entry;
    (void)stubs;
    (void)room;
    (void)frame_rate_cap;
    return 0;
}
