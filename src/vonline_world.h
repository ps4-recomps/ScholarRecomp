/* Virtual Online world telemetry, bonfire activity, worldwide death counter, and Victors' Stone leaderboard. */
#ifndef VONLINE_WORLD_H
#define VONLINE_WORLD_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t area_id;
    uint32_t count;
} VOnlineAreaActivity;

typedef struct {
    uint32_t player_id;
    uint32_t character_id;
    uint32_t seq;
    uint32_t rank;
    uint32_t score;
    uint32_t append_len;
    uint8_t  append_data[512];
} VOnlinePowerStoneEntry;

/* Initialize world state and load persisted records from <user_dir>/vonline_world.bin. */
void vonline_world_init(const char *user_dir);

/* Worldwide death counter (Majula Far Fire obelisk: 0x03f0 / 0x03f1 / 0x03f2). */
uint64_t vonline_world_total_deaths(void);
void vonline_world_record_deaths(uint64_t delta);

/* Live player telemetry updated from RequestUpdatePlayerStatus (0x03b8).
 * `flags` bitmask marks which fields were present in this packet (DS2 sends partial deltas):
 *   bit 0 (1): covenant, bit 1 (2): sinner_level, bit 2 (4): level, bit 3 (8): soul_total. */
#define VOW_STATUS_COVENANT   (1u << 0)
#define VOW_STATUS_SINNER     (1u << 1)
#define VOW_STATUS_LEVEL      (1u << 2)
#define VOW_STATUS_SOUL_TOTAL (1u << 3)
void vonline_world_update_player_status(const char *char_name, uint32_t flags,
                                        uint32_t covenant, uint32_t sinner_level,
                                        uint32_t level, uint32_t soul_total);
uint32_t vonline_world_sinner_level(void);
uint32_t vonline_world_covenant(void);
uint32_t vonline_world_soul_total(void);
uint32_t vonline_world_player_level(void);

/* Dynamic bonfire warp activity borders (0x03fa RequestGetRightMatchingArea).
 * Writes up to max_out entries into `out` and returns entry count. */
size_t vonline_world_matching_areas(int covenants_enabled, VOnlineAreaActivity *out, size_t max_out);

/* Majula Victors' Stone (Company of Champions) leaderboard (0x03f3 / 0x03f4 / 0x03f5 / 0x03f8). */
void vonline_world_register_power_stone(uint32_t char_id, uint32_t score,
                                        const uint8_t *append_data, size_t append_len);
uint32_t vonline_world_power_stone_count(void);
size_t vonline_world_power_stone_ranking(uint32_t base_seq, uint32_t count,
                                         VOnlinePowerStoneEntry *out, size_t max_out);
int vonline_world_power_stone_my_ranking(uint32_t char_id, VOnlinePowerStoneEntry *out);

#ifdef __cplusplus
}
#endif

#endif /* VONLINE_WORLD_H */
