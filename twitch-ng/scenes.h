/* scenes: custom full-screen scenes for twitch-ng (shown instead of the game).
 *
 * Up to SCENES_MAX scenes, ids s1..s8, stored as flat files in one folder:
 *   sN.json     name, audio, the editor's layers (so the page can edit it again)
 *   sN.scn      the encoded clip (common/scene_enc)
 *   sN.jpg      small preview for the page
 *   sN.bg.jpg   the background photo, if the scene has one (for editing)
 *   rules.json  which scene shows when (leaving the game, capture blocked,
 *               stream start, stream end)
 * "brb" is the built-in "Be right back" clip and can't be edited.
 *
 * The page renders the picture itself and uploads it as raw I420 in parts of
 * up to 64 KB (the web server's body limit); saving encodes it once. */
#ifndef SCENES_H
#define SCENES_H

#include "cJSON.h"
#include "http_server.h"

#define SCENES_MAX 8

void scenes_init(const char *dir);

/* Handles /api/scenes*; returns 1 if the path was one of ours. */
int scenes_handle(const http_req_t *q, http_resp_t *r);

/* Adds "scenes": {max, list, rules, showing} to the status object. */
void scenes_status(cJSON *root);

/* Stream start: show the start scene if the rules have one. */
void scenes_stream_started(void);
/* Stream stop requested: show the end scene if the rules have one and return
 * how many seconds to keep it up (0 = stop now). */
int scenes_stop_delay(void);
/* After the stream stopped: back to the game for next time. */
void scenes_stream_stopped(void);
/* About once every few seconds: ends a timed start scene. */
void scenes_tick(void);
/* The "Be right back" button of older pages: on = built-in clip, off = game. */
void scenes_show_brb(int on);

#endif
