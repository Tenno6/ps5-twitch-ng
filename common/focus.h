#ifndef FOCUS_H
#define FOCUS_H

/* Is the running game the app in front? (link with -lSceSystemService)
 * 1 = game in front, 0 = Home screen / another app / no game, -1 = unknown.
 * Measured on 13.60: sceLncUtilGetAppFocusedAppStatus fills a
 * struct whose first u32 is the focused app id (the game's app id and title id in game,
 * 0x4007 + "NPXS40087" on the Home screen); compare with the running big app. */
int focus_game_in_front(void);

#endif
