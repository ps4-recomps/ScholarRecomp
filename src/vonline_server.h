/* Embedded in-process FRPG2 loopback server (127.0.0.1 only) for ScholarRecomp Virtual Online. */
#ifndef VONLINE_SERVER_H
#define VONLINE_SERVER_H

#include <stdint.h>

/* Starts the local Login (TCP), Auth (TCP), and Game (UDP) servers on 127.0.0.1.
 * Writes the bound Login TCP port to `*out_login_port`. Returns 0 on success. */
int vonline_server_start(const char *user_dir, uint16_t *out_login_port);

/* Stops the embedded server threads cleanly. */
void vonline_server_stop(void);

#endif /* VONLINE_SERVER_H */
