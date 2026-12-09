#include "focus.h"

#include <stdint.h>
#include <string.h>

extern int sceLncUtilGetAppIdOfRunningBigApp(void);
extern int sceLncUtilGetAppFocusedAppStatus(void *status, void *unused);

int focus_game_in_front(void) {
  uint8_t st[256], spare[256];
  int big = sceLncUtilGetAppIdOfRunningBigApp();
  if (big < 0) return 0; /* no game running */
  memset(st, 0, sizeof st);
  memset(spare, 0, sizeof spare);
  if (sceLncUtilGetAppFocusedAppStatus(st, spare) != 0) return -1;
  int32_t focused;
  memcpy(&focused, st, 4);
  return focused == big ? 1 : 0;
}
