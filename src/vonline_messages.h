/* Curated & player-written DS2 soapstone message store with per-visit randomized subset sampling. */
#ifndef VONLINE_MESSAGES_H
#define VONLINE_MESSAGES_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t player_id;
    uint32_t char_id;
    uint32_t msg_id;
    uint32_t good;
    uint32_t cell_id;
    uint8_t  blob[28];
    const char *author;
} VOnlineOutMsg;

/* Initialize message store and load player-written messages from <user_dir>/vonline_messages.bin. */
void vonline_messages_init(const char *user_dir);

/* Rotate the per-visit random seed whenever the player enters a new area. */
void vonline_messages_on_area(uint32_t area_id);

/* Query curated + player messages for `area_id`.
 * If `cells != NULL && cell_count > 0`, filters to messages in those cells.
 * `viewer_char_id` skips player-written messages owned by the currently active character
 * (which the game renders locally from save data) while serving messages left by other characters.
 * Returns number of messages written to `out` (up to `max_out`). */
size_t vonline_messages_query(uint32_t area_id, const uint32_t *cells, size_t cell_count,
                              uint32_t viewer_char_id, VOnlineOutMsg *out, size_t max_out);

/* Save a player-written message (`RequestCreateBloodMessage`). Returns assigned message_id. */
uint32_t vonline_messages_create(uint32_t area_id, uint32_t cell_id, uint32_t char_id,
                                 const uint8_t *blob, size_t blob_len);

/* Remove a player-written message (`RequestRemoveBloodMessage`). */
void vonline_messages_remove(uint32_t msg_id);

/* Increment rating for `msg_id` (`RequestEvaluateBloodMessage`). Returns new rating. */
uint32_t vonline_messages_evaluate(uint32_t msg_id);

/* Get current rating for `msg_id` (`RequestGetBloodMessageEvaluation`). */
uint32_t vonline_messages_get_rating(uint32_t msg_id);

/* Verified walkable world anchor (shared with procedural ghost & bloodstain generator). */
typedef struct {
    uint32_t index;
    uint32_t area_id;
    uint32_t cell_id;
    int16_t  x_q, y_q, z_q;
    uint16_t yaw;
} VOnlineAnchor;

/* Query verified walkable anchors in `area_id` (optionally filtered to `cells`). */
size_t vonline_messages_get_anchors(uint32_t area_id, const uint32_t *cells, size_t cell_count,
                                    VOnlineAnchor *out, size_t max_out);

/* Look up a single anchor by its stable curated index. Returns 1 if valid. */
int vonline_messages_get_anchor_by_index(uint32_t index, VOnlineAnchor *out);

#endif /* VONLINE_MESSAGES_H */
