#ifndef GAME_DETECT_H
#define GAME_DETECT_H

#include <stddef.h>

/* Returns 1 and fills the title ID (e.g. PPSA01234) and display name when a
 * PS5/PS4 game is running, 0 on the Home screen. */
int game_detect(char *tid_out, size_t tid_cap, char *name_out, size_t name_cap);

#endif
