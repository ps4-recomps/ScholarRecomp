/* Virtual Online ghost & bloodstain storage (local persistence + per-area queries). */
#ifndef VONLINE_GHOSTS_H
#define VONLINE_GHOSTS_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t ghost_id;
    uint32_t area_id;
    uint32_t cell_id;
    uint32_t data_len;
    const uint8_t *data;
} VOnlineGhostView;

typedef struct {
    uint32_t stain_id;
    uint32_t area_id;
    uint32_t cell_id;
    uint32_t data_len;
    const uint8_t *data;
    uint32_t ghost_len;
    const uint8_t *ghost_data;
} VOnlineStainView;

/* Initializes ghost & bloodstain stores and loads persisted records from user_dir. */
void vonline_ghosts_init(const char *user_dir);

/* Stores a newly uploaded white-phantom ghost (0x03B1) and persists to disk. Returns ghost_id. */
uint32_t vonline_ghosts_add(uint32_t area_id, uint32_t cell_id, const uint8_t *data, size_t data_len);

/* Queries ghosts for (area_id, cells[0..n_cells-1]). If n_cells==0, matches any cell in area_id. */
size_t vonline_ghosts_query(uint32_t area_id, const uint32_t *cells, size_t n_cells,
                            VOnlineGhostView *out, size_t max_out);

/* Stores a newly uploaded bloodstain + death ghost (0x0391) and persists to disk. Returns stain_id. */
uint32_t vonline_stains_add(uint32_t area_id, uint32_t cell_id,
                            const uint8_t *data, size_t data_len,
                            const uint8_t *ghost_data, size_t ghost_len);

/* Queries bloodstains for (area_id, cells[0..n_cells-1]). If n_cells==0, matches any cell in area_id. */
size_t vonline_stains_query(uint32_t area_id, const uint32_t *cells, size_t n_cells,
                            VOnlineStainView *out, size_t max_out);

/* Looks up a single bloodstain by stain_id (for 0x0393 RequestGetDeadingGhost). Returns 1 if found. */
int vonline_stains_find(uint32_t stain_id, VOnlineStainView *out);

#endif /* VONLINE_GHOSTS_H */
