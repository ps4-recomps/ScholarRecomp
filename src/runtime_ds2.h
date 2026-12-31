/* Dark Souls II: Scholar of the First Sin hooks on the game image (runtime_ds2.c). */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* Installs DS2-specific hooks into the relocated, still writable image; stubs go into `stubs` (`room` bytes, within
 * 2 GiB of the image, made executable by the caller). Returns the stub bytes used. */
size_t runtime_ds2_hooks(uint8_t *image, uint64_t size, uint64_t entry, uint8_t *stubs, size_t room,
                         int mode, int chance, const char *app0, int signs, int gold,
                         int duels, int covenants);
