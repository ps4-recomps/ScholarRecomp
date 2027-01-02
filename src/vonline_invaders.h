#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Snapshots belong to the open file. Stat queries never roll an encounter. */
typedef struct {
    uint8_t* bytes;
    size_t size;
} InvaderFile;

#if defined(DCP_AOT_BACKEND) && !defined(DCP_ANDROID_APK) && !defined(DCP_AOT_LAUNCHER)
static inline InvaderFile invader_open(const char* path) {
    (void)path;
    return (InvaderFile){0};
}
static inline size_t invader_size(const char* path) {
    (void)path;
    return 0;
}
#else
void invader_configure(const char* app0, int percent);
int invader_prepare_signs(const char* app0, int mode, int gold, int duels);
int invader_prepare_covenants(const char* app0);
int invader_prepare_sentinel(int mode, int percent);
InvaderFile invader_open(const char* path);
size_t invader_size(const char* path);
#endif

#ifdef __cplusplus
}
#endif
