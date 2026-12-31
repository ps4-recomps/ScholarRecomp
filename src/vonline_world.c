/* Virtual Online world telemetry, bonfire warp activity, worldwide death counter,
 * and Majula Victors' Stone leaderboard with compact local persistence (vonline_world.bin). */
#include "vonline_world.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VOW_MAGIC 0x31574F56u /* "VOW1" */
#define VOW_BASE_DEATHS 412847209ULL
#define VOW_BASE_EPOCH  1767225600LL /* 2026-01-01T00:00:00Z */
#define VOW_SEED_CHAMPS 50u

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef CRITICAL_SECTION vow_mutex_t;
static vow_mutex_t g_lock;
static int g_lock_init = 0;
static void vow_ensure_lock(void) {
    if (!g_lock_init) { InitializeCriticalSection(&g_lock); g_lock_init = 1; }
}
static void vow_lock(void) { vow_ensure_lock(); EnterCriticalSection(&g_lock); }
static void vow_unlock(void) { LeaveCriticalSection(&g_lock); }
#else
#include <pthread.h>
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static void vow_lock(void) { pthread_mutex_lock(&g_lock); }
static void vow_unlock(void) { pthread_mutex_unlock(&g_lock); }
#endif

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint64_t local_deaths;
    uint32_t sinner_level;
    uint32_t covenant;
    uint32_t soul_total;
    uint32_t player_level;
    uint32_t ps_registered;
    uint32_t ps_char_id;
    uint32_t ps_score;
    uint32_t ps_append_len;
    uint8_t  ps_append[512];
    char     char_name[64];
} WorldStateDisk;

static WorldStateDisk g_state;
static char g_store_path[1024];
static int g_has_path = 0;

static atomic_uint g_sinner_level = 0;
static atomic_uint g_covenant = 0;
static atomic_uint g_soul_total = 0;
static atomic_uint g_player_level = 0;

static const char *const kChampionNames[VOW_SEED_CHAMPS] = {
    "Vengarl",    "AshenBlade", "Creighton",  "IronTarkus", "Lucatiel",
    "SunSolaire", "DrangMerc",  "HeideKnight","AlonneCapt", "FumeRaider",
    "Velstadt",   "IvoryGuard", "ShulvaSeer", "MirrahDuel", "ForossaAce",
    "CaleWander", "Benhart",    "Sellsword",  "HexerFelkin","StoneHavel",
    "SunbroJude", "Drangleic",  "BellWarden", "RatVanguard","BlueVigil",
    "BloodBaron", "Dragonkin",  "CryptLord",  "AmanaSage",  "BelfryBell",
    "Bastille",   "NoManRogue", "GutterRat",  "Tseldora",   "AldiaHand",
    "ShrineOath", "Greatsword", "Twinblade",  "CaestusKid", "PyroMancer",
    "DarkLurker", "PursuerSL1", "RuinsGuard", "SmelterBro", "AerieDrake",
    "BrumeAsh",   "LoyceSnow",  "SanctumBow", "MajulaCat",  "BearerCurse",
};

static const uint32_t kChampionScores[VOW_SEED_CHAMPS] = {
    342, 318, 295, 274, 251, 238, 224, 210, 198, 187,
    176, 165, 154, 145, 136, 128, 121, 114, 108, 102,
     96,  91,  86,  81,  77,  73,  69,  65,  61,  58,
     55,  52,  49,  46,  43,  40,  37,  34,  31,  28,
     25,  22,  19,  16,  14,  12,  10,   8,   6,   5,
};

static void vow_save_locked(void) {
    if (!g_has_path || !g_store_path[0]) return;
    g_state.magic = VOW_MAGIC;
    g_state.version = 1;
    FILE *fp = fopen(g_store_path, "wb");
    if (!fp) return;
    fwrite(&g_state, sizeof(g_state), 1, fp);
    fclose(fp);
}

void vonline_world_init(const char *user_dir) {
    vow_lock();
    memset(&g_state, 0, sizeof(g_state));
    g_state.magic = VOW_MAGIC;
    g_state.version = 1;
    g_has_path = 0;
    g_store_path[0] = '\0';

    if (user_dir && *user_dir) {
        int n = snprintf(g_store_path, sizeof(g_store_path), "%s/vonline_world.bin", user_dir);
        if (n > 0 && (size_t)n < sizeof(g_store_path)) {
            g_has_path = 1;
            FILE *fp = fopen(g_store_path, "rb");
            if (fp) {
                WorldStateDisk disk;
                if (fread(&disk, sizeof(disk), 1, fp) == 1 &&
                    disk.magic == VOW_MAGIC && disk.version == 1) {
                    if (disk.ps_append_len > sizeof(disk.ps_append))
                        disk.ps_append_len = sizeof(disk.ps_append);
                    disk.char_name[sizeof(disk.char_name) - 1] = '\0';
                    g_state = disk;
                }
                fclose(fp);
            }
        }
    }

    atomic_store(&g_sinner_level, g_state.sinner_level);
    atomic_store(&g_covenant, g_state.covenant);
    atomic_store(&g_soul_total, g_state.soul_total);
    atomic_store(&g_player_level, g_state.player_level);
    vow_unlock();
}

uint64_t vonline_world_total_deaths(void) {
    vow_lock();
    uint64_t local = g_state.local_deaths;
    vow_unlock();
    long long now = (long long)time(NULL);
    uint64_t drift = (now > VOW_BASE_EPOCH) ? (uint64_t)((now - VOW_BASE_EPOCH) / 4LL) : 0ULL;
    return VOW_BASE_DEATHS + drift + local;
}

void vonline_world_record_deaths(uint64_t delta) {
    if (delta == 0) return;
    if (delta > 1000000ULL) delta = 1000000ULL;
    vow_lock();
    g_state.local_deaths += delta;
    vow_save_locked();
    vow_unlock();
}

void vonline_world_update_player_status(const char *char_name, uint32_t flags,
                                        uint32_t covenant, uint32_t sinner_level,
                                        uint32_t level, uint32_t soul_total) {
    int changed = 0;
    vow_lock();
    if (char_name && *char_name && strncmp(g_state.char_name, char_name, sizeof(g_state.char_name) - 1) != 0) {
        snprintf(g_state.char_name, sizeof(g_state.char_name), "%s", char_name);
        changed = 1;
    }
    if ((flags & VOW_STATUS_COVENANT) && g_state.covenant != covenant) {
        g_state.covenant = covenant;
        changed = 1;
    }
    if ((flags & VOW_STATUS_SINNER) && g_state.sinner_level != sinner_level) {
        g_state.sinner_level = sinner_level;
        changed = 1;
    }
    if ((flags & VOW_STATUS_LEVEL) && level > 0 && g_state.player_level != level) {
        g_state.player_level = level;
        changed = 1;
    }
    if ((flags & VOW_STATUS_SOUL_TOTAL) && soul_total > 0 && g_state.soul_total != soul_total) {
        g_state.soul_total = soul_total;
        changed = 1;
    }
    if (changed) vow_save_locked();
    vow_unlock();

    if (flags & VOW_STATUS_SINNER) atomic_store(&g_sinner_level, sinner_level);
    if (flags & VOW_STATUS_COVENANT) atomic_store(&g_covenant, covenant);
    if ((flags & VOW_STATUS_LEVEL) && level > 0) atomic_store(&g_player_level, level);
    if ((flags & VOW_STATUS_SOUL_TOTAL) && soul_total > 0) atomic_store(&g_soul_total, soul_total);
}

uint32_t vonline_world_sinner_level(void) { return atomic_load(&g_sinner_level); }
uint32_t vonline_world_covenant(void)     { return atomic_load(&g_covenant); }
uint32_t vonline_world_soul_total(void)   { return atomic_load(&g_soul_total); }
uint32_t vonline_world_player_level(void) { return atomic_load(&g_player_level); }

size_t vonline_world_matching_areas(int covenants_enabled, VOnlineAreaActivity *out, size_t max_out) {
    if (!out || max_out == 0) return 0;

    /* NetworkAreaParam 8-digit map IDs grouped by Soul Memory progression tier. */
    static const uint32_t kEarly[] = {
        10100000u, /* Forest of Fallen Giants */
        10310000u, /* Heide's Tower of Flame */
        10180000u, /* No-Man's Wharf */
        10160000u, /* The Lost Bastille / Belfry Luna */
        10230000u, /* Huntsman's Copse */
        10320000u, /* Shaded Woods */
    };
    static const uint32_t kMid[] = {
        10160000u, /* The Lost Bastille / Belfry Luna */
        10190000u, /* Iron Keep / Belfry Sol */
        10170000u, /* Harvest Valley / Earthen Peak */
        10140000u, /* Brightstone Cove Tseldora */
        10330000u, /* Doors of Pharros */
        10340000u, /* Grave of Saints */
        10250000u, /* The Gutter / Black Gulch */
        10290000u, /* Undead Purgatory */
    };
    static const uint32_t kLate[] = {
        20210000u, /* Drangleic Castle */
        20100000u, /* Shrine of Amana */
        20110000u, /* Undead Crypt */
        10150000u, /* Aldia's Keep */
        10270000u, /* Dragon Aerie / Dragon Shrine */
        10190000u, /* Iron Keep */
    };
    static const uint32_t kDlc[] = {
        50350000u, /* Shulva, Sanctum City */
        50360000u, /* Brume Tower */
        50370000u, /* Frozen Eleum Loyce */
        20210000u, /* Drangleic Castle */
        10190000u, /* Iron Keep */
        10270000u, /* Dragon Aerie */
    };

    uint32_t sm = vonline_world_soul_total();
    const uint32_t *pool = kEarly;
    size_t pool_len = sizeof(kEarly) / sizeof(kEarly[0]);
    if (sm >= 1800000u) {
        pool = kDlc;
        pool_len = sizeof(kDlc) / sizeof(kDlc[0]);
    } else if (sm >= 850000u) {
        pool = kLate;
        pool_len = sizeof(kLate) / sizeof(kLate[0]);
    } else if (sm >= 220000u) {
        pool = kMid;
        pool_len = sizeof(kMid) / sizeof(kMid[0]);
    }

    /* Softly rotate active hotspots every 10 minutes so the Travel menu feels alive. */
    uint64_t bucket = (uint64_t)(time(NULL) / 600LL);
    size_t start = (size_t)(bucket % pool_len);

    size_t n = 0;
    size_t want = max_out < 5u ? max_out : 5u;

    /* Prioritize covenant territories when Virtual Covenants is enabled. */
    if (covenants_enabled && want >= 2u) {
        static const uint32_t kCovAreas[4] = {10160000u, 10190000u, 10330000u, 10340000u};
        uint32_t c0 = kCovAreas[bucket % 4u];
        uint32_t c1 = kCovAreas[(bucket + 1u) % 4u];
        out[n++] = (VOnlineAreaActivity){c0, 240u};
        if (n < want) out[n++] = (VOnlineAreaActivity){c1, 210u};
    }

    for (size_t i = 0; i < pool_len && n < want; ++i) {
        uint32_t aid = pool[(start + i) % pool_len];
        int dup = 0;
        for (size_t j = 0; j < n; ++j) {
            if (out[j].area_id == aid) { dup = 1; break; }
        }
        if (dup) continue;
        uint32_t score = (uint32_t)(195u - (uint32_t)n * 20u);
        out[n++] = (VOnlineAreaActivity){aid, score};
    }
    return n;
}

/* Builds a clean UTF-16LE player name append blob for seeded Victors' Stone champions. */
static uint32_t build_seed_append_data(const char *name, uint8_t out[512]) {
    memset(out, 0, 512);
    size_t len = strlen(name);
    if (len > 15u) len = 15u;
    for (size_t i = 0; i < len; ++i) {
        out[i * 2]     = (uint8_t)name[i];
        out[i * 2 + 1] = 0;
    }
    return 32u;
}

static size_t build_sorted_board_locked(VOnlinePowerStoneEntry *board, size_t cap) {
    size_t n = 0;
    for (uint32_t i = 0; i < VOW_SEED_CHAMPS && n < cap; ++i) {
        VOnlinePowerStoneEntry *e = &board[n++];
        memset(e, 0, sizeof(*e));
        e->player_id    = 500000u + i;
        e->character_id = 500000u + i;
        e->score        = kChampionScores[i];
        e->append_len   = build_seed_append_data(kChampionNames[i], e->append_data);
    }

    if (g_state.ps_registered && n < cap) {
        VOnlinePowerStoneEntry *e = &board[n++];
        memset(e, 0, sizeof(*e));
        e->player_id    = 1u;
        e->character_id = g_state.ps_char_id ? g_state.ps_char_id : 1u;
        e->score        = g_state.ps_score;
        if (g_state.ps_append_len > 0) {
            e->append_len = g_state.ps_append_len;
            memcpy(e->append_data, g_state.ps_append, e->append_len);
        } else {
            const char *nm = g_state.char_name[0] ? g_state.char_name : "BearerOfCurse";
            e->append_len = build_seed_append_data(nm, e->append_data);
        }
    }

    /* Insertion sort descending by score (player wins ties for nicer UX). */
    for (size_t i = 1; i < n; ++i) {
        VOnlinePowerStoneEntry tmp = board[i];
        size_t j = i;
        while (j > 0 && (board[j - 1].score < tmp.score ||
                         (board[j - 1].score == tmp.score && tmp.player_id == 1u && board[j - 1].player_id != 1u))) {
            board[j] = board[j - 1];
            --j;
        }
        board[j] = tmp;
    }

    uint32_t cur_rank = 1u;
    for (size_t i = 0; i < n; ++i) {
        board[i].seq = (uint32_t)(i + 1u);
        if (i > 0 && board[i].score < board[i - 1].score) cur_rank = (uint32_t)(i + 1u);
        board[i].rank = cur_rank;
    }
    return n;
}

void vonline_world_register_power_stone(uint32_t char_id, uint32_t score,
                                        const uint8_t *append_data, size_t append_len) {
    vow_lock();
    g_state.ps_registered = 1u;
    g_state.ps_char_id = char_id ? char_id : 1u;
    g_state.ps_score = score;
    if (append_data && append_len > 0) {
        if (append_len > sizeof(g_state.ps_append)) append_len = sizeof(g_state.ps_append);
        g_state.ps_append_len = (uint32_t)append_len;
        memcpy(g_state.ps_append, append_data, append_len);
    }
    vow_save_locked();
    vow_unlock();
}

uint32_t vonline_world_power_stone_count(void) {
    vow_lock();
    uint32_t total = VOW_SEED_CHAMPS + (g_state.ps_registered ? 1u : 0u);
    vow_unlock();
    return total;
}

size_t vonline_world_power_stone_ranking(uint32_t base_seq, uint32_t count,
                                         VOnlinePowerStoneEntry *out, size_t max_out) {
    if (!out || max_out == 0 || count == 0) return 0;
    VOnlinePowerStoneEntry board[VOW_SEED_CHAMPS + 2u];
    vow_lock();
    size_t total = build_sorted_board_locked(board, VOW_SEED_CHAMPS + 2u);
    vow_unlock();

    size_t start = (base_seq > 0) ? (size_t)(base_seq - 1u) : 0u;
    if (start >= total) return 0;
    size_t avail = total - start;
    size_t n = count < avail ? (size_t)count : avail;
    if (n > max_out) n = max_out;
    memcpy(out, board + start, n * sizeof(VOnlinePowerStoneEntry));
    return n;
}

int vonline_world_power_stone_my_ranking(uint32_t char_id, VOnlinePowerStoneEntry *out) {
    if (!out) return 0;
    VOnlinePowerStoneEntry board[VOW_SEED_CHAMPS + 2u];
    vow_lock();
    int reg = (int)g_state.ps_registered;
    uint32_t my_cid = g_state.ps_char_id;
    size_t total = build_sorted_board_locked(board, VOW_SEED_CHAMPS + 2u);
    vow_unlock();

    if (!reg) return 0;
    for (size_t i = 0; i < total; ++i) {
        if (board[i].player_id == 1u && (!char_id || !my_cid || board[i].character_id == char_id)) {
            *out = board[i];
            return 1;
        }
    }
    return 0;
}
