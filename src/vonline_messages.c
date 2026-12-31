/* Curated DS2 soapstone message store with per-visit randomized subset sampling and local persistence. */
#include "vonline_messages.h"
#include "vonline_crypto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    uint32_t area_id;
    uint32_t cell_id;
    int16_t  x_q, y_q, z_q;
    uint16_t yaw;
    uint16_t tmpl1;
    uint16_t word1;
    uint16_t tmpl2;
    uint16_t word2;
    uint8_t  conj;
    uint8_t  category;
    uint16_t rating;
} VOnlineCuratedMsg;

#include "vonline_messages_data.inc"

#define CURATED_COUNT (sizeof(kVOnlineCuratedMessages) / sizeof(kVOnlineCuratedMessages[0]))
#define CURATED_ID_BASE 100000u
#define MAX_PLAYER_MSGS 256

typedef struct {
    uint32_t area_id;
    uint32_t cell_id;
    uint32_t msg_id;
    uint32_t char_id;
    uint32_t good;
    uint8_t  blob[28];
} PlayerMsg;

static const char *const kFakeAuthors[] = {
    "Solaire", "Lucatiel", "Benhart", "Gavlan", "Vengarl", "Tark",
    "Cale", "Creighton", "Pate", "Navlaan", "Agdayne", "Bradley",
    "BashfulRay", "JesterThomas", "Maldron", "MasterlessGlencour",
};
#define AUTHOR_COUNT (sizeof(kFakeAuthors) / sizeof(kFakeAuthors[0]))

static uint16_t g_curated_bonus[CURATED_COUNT];
static PlayerMsg g_player_msgs[MAX_PLAYER_MSGS];
static time_t g_player_last_appraisal[MAX_PLAYER_MSGS];
static size_t g_player_count = 0;
static uint32_t g_next_player_id = 1000;
static char g_db_path[4200];

static uint64_t g_session_salt = 0;
static uint32_t g_last_area = 0;
static uint64_t g_visit_seed = 0;

static uint64_t splitmix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void build_blob(const VOnlineCuratedMsg *m, uint8_t out[28]) {
    memset(out, 0, 28);
    out[0] = 3; /* version = 3 */
    wr_le16(out + 4,  (uint16_t)m->x_q);
    wr_le16(out + 6,  (uint16_t)m->y_q);
    wr_le16(out + 8,  (uint16_t)m->z_q);
    wr_le16(out + 10, m->yaw);
    wr_le16(out + 12, m->tmpl1);
    wr_le16(out + 14, m->tmpl2);
    wr_le16(out + 16, m->word1);
    wr_le16(out + 18, m->word2);
    out[20] = m->conj;
}

static void save_player_db(void) {
    if (!g_db_path[0]) return;
    FILE *f = fopen(g_db_path, "wb");
    if (!f) return;
    /* VOM2: header [magic, player_count, curated_count], player msgs, curated rating deltas. */
    uint32_t hdr[3] = {0x324D4F56u, (uint32_t)g_player_count, (uint32_t)CURATED_COUNT}; /* "VOM2" */
    fwrite(hdr, sizeof(uint32_t), 3, f);
    if (g_player_count > 0) fwrite(g_player_msgs, sizeof(PlayerMsg), g_player_count, f);
    fwrite(g_curated_bonus, sizeof(uint16_t), CURATED_COUNT, f);
    fclose(f);
}

void vonline_messages_init(const char *user_dir) {
    memset(g_curated_bonus, 0, sizeof(g_curated_bonus));
    memset(g_player_last_appraisal, 0, sizeof(g_player_last_appraisal));
    g_player_count = 0;
    g_next_player_id = 1000;
    g_last_area = 0;

    time_t now = time(NULL);
    uint64_t r = 0;
    vonline_rand_bytes((uint8_t *)&r, sizeof(r));
    g_session_salt = r ^ (uint64_t)now;
    g_visit_seed = splitmix64(g_session_salt);

    g_db_path[0] = '\0';
    if (user_dir && *user_dir) {
        snprintf(g_db_path, sizeof(g_db_path), "%s/vonline_messages.bin", user_dir);
        FILE *f = fopen(g_db_path, "rb");
        if (f) {
            uint32_t hdr[3] = {0, 0, 0};
            if (fread(hdr, sizeof(uint32_t), 2, f) == 2 &&
                (hdr[0] == 0x314D4F56u || hdr[0] == 0x324D4F56u)) {
                uint32_t curated_n = 0;
                if (hdr[0] == 0x324D4F56u && fread(&curated_n, sizeof(uint32_t), 1, f) != 1) {
                    curated_n = 0;
                }
                size_t n = hdr[1] < MAX_PLAYER_MSGS ? hdr[1] : MAX_PLAYER_MSGS;
                g_player_count = fread(g_player_msgs, sizeof(PlayerMsg), n, f);
                for (size_t i = 0; i < g_player_count; ++i) {
                    if (g_player_msgs[i].msg_id >= g_next_player_id)
                        g_next_player_id = g_player_msgs[i].msg_id + 1;
                    g_player_last_appraisal[i] = now;
                }
                if (hdr[0] == 0x324D4F56u && curated_n > 0) {
                    size_t cn = curated_n < CURATED_COUNT ? curated_n : CURATED_COUNT;
                    if (fread(g_curated_bonus, sizeof(uint16_t), cn, f) != cn) {
                        memset(g_curated_bonus, 0, sizeof(g_curated_bonus));
                    }
                }
            }
            fclose(f);
        }
    }
    printf("VOnline: loaded %zu curated messages + %zu player messages\n",
           (size_t)CURATED_COUNT, g_player_count);
}

void vonline_messages_on_area(uint32_t area_id) {
    if (area_id != 0 && area_id != g_last_area) {
        g_last_area = area_id;
        uint64_t r = 0;
        vonline_rand_bytes((uint8_t *)&r, sizeof(r));
        g_visit_seed = splitmix64(g_session_salt ^ r ^ ((uint64_t)area_id << 17));
    }
}

static int cell_in_list(uint32_t cell, const uint32_t *cells, size_t count) {
    if (!cells || count == 0) return 1;
    for (size_t i = 0; i < count; ++i) {
        if (cells[i] == cell) return 1;
    }
    return 0;
}

typedef struct {
    size_t   idx;
    uint64_t rank;
} ScoredIdx;

static int cmp_scored(const void *a, const void *b) {
    uint64_t ra = ((const ScoredIdx *)a)->rank;
    uint64_t rb = ((const ScoredIdx *)b)->rank;
    return (ra < rb) ? -1 : (ra > rb ? 1 : 0);
}

size_t vonline_messages_query(uint32_t area_id, const uint32_t *cells, size_t cell_count,
                              uint32_t viewer_char_id, VOnlineOutMsg *out, size_t max_out) {
    if (!out || max_out == 0) return 0;
    vonline_messages_on_area(area_id);

    size_t n_out = 0;

    /* 1. Include player-written messages from other characters/playthroughs first (up to 6). */
    size_t player_cap = max_out < 6 ? max_out : 6;
    for (size_t i = 0; i < g_player_count && n_out < player_cap; ++i) {
        const PlayerMsg *pm = &g_player_msgs[i];
        if (area_id != 0 && pm->area_id != area_id) continue;
        if (!cell_in_list(pm->cell_id, cells, cell_count)) continue;
        if (viewer_char_id != 0 && pm->char_id == viewer_char_id) continue;
        VOnlineOutMsg *dst = &out[n_out++];
        /* Use a non-1 synthetic player_id so DS2 never discards cross-character local messages. */
        dst->player_id = 100u + (uint32_t)(i % 64u);
        dst->char_id   = pm->char_id ? pm->char_id : 1u;
        dst->msg_id    = pm->msg_id;
        dst->good      = pm->good;
        dst->cell_id   = pm->cell_id;
        memcpy(dst->blob, pm->blob, 28);
        dst->author    = kFakeAuthors[(pm->msg_id) % AUTHOR_COUNT];
    }

    /* 2. Collect curated candidates in this area (and matching cells, if provided). */
    ScoredIdx cands[256];
    size_t n_cands = 0;
    for (size_t i = 0; i < CURATED_COUNT && n_cands < 256; ++i) {
        const VOnlineCuratedMsg *m = &kVOnlineCuratedMessages[i];
        if (area_id != 0 && m->area_id != area_id) continue;
        if (!cell_in_list(m->cell_id, cells, cell_count)) continue;
        /* Deterministic per-visit rank: each visit to the same area picks a fresh randomized subset! */
        cands[n_cands].idx  = i;
        cands[n_cands].rank = splitmix64(g_visit_seed ^ ((uint64_t)i * 0x9e3779b97f4a7c15ULL));
        ++n_cands;
    }

    if (n_cands > 1) {
        qsort(cands, n_cands, sizeof(ScoredIdx), cmp_scored);
    }

    /* Show ~50% of the area's pool (at least 4 if available, capped at remaining room) so revisits feel fresh! */
    size_t room = max_out - n_out;
    size_t target = (n_cands + 1) / 2;
    if (target < 4 && n_cands >= 4) target = 4;
    if (target > room) target = room;
    if (target > n_cands) target = n_cands;

    for (size_t k = 0; k < target && n_out < max_out; ++k) {
        size_t idx = cands[k].idx;
        const VOnlineCuratedMsg *m = &kVOnlineCuratedMessages[idx];
        VOnlineOutMsg *dst = &out[n_out++];
        dst->player_id = 2u + (uint32_t)(idx % 64u);
        dst->char_id   = 1u;
        dst->msg_id    = CURATED_ID_BASE + (uint32_t)idx;
        dst->good      = (uint32_t)m->rating + (uint32_t)g_curated_bonus[idx];
        dst->cell_id   = m->cell_id;
        build_blob(m, dst->blob);
        dst->author    = kFakeAuthors[idx % AUTHOR_COUNT];
    }

    return n_out;
}

uint32_t vonline_messages_create(uint32_t area_id, uint32_t cell_id, uint32_t char_id,
                                 const uint8_t *blob, size_t blob_len) {
    uint32_t id = g_next_player_id++;
    if (g_player_count < MAX_PLAYER_MSGS && blob && blob_len > 0) {
        size_t slot = g_player_count++;
        PlayerMsg *pm = &g_player_msgs[slot];
        memset(pm, 0, sizeof(*pm));
        pm->area_id = area_id;
        pm->cell_id = cell_id;
        pm->msg_id  = id;
        pm->char_id = char_id;
        pm->good    = 0;
        memcpy(pm->blob, blob, blob_len < 28 ? blob_len : 28);
        g_player_last_appraisal[slot] = time(NULL);
        save_player_db();
    }
    return id;
}

void vonline_messages_remove(uint32_t msg_id) {
    for (size_t i = 0; i < g_player_count; ++i) {
        if (g_player_msgs[i].msg_id == msg_id) {
            memmove(&g_player_msgs[i], &g_player_msgs[i + 1],
                    (g_player_count - i - 1) * sizeof(PlayerMsg));
            memmove(&g_player_last_appraisal[i], &g_player_last_appraisal[i + 1],
                    (g_player_count - i - 1) * sizeof(time_t));
            --g_player_count;
            save_player_db();
            return;
        }
    }
}

uint32_t vonline_messages_evaluate(uint32_t msg_id) {
    if (msg_id >= CURATED_ID_BASE && msg_id < CURATED_ID_BASE + CURATED_COUNT) {
        size_t idx = msg_id - CURATED_ID_BASE;
        ++g_curated_bonus[idx];
        save_player_db();
        return (uint32_t)kVOnlineCuratedMessages[idx].rating + (uint32_t)g_curated_bonus[idx];
    }
    for (size_t i = 0; i < g_player_count; ++i) {
        if (g_player_msgs[i].msg_id == msg_id) {
            ++g_player_msgs[i].good;
            save_player_db();
            return g_player_msgs[i].good;
        }
    }
    return 1;
}

uint32_t vonline_messages_get_rating(uint32_t msg_id) {
    if (msg_id >= CURATED_ID_BASE && msg_id < CURATED_ID_BASE + CURATED_COUNT) {
        size_t idx = msg_id - CURATED_ID_BASE;
        return (uint32_t)kVOnlineCuratedMessages[idx].rating + (uint32_t)g_curated_bonus[idx];
    }
    for (size_t i = 0; i < g_player_count; ++i) {
        if (g_player_msgs[i].msg_id == msg_id) {
            /* Simulated organic message appraisals: DS2 polls 0x03B0 for the player's own
             * placed messages and triggers an appraisal toast + HP heal when the count rises. */
            time_t now = time(NULL);
            if (g_player_last_appraisal[i] == 0) g_player_last_appraisal[i] = now;
            if (now - g_player_last_appraisal[i] >= 120) {
                uint64_t r = 0;
                vonline_rand_bytes((uint8_t *)&r, sizeof(r));
                g_player_last_appraisal[i] = now;
                if ((r % 100u) < 35u && g_player_msgs[i].good < 9999u) {
                    ++g_player_msgs[i].good;
                    save_player_db();
                    printf("VOnline: simulated appraisal on player message %u (rating=%u)\n",
                           msg_id, g_player_msgs[i].good);
                }
            }
            return g_player_msgs[i].good;
        }
    }
    return 0;
}

size_t vonline_messages_get_anchors(uint32_t area_id, const uint32_t *cells, size_t cell_count,
                                    VOnlineAnchor *out, size_t max_out) {
    if (!out || max_out == 0) return 0;
    size_t n = 0;
    for (size_t i = 0; i < CURATED_COUNT && n < max_out; ++i) {
        const VOnlineCuratedMsg *m = &kVOnlineCuratedMessages[i];
        if (m->area_id != area_id) continue;
        if (cells && cell_count > 0) {
            int match = 0;
            for (size_t c = 0; c < cell_count; ++c) {
                if (cells[c] == m->cell_id) { match = 1; break; }
            }
            if (!match) continue;
        }
        out[n].index   = (uint32_t)i;
        out[n].area_id = m->area_id;
        out[n].cell_id = m->cell_id;
        out[n].x_q     = m->x_q;
        out[n].y_q     = m->y_q;
        out[n].z_q     = m->z_q;
        out[n].yaw     = m->yaw;
        ++n;
    }
    return n;
}

int vonline_messages_get_anchor_by_index(uint32_t index, VOnlineAnchor *out) {
    if (!out || index >= CURATED_COUNT) return 0;
    const VOnlineCuratedMsg *m = &kVOnlineCuratedMessages[index];
    out->index   = index;
    out->area_id = m->area_id;
    out->cell_id = m->cell_id;
    out->x_q     = m->x_q;
    out->y_q     = m->y_q;
    out->z_q     = m->z_q;
    out->yaw     = m->yaw;
    return 1;
}
