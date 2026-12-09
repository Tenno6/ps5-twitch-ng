#ifndef STREAMER_H
#define STREAMER_H

/* Start/stop the PS5 -> RTMP(S) stream in background threads. */

typedef struct {
  char url[256];   /* rtmps://ingest.global-contribute.live-video.net/app */
  char key[160];   /* stream key (+ "?bandwidthtest=true" for a test); wiped after use */
  long bitrate_kbps;
} streamer_cfg_t;

typedef struct {
  int running, connected, tls, paused;
  int brb_manual;   /* button is on */
  int brb_reason;   /* while paused: 1 button, 2 game not in front, 0 capture blocked */
  long uptime_s, frames, reconnects, video_dropped, queue_ms, silence_chunks, audio_errors, pauses;
  double fps, kbps, audio_s;
  char last_error[160];
} streamer_status_t;

int streamer_start(const streamer_cfg_t *cfg); /* -1 if already running */
void streamer_stop(const char *why);           /* blocks until stopped */
void streamer_status(streamer_status_t *s);

/* "Be right back": manual switch, and automatic when the game isn't in front
 * (default on). Both may be set before or during a stream. */
void streamer_set_brb(int on);
void streamer_set_auto_brb(int on);

#endif
