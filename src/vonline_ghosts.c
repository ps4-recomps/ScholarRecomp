/* Virtual Online ghost & bloodstain storage + procedural Fashion Souls synthesizer.
 *
 * Mixes locally recorded player ghosts (0x03B1) and bloodstains (0x0391) with procedurally
 * synthesized Fashion Souls White Phantoms and Bloodstains + Red Death Replays across all
 * 27 playable DS2 areas using the verified walkable coordinate anchors from vonline_messages. */
#include "vonline_ghosts.h"
#include "vonline_crypto.h"
#include "vonline_messages.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_GHOSTS        128
#define MAX_STAINS        128
#define MAX_BLOB_LEN      8192
#define SYNTH_GHOST_BASE  300000u
#define SYNTH_STAIN_BASE  400000u
#define SYNTH_KF_COUNT    54
#define WHITE_GHOST_LEN   (28 + 484 + SYNTH_KF_COUNT * 4 + SYNTH_KF_COUNT * 14) /* 1484 B */
#define DEATH_GHOST_LEN   (16 + 484 + SYNTH_KF_COUNT * 4 + SYNTH_KF_COUNT * 14) /* 1472 B */
#define STAIN_META_LEN    20

#include "vonline_fashion.h"

/* ---- Endian write helpers ---- */
static inline void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}
static inline void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}
static inline void wrf32(uint8_t *p, float f) {
    uint32_t u = 0;
    memcpy(&u, &f, 4);
    wr32(p, u);
}

static uint64_t splitmix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

/* Builds the 484-byte DS2 character appearance block shared by White Ghosts and Death Ghosts. */
static void build_char_block(uint8_t out[484], const FashionLoadout *f) {
    memset(out, 0, 484);
    /* Weapon slots: RH1, LH1, RH2..LH3 (3400000 = bare fist) */
    wr32(out +  0, f->rh1);
    wr32(out +  4, f->lh1);
    wr32(out +  8, 3400000u);
    wr32(out + 12, 3400000u);
    wr32(out + 16, 3400000u);
    wr32(out + 20, 3400000u);
    /* Armor slots: Head, Chest, Hands, Legs */
    wr32(out + 24, f->head);
    wr32(out + 28, f->chest);
    wr32(out + 32, f->hands);
    wr32(out + 36, f->legs);
    /* Empty arrows/bolts, rings, spells/quickslots */
    memset(out + 48, 0xFF, 16);
    memset(out + 64, 0xFF, 112);
    /* Animation/movement cap table */
    static const uint32_t kCaps[8] = { 10u, 20u, 30u, 60u, 240u, 280u, 80u, 90u };
    for (int i = 0; i < 8; ++i) wr32(out + 176 + i * 4, kCaps[i]);
    /* Covenant / equipment flags */
    out[208] = 10; out[209] = 5;
    out[215] = 5;  out[216] = 5; out[217] = 5;
    wr32(out + 224, 1u);
    wr32(out + 236, 0xFFFFFFFFu);
    wr32(out + 240, 0xFFFFFFFFu);
    /* Neutral character body/stat proportions */
    static const float kProps[14] = {
        60.0f, 50.0f, 10.0f, 10.0f, 10.0f, 10.0f, 30.0f,
        150.0f, 140.0f, 55.0f, 25.0f, 20.0f, 30.0f, 70.0f
    };
    for (int i = 0; i < 14; ++i) wrf32(out + 248 + i * 4, kProps[i]);
    /* Neutral skin/hair/eye colors & facegen base */
    static const uint8_t kColors[16] = {
        0x4c, 0x65, 0x80, 0x80, 0x6a, 0x55, 0x80, 0x6a,
        0x55, 0x80, 0x6a, 0x55, 0x80, 0x4b, 0x64, 0x80
    };
    memcpy(out + 304, kColors, 16);
    out[464] = 30;
}

/* Synthesizes a 1,484-byte White Phantom ghost anchored near `a`. */
static void synth_white_ghost(uint8_t out[WHITE_GHOST_LEN], const VOnlineAnchor *a, uint64_t seed) {
    const FashionLoadout *f = &kFashionLoadouts[splitmix64(seed) % FASHION_COUNT];
    uint32_t style = (uint32_t)(splitmix64(seed + 1u) % 4u);

    /* Slight lateral offset (±0.5m..±1.1m) so ghosts don't stack on top of soapstone signs */
    double ang = (double)(splitmix64(seed + 2u) & 0xFFFFu) * (6.28318530718 / 65536.0);
    double rad = 0.55 + (double)((splitmix64(seed + 3u) & 0xFFu)) * (0.55 / 255.0);
    int16_t bx = (int16_t)(a->x_q + (int)lround(cos(ang) * rad * 32.0));
    int16_t by = a->y_q;
    int16_t bz = (int16_t)(a->z_q + (int)lround(sin(ang) * rad * 32.0));
    uint16_t base_yaw = (uint16_t)(a->yaw + (uint16_t)((splitmix64(seed + 4u) & 0x3FFFu) - 0x2000u));

    /* 28-byte White Ghost header */
    memset(out, 0, 28);
    wr16(out +  0, 0x000Au);
    wr16(out +  2, 0x0039u);
    wr16(out +  4, (uint16_t)bx);
    wr16(out +  6, (uint16_t)by);
    wr16(out +  8, (uint16_t)bz);
    wr32(out + 12, 1u);
    wr16(out + 16, 0x0039u);
    wr16(out + 18, (uint16_t)SYNTH_KF_COUNT);
    wr32(out + 20, 1u);

    build_char_block(out + 28, f);

    /* Keyframe index table (54 * 4 = 216 B at offset 512) */
    uint8_t *idx_tbl = out + 512;
    uint8_t *kf_buf  = out + 512 + SYNTH_KF_COUNT * 4;
    double dir_rad = (double)base_yaw * (6.28318530718 / 65536.0);
    double fx = sin(dir_rad);
    double fz = cos(dir_rad);

    for (int i = 0; i < SYNTH_KF_COUNT; ++i) {
        wr16(idx_tbl + i * 4 + 0, (i == 0) ? 0x1000u : 0x168Au);
        wr16(idx_tbl + i * 4 + 2, (uint16_t)(i * 14));

        double t = (double)i / (double)(SYNTH_KF_COUNT - 1);
        double dist_m = 0.0;
        uint16_t yaw = base_yaw;
        uint32_t anim = 0x00000005u; /* idle */

        if (style == 0) {
            /* Steady stroll forward (~1.8m) */
            dist_m = t * 1.8;
            anim = (i > 2 && i < SYNTH_KF_COUNT - 3) ? 0x00000085u : 0x00000005u;
        } else if (style == 1) {
            /* Patrol out and back (~1.2m) */
            if (t < 0.45) {
                dist_m = (t / 0.45) * 1.2;
                anim = 0x00000085u;
            } else if (t < 0.58) {
                dist_m = 1.2;
                yaw = (uint16_t)(base_yaw + (uint16_t)((t - 0.45) / 0.13 * 32768.0));
                anim = 0x00000005u;
            } else {
                dist_m = (1.0 - (t - 0.58) / 0.42) * 1.2;
                yaw = (uint16_t)(base_yaw + 32768u);
                anim = 0x00000085u;
            }
        } else if (style == 2) {
            /* Cautious look-around then jog */
            if (t < 0.35) {
                yaw = (uint16_t)(base_yaw + (int16_t)(sin(t * 18.0) * 6000.0));
                anim = 0x00000005u;
            } else {
                dist_m = ((t - 0.35) / 0.65) * 2.0;
                anim = 0x00000085u;
            }
        } else {
            /* Calm standing watcher with subtle turn */
            dist_m = (t > 0.7) ? ((t - 0.7) / 0.3) * 0.6 : 0.0;
            yaw = (uint16_t)(base_yaw + (int16_t)(sin(t * 6.283) * 4000.0));
            anim = (t > 0.7) ? 0x00000085u : 0x00000005u;
        }

        int16_t kx = (int16_t)(bx + (int)lround(fx * dist_m * 32.0));
        int16_t kz = (int16_t)(bz + (int)lround(fz * dist_m * 32.0));
        uint8_t *kf = kf_buf + i * 14;
        wr16(kf +  0, 0x0300u);
        wr16(kf +  2, (uint16_t)kx);
        wr16(kf +  4, (uint16_t)by);
        wr16(kf +  6, (uint16_t)kz);
        wr16(kf +  8, yaw);
        wr32(kf + 10, anim);
    }
}

/* Computes deterministic offset position for a synthetic bloodstain at anchor `a`. */
static void stain_pos_for_anchor(const VOnlineAnchor *a, uint64_t seed,
                                 int16_t *ox, int16_t *oy, int16_t *oz, uint16_t *oyaw) {
    double ang = (double)(splitmix64(seed + 11u) & 0xFFFFu) * (6.28318530718 / 65536.0);
    double rad = 0.70 + (double)((splitmix64(seed + 12u) & 0xFFu)) * (0.75 / 255.0);
    *ox = (int16_t)(a->x_q + (int)lround(cos(ang) * rad * 32.0));
    *oy = a->y_q;
    *oz = (int16_t)(a->z_q + (int)lround(sin(ang) * rad * 32.0));
    *oyaw = (uint16_t)(a->yaw + (uint16_t)(splitmix64(seed + 13u) & 0xFFFFu));
}

/* Synthesizes a 20-byte bloodstain pool descriptor for anchor `a`. */
static void synth_stain_meta(uint8_t out[STAIN_META_LEN], uint32_t stain_id,
                             const VOnlineAnchor *a, uint64_t seed) {
    int16_t bx, by, bz;
    uint16_t yaw;
    stain_pos_for_anchor(a, seed, &bx, &by, &bz, &yaw);
    memset(out, 0, STAIN_META_LEN);
    wr16(out +  0, 0x000Cu);
    wr16(out +  2, 0x0039u);
    wr32(out +  4, stain_id); /* synthetic non-1 player_id */
    wr16(out +  8, (uint16_t)bx);
    wr16(out + 10, (uint16_t)by);
    wr16(out + 12, (uint16_t)bz);
    wr16(out + 14, yaw);
    wr16(out + 16, 0x9FAAu);
    wr16(out + 18, 0x0007u);
}

/* Synthesizes a 1,472-byte Red Death Phantom replay (0x0393) matching `stain_id`. */
static void synth_death_ghost(uint8_t out[DEATH_GHOST_LEN], const VOnlineAnchor *a, uint64_t seed) {
    const FashionLoadout *f = &kFashionLoadouts[splitmix64(seed + 20u) % FASHION_COUNT];
    uint32_t style = (uint32_t)(splitmix64(seed + 21u) % 3u);
    int16_t bx, by, bz;
    uint16_t base_yaw;
    stain_pos_for_anchor(a, seed, &bx, &by, &bz, &base_yaw);

    /* 16-byte Death Ghost header */
    memset(out, 0, 16);
    wr16(out +  0, 0x000Bu);
    wr16(out +  2, 0x0039u);
    wr16(out +  4, 0x0039u);
    wr16(out +  6, (uint16_t)SYNTH_KF_COUNT);
    wr32(out +  8, 1u);
    wr32(out + 12, 1u);

    build_char_block(out + 16, f);

    uint8_t *idx_tbl = out + 500;
    uint8_t *kf_buf  = out + 500 + SYNTH_KF_COUNT * 4;
    double dir_rad = (double)base_yaw * (6.28318530718 / 65536.0);
    double fx = sin(dir_rad);
    double fz = cos(dir_rad);

    for (int i = 0; i < SYNTH_KF_COUNT; ++i) {
        wr16(idx_tbl + i * 4 + 0, (i == 0) ? 0x1000u : 0x1692u);
        wr16(idx_tbl + i * 4 + 2, (uint16_t)(i * 14));

        double t = (double)i / (double)(SYNTH_KF_COUNT - 1);
        double dx = 0.0, dy = 0.0, dz = 0.0;
        uint16_t yaw = base_yaw;
        uint32_t anim = 0x00000085u;

        if (style == 0) {
            /* Combat strafe & frantic backstep before collapsing */
            if (t < 0.35) {
                dx = fx * (t / 0.35) * 0.9;
                dz = fz * (t / 0.35) * 0.9;
                anim = 0x00000085u;
            } else if (t < 0.72) {
                double u = (t - 0.35) / 0.37;
                dx = fx * (0.9 - u * 1.4) + (-fz) * sin(u * 6.283) * 0.35;
                dz = fz * (0.9 - u * 1.4) + ( fx) * sin(u * 6.283) * 0.35;
                yaw = (uint16_t)(base_yaw + (int16_t)(u * 12000.0));
                anim = 0x00000085u;
            } else {
                dx = -fx * 0.5;
                dz = -fz * 0.5;
                dy = -0.35 * ((t - 0.72) / 0.28);
                anim = 0x00000000u; /* collapse */
            }
        } else if (style == 1) {
            /* Panic turn-and-run then drop */
            if (t < 0.25) {
                dx = fx * (t / 0.25) * 0.7;
                dz = fz * (t / 0.25) * 0.7;
            } else if (t < 0.68) {
                double u = (t - 0.25) / 0.43;
                dx = fx * (0.7 - u * 1.9);
                dz = fz * (0.7 - u * 1.9);
                yaw = (uint16_t)(base_yaw + 32768u);
            } else {
                dx = -fx * 1.2;
                dz = -fz * 1.2;
                dy = -0.4 * ((t - 0.68) / 0.32);
                yaw = (uint16_t)(base_yaw + 32768u);
                anim = 0x00000000u;
            }
        } else {
            /* Sudden ambush stagger & fall */
            if (t < 0.45) {
                dx = fx * (t / 0.45) * 1.1;
                dz = fz * (t / 0.45) * 1.1;
            } else if (t < 0.62) {
                double u = (t - 0.45) / 0.17;
                dx = fx * (1.1 - u * 0.5);
                dz = fz * (1.1 - u * 0.5);
                yaw = (uint16_t)(base_yaw + (int16_t)(u * 24000.0));
                anim = 0x00000080u;
            } else {
                dx = fx * 0.6;
                dz = fz * 0.6;
                dy = -0.45 * ((t - 0.62) / 0.38);
                anim = 0x00000000u;
            }
        }

        int16_t kx = (int16_t)(bx + (int)lround(dx * 32.0));
        int16_t ky = (int16_t)(by + (int)lround(dy * 32.0));
        int16_t kz = (int16_t)(bz + (int)lround(dz * 32.0));
        uint8_t *kf = kf_buf + i * 14;
        wr16(kf +  0, 0x0300u);
        wr16(kf +  2, (uint16_t)kx);
        wr16(kf +  4, (uint16_t)ky);
        wr16(kf +  6, (uint16_t)kz);
        wr16(kf +  8, yaw);
        wr32(kf + 10, anim);
    }
}

/* ---- Recorded player ghosts & bloodstains (persisted in user_dir) ---- */
typedef struct {
    uint32_t ghost_id;
    uint32_t area_id;
    uint32_t cell_id;
    uint32_t data_len;
    uint8_t *data;
} GhostRec;

typedef struct {
    uint32_t stain_id;
    uint32_t area_id;
    uint32_t cell_id;
    uint32_t data_len;
    uint32_t ghost_len;
    uint8_t *data;
    uint8_t *ghost_data;
} StainRec;

static GhostRec g_ghosts[MAX_GHOSTS];
static size_t   g_ghost_count = 0;
static uint32_t g_next_ghost_id = 100001u;
static char     g_ghosts_path[4200];

static StainRec g_stains[MAX_STAINS];
static size_t   g_stain_count = 0;
static uint32_t g_next_stain_id = 200001u;
static char     g_stains_path[4200];

static uint64_t g_session_salt = 0x9E3779B97F4A7C15ULL;
static uint64_t g_rng_state    = 0x9E3779B97F4A7C15ULL;

/* Scratch buffers owned by the single server reactor thread for synthesized responses. */
static uint8_t g_synth_ghost_bufs[8][WHITE_GHOST_LEN];
static uint8_t g_synth_stain_bufs[32][STAIN_META_LEN];
static uint8_t g_synth_death_buf[DEATH_GHOST_LEN];
static uint8_t g_synth_death_meta[STAIN_META_LEN];

static uint64_t next_rand(void) {
    g_rng_state = splitmix64(g_rng_state);
    return g_rng_state;
}

static int cell_matches(uint32_t cell_id, const uint32_t *cells, size_t n_cells) {
    if (!cells || n_cells == 0) return 1;
    for (size_t i = 0; i < n_cells; ++i) {
        if (cells[i] == cell_id) return 1;
    }
    return 0;
}

static void save_ghosts(void) {
    if (!g_ghosts_path[0]) return;
    FILE *f = fopen(g_ghosts_path, "wb");
    if (!f) return;
    uint32_t hdr[3] = { 0x48474F56u /* "VOGH" */, 1u, (uint32_t)g_ghost_count };
    fwrite(hdr, sizeof(hdr), 1, f);
    for (size_t i = 0; i < g_ghost_count; ++i) {
        uint32_t rec[4] = { g_ghosts[i].ghost_id, g_ghosts[i].area_id,
                            g_ghosts[i].cell_id, g_ghosts[i].data_len };
        fwrite(rec, sizeof(rec), 1, f);
        if (g_ghosts[i].data_len > 0) fwrite(g_ghosts[i].data, 1, g_ghosts[i].data_len, f);
    }
    fclose(f);
}

static void load_ghosts(void) {
    if (!g_ghosts_path[0]) return;
    FILE *f = fopen(g_ghosts_path, "rb");
    if (!f) return;
    uint32_t hdr[3] = {0, 0, 0};
    if (fread(hdr, sizeof(hdr), 1, f) != 1 || hdr[0] != 0x48474F56u || hdr[1] != 1u) {
        fclose(f);
        return;
    }
    uint32_t count = hdr[2];
    if (count > MAX_GHOSTS) count = MAX_GHOSTS;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t rec[4];
        if (fread(rec, sizeof(rec), 1, f) != 1) break;
        if (rec[3] == 0 || rec[3] > MAX_BLOB_LEN) break;
        uint8_t *buf = (uint8_t *)malloc(rec[3]);
        if (!buf) break;
        if (fread(buf, 1, rec[3], f) != rec[3]) { free(buf); break; }
        g_ghosts[g_ghost_count].ghost_id = rec[0];
        g_ghosts[g_ghost_count].area_id  = rec[1];
        g_ghosts[g_ghost_count].cell_id  = rec[2];
        g_ghosts[g_ghost_count].data_len = rec[3];
        g_ghosts[g_ghost_count].data     = buf;
        if (rec[0] >= g_next_ghost_id && rec[0] < SYNTH_GHOST_BASE) g_next_ghost_id = rec[0] + 1u;
        ++g_ghost_count;
    }
    fclose(f);
}

static void save_stains(void) {
    if (!g_stains_path[0]) return;
    FILE *f = fopen(g_stains_path, "wb");
    if (!f) return;
    uint32_t hdr[3] = { 0x53424F56u /* "VOBS" */, 1u, (uint32_t)g_stain_count };
    fwrite(hdr, sizeof(hdr), 1, f);
    for (size_t i = 0; i < g_stain_count; ++i) {
        uint32_t rec[5] = { g_stains[i].stain_id, g_stains[i].area_id, g_stains[i].cell_id,
                            g_stains[i].data_len, g_stains[i].ghost_len };
        fwrite(rec, sizeof(rec), 1, f);
        if (g_stains[i].data_len > 0) fwrite(g_stains[i].data, 1, g_stains[i].data_len, f);
        if (g_stains[i].ghost_len > 0) fwrite(g_stains[i].ghost_data, 1, g_stains[i].ghost_len, f);
    }
    fclose(f);
}

static void load_stains(void) {
    if (!g_stains_path[0]) return;
    FILE *f = fopen(g_stains_path, "rb");
    if (!f) return;
    uint32_t hdr[3] = {0, 0, 0};
    if (fread(hdr, sizeof(hdr), 1, f) != 1 || hdr[0] != 0x53424F56u || hdr[1] != 1u) {
        fclose(f);
        return;
    }
    uint32_t count = hdr[2];
    if (count > MAX_STAINS) count = MAX_STAINS;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t rec[5];
        if (fread(rec, sizeof(rec), 1, f) != 1) break;
        if (rec[3] > MAX_BLOB_LEN || rec[4] > MAX_BLOB_LEN) break;
        uint8_t *dbuf = rec[3] ? (uint8_t *)malloc(rec[3]) : NULL;
        uint8_t *gbuf = rec[4] ? (uint8_t *)malloc(rec[4]) : NULL;
        if ((rec[3] && !dbuf) || (rec[4] && !gbuf)) { free(dbuf); free(gbuf); break; }
        if ((rec[3] && fread(dbuf, 1, rec[3], f) != rec[3]) ||
            (rec[4] && fread(gbuf, 1, rec[4], f) != rec[4])) {
            free(dbuf); free(gbuf); break;
        }
        g_stains[g_stain_count].stain_id   = rec[0];
        g_stains[g_stain_count].area_id    = rec[1];
        g_stains[g_stain_count].cell_id    = rec[2];
        g_stains[g_stain_count].data_len   = rec[3];
        g_stains[g_stain_count].ghost_len  = rec[4];
        g_stains[g_stain_count].data       = dbuf;
        g_stains[g_stain_count].ghost_data = gbuf;
        if (rec[0] >= g_next_stain_id && rec[0] < SYNTH_STAIN_BASE) g_next_stain_id = rec[0] + 1u;
        ++g_stain_count;
    }
    fclose(f);
}

void vonline_ghosts_init(const char *user_dir) {
    uint8_t seed[8];
    vonline_rand_bytes(seed, sizeof(seed));
    memcpy(&g_session_salt, seed, sizeof(g_session_salt));
    if (g_session_salt == 0) g_session_salt = 0x123456789ABCDEFULL;
    g_rng_state = g_session_salt;

    g_ghosts_path[0] = '\0';
    g_stains_path[0] = '\0';
    if (user_dir && *user_dir) {
        snprintf(g_ghosts_path, sizeof(g_ghosts_path), "%s/vonline_ghosts.bin", user_dir);
        snprintf(g_stains_path, sizeof(g_stains_path), "%s/vonline_stains.bin", user_dir);
        load_ghosts();
        load_stains();
    }
    printf("VOnline: loaded %zu recorded ghost(s), %zu bloodstain(s) + %zu Fashion Souls presets\n",
           g_ghost_count, g_stain_count, FASHION_COUNT);
}

uint32_t vonline_ghosts_add(uint32_t area_id, uint32_t cell_id, const uint8_t *data, size_t data_len) {
    if (!data || data_len == 0 || data_len > MAX_BLOB_LEN) return 0;
    uint8_t *copy = (uint8_t *)malloc(data_len);
    if (!copy) return 0;
    memcpy(copy, data, data_len);

    size_t idx = g_ghost_count;
    if (g_ghost_count >= MAX_GHOSTS) {
        free(g_ghosts[0].data);
        memmove(&g_ghosts[0], &g_ghosts[1], (MAX_GHOSTS - 1) * sizeof(GhostRec));
        idx = MAX_GHOSTS - 1;
    } else {
        ++g_ghost_count;
    }
    uint32_t id = g_next_ghost_id++;
    g_ghosts[idx].ghost_id = id;
    g_ghosts[idx].area_id  = area_id;
    g_ghosts[idx].cell_id  = cell_id;
    g_ghosts[idx].data_len = (uint32_t)data_len;
    g_ghosts[idx].data     = copy;
    save_ghosts();
    return id;
}

size_t vonline_ghosts_query(uint32_t area_id, const uint32_t *cells, size_t n_cells,
                            VOnlineGhostView *out, size_t max_out) {
    if (!out || max_out == 0) return 0;
    if (max_out > 8) max_out = 8;
    size_t written = 0;

    /* Collect locally recorded player ghosts matching this area/cells first so we
     * only reserve a slot when matching recorded ghosts actually exist here. */
    size_t rec_idxs[MAX_GHOSTS];
    size_t rec_n = 0;
    for (size_t i = 0; i < g_ghost_count; ++i) {
        if (g_ghosts[i].area_id == area_id && cell_matches(g_ghosts[i].cell_id, cells, n_cells)) {
            rec_idxs[rec_n++] = i;
        }
    }

    /* 1. Fill requested slots with procedural Fashion Souls ghosts (leaving 1 slot if matching recorded ghosts exist). */
    VOnlineAnchor anchors[64];
    size_t n_anc = vonline_messages_get_anchors(area_id, cells, n_cells, anchors, 64);
    if (n_anc > 0) {
        /* Shuffle anchors with per-query RNG so each poll brings fresh ghosts. */
        for (size_t i = n_anc - 1; i > 0; --i) {
            size_t j = (size_t)(next_rand() % (i + 1));
            VOnlineAnchor tmp = anchors[i]; anchors[i] = anchors[j]; anchors[j] = tmp;
        }
        size_t synth_target = (rec_n > 0 && max_out > 1) ? (max_out - 1) : max_out;
        if (synth_target > n_anc) synth_target = n_anc;
        for (size_t i = 0; i < synth_target && written < max_out; ++i) {
            uint64_t seed = splitmix64(g_session_salt ^ ((uint64_t)anchors[i].index << 16) ^ next_rand());
            synth_white_ghost(g_synth_ghost_bufs[written], &anchors[i], seed);
            out[written].ghost_id = SYNTH_GHOST_BASE + (uint32_t)(seed & 0xFFFFu);
            out[written].area_id  = anchors[i].area_id;
            out[written].cell_id  = anchors[i].cell_id;
            out[written].data_len = WHITE_GHOST_LEN;
            out[written].data     = g_synth_ghost_bufs[written];
            ++written;
        }
    }

    /* 2. Fill remaining slots with locally recorded player ghosts matching this area/cells. */
    if (written < max_out && rec_n > 0) {
        for (size_t i = rec_n; i > 1; --i) {
            size_t j = (size_t)(next_rand() % i);
            size_t tmp = rec_idxs[i - 1]; rec_idxs[i - 1] = rec_idxs[j]; rec_idxs[j] = tmp;
        }
        for (size_t i = 0; i < rec_n && written < max_out; ++i) {
            const GhostRec *g = &g_ghosts[rec_idxs[i]];
            out[written].ghost_id = g->ghost_id;
            out[written].area_id  = g->area_id;
            out[written].cell_id  = g->cell_id;
            out[written].data_len = g->data_len;
            out[written].data     = g->data;
            ++written;
        }
    }
    return written;
}

uint32_t vonline_stains_add(uint32_t area_id, uint32_t cell_id,
                            const uint8_t *data, size_t data_len,
                            const uint8_t *ghost_data, size_t ghost_len) {
    if ((!data && data_len) || (!ghost_data && ghost_len)) return 0;
    if (data_len > MAX_BLOB_LEN || ghost_len > MAX_BLOB_LEN) return 0;
    uint8_t *dcopy = data_len ? (uint8_t *)malloc(data_len) : NULL;
    uint8_t *gcopy = ghost_len ? (uint8_t *)malloc(ghost_len) : NULL;
    if ((data_len && !dcopy) || (ghost_len && !gcopy)) {
        free(dcopy); free(gcopy);
        return 0;
    }
    if (data_len) memcpy(dcopy, data, data_len);
    if (ghost_len) memcpy(gcopy, ghost_data, ghost_len);

    size_t idx = g_stain_count;
    if (g_stain_count >= MAX_STAINS) {
        free(g_stains[0].data);
        free(g_stains[0].ghost_data);
        memmove(&g_stains[0], &g_stains[1], (MAX_STAINS - 1) * sizeof(StainRec));
        idx = MAX_STAINS - 1;
    } else {
        ++g_stain_count;
    }
    uint32_t id = g_next_stain_id++;
    /* Rewrite embedded player_id (offset 4..7) from 1 -> synthetic ID so DS2 doesn't
     * filter out locally recorded bloodstains as the local player's own. */
    if (dcopy && data_len >= 8) wr32(dcopy + 4, id);
    g_stains[idx].stain_id   = id;
    g_stains[idx].area_id    = area_id;
    g_stains[idx].cell_id    = cell_id;
    g_stains[idx].data_len   = (uint32_t)data_len;
    g_stains[idx].ghost_len  = (uint32_t)ghost_len;
    g_stains[idx].data       = dcopy;
    g_stains[idx].ghost_data = gcopy;
    save_stains();
    return id;
}

size_t vonline_stains_query(uint32_t area_id, const uint32_t *cells, size_t n_cells,
                            VOnlineStainView *out, size_t max_out) {
    if (!out || max_out == 0) return 0;
    if (max_out > 32) max_out = 32;
    size_t written = 0;

    /* 1. Include locally recorded player bloodstains first (up to 6). */
    if (g_stain_count > 0) {
        size_t idxs[MAX_STAINS];
        size_t n = 0;
        for (size_t i = 0; i < g_stain_count; ++i) {
            if (g_stains[i].area_id == area_id && cell_matches(g_stains[i].cell_id, cells, n_cells)) {
                idxs[n++] = i;
            }
        }
        size_t cap = (max_out < 6) ? max_out : 6;
        for (size_t i = 0; i < n && written < cap; ++i) {
            const StainRec *st = &g_stains[idxs[i]];
            out[written].stain_id   = st->stain_id;
            out[written].area_id    = st->area_id;
            out[written].cell_id    = st->cell_id;
            out[written].data_len   = st->data_len;
            out[written].data       = st->data;
            out[written].ghost_len  = st->ghost_len;
            out[written].ghost_data = st->ghost_data;
            ++written;
        }
    }

    /* 2. Populate procedural Fashion Souls bloodstains from verified area anchors (subset per session). */
    VOnlineAnchor anchors[64];
    size_t n_anc = vonline_messages_get_anchors(area_id, cells, n_cells, anchors, 64);
    if (n_anc > 0 && written < max_out) {
        /* Deterministic per-session subset (~55% of area anchors, min 3 if available) so
         * 0x0400 and 0x0392 return consistent stain IDs and 0x0393 matches seamlessly. */
        size_t synth_slot = 0;
        for (size_t i = 0; i < n_anc && written < max_out && synth_slot < 32; ++i) {
            uint64_t h = splitmix64(g_session_salt ^ ((uint64_t)anchors[i].index * 0x9E3779B97F4A7C15ULL));
            if (n_anc > 4 && (h % 100u) >= 55u) continue;
            uint32_t sid = SYNTH_STAIN_BASE + anchors[i].index;
            synth_stain_meta(g_synth_stain_bufs[synth_slot], sid, &anchors[i], h);
            out[written].stain_id   = sid;
            out[written].area_id    = anchors[i].area_id;
            out[written].cell_id    = anchors[i].cell_id;
            out[written].data_len   = STAIN_META_LEN;
            out[written].data       = g_synth_stain_bufs[synth_slot];
            out[written].ghost_len  = 0;
            out[written].ghost_data = NULL;
            ++written;
            ++synth_slot;
        }
    }
    return written;
}

int vonline_stains_find(uint32_t stain_id, VOnlineStainView *out) {
    if (!out) return 0;
    /* 1. Check locally recorded bloodstains */
    for (size_t i = 0; i < g_stain_count; ++i) {
        if (g_stains[i].stain_id == stain_id) {
            out->stain_id   = g_stains[i].stain_id;
            out->area_id    = g_stains[i].area_id;
            out->cell_id    = g_stains[i].cell_id;
            out->data_len   = g_stains[i].data_len;
            out->data       = g_stains[i].data;
            out->ghost_len  = g_stains[i].ghost_len;
            out->ghost_data = g_stains[i].ghost_data;
            return 1;
        }
    }
    /* 2. Deterministically synthesize matching Fashion Souls death replay for procedural bloodstain */
    if (stain_id >= SYNTH_STAIN_BASE) {
        uint32_t anc_idx = stain_id - SYNTH_STAIN_BASE;
        VOnlineAnchor a;
        if (vonline_messages_get_anchor_by_index(anc_idx, &a)) {
            uint64_t h = splitmix64(g_session_salt ^ ((uint64_t)a.index * 0x9E3779B97F4A7C15ULL));
            synth_stain_meta(g_synth_death_meta, stain_id, &a, h);
            synth_death_ghost(g_synth_death_buf, &a, h);
            out->stain_id   = stain_id;
            out->area_id    = a.area_id;
            out->cell_id    = a.cell_id;
            out->data_len   = STAIN_META_LEN;
            out->data       = g_synth_death_meta;
            out->ghost_len  = DEATH_GHOST_LEN;
            out->ghost_data = g_synth_death_buf;
            return 1;
        }
    }
    return 0;
}
