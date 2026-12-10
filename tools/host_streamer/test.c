/* Drives the real streamer through game -> scenes -> game with the fake capture.
 * Usage: host_streamer_test capdir sceneA.scn sceneB.scn rtmp://host/app key */
#include "scene_enc.h"
#include "stream_log.h"
#include "streamer.h"

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

int fake_avcap_load(const char *dir);
extern volatile int g_fake_away;
static struct timespec g_t0;
static double el(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (t.tv_sec - g_t0.tv_sec) + (t.tv_nsec - g_t0.tv_nsec) / 1e9;
}
void slog(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  printf("[%5.1f] ", el());
  vprintf(fmt, ap);
  va_end(ap);
  fflush(stdout);
}
void notify(const char *fmt, ...) { (void)fmt; }
void log_open(const char *p) { (void)p; }
void log_close(void) {}
void log_sync(void) {}

static scene_clip_t *load(const char *p) {
  scene_clip_t *c = malloc(sizeof *c);
  if (scene_clip_load(c, p, 16u << 20)) { fprintf(stderr, "can't load %s\n", p); exit(1); }
  return c;
}
static void at(double t, const char *what) {
  while (el() < t) {
    usleep(20000);
    static double next = 1;
    if (el() >= next) {
      next += 1;
      streamer_status_t s;
      streamer_status(&s);
      printf("[%5.1f] mix: ducking %d fallback %d cancel %.0f dB offset %d voice %d mic %.0f dB duck %.0f dB scene '%s'\n", el(),
             s.mic_ducking, s.mix_fallback, s.mix_cancel_db, s.mix_offset, s.voice, s.mic_db, s.duck_now_db, s.scene);
    }
  }
  printf("[%5.1f] === %s\n", el(), what);
  fflush(stdout);
}

int main(int argc, char **argv) {
  if (argc < 6) { fprintf(stderr, "usage\n"); return 2; }
  signal(SIGPIPE, SIG_IGN);
  if (fake_avcap_load(argv[1])) { fprintf(stderr, "capdir\n"); return 1; }
  clock_gettime(CLOCK_MONOTONIC, &g_t0);
  streamer_set_mic(1);
  streamer_set_auto_brb(1);
  streamer_cfg_t c = {0};
  snprintf(c.out[0].name, sizeof c.out[0].name, "test");
  snprintf(c.out[0].url, sizeof c.out[0].url, "%s", argv[4]);
  snprintf(c.out[0].key, sizeof c.out[0].key, "%s", argv[5]);
  c.n_out = 1;
  c.bitrate_kbps = 6000;
  streamer_start(&c);
  at(6, "manual scene A, audio GAME");
  streamer_set_scene(STREAMER_SLOT_MANUAL, load(argv[2]), SCENE_AUDIO_GAME, "s1");
  streamer_set_brb(1);
  at(12, "same scene, audio MIC only");
  streamer_set_scene(STREAMER_SLOT_MANUAL, load(argv[2]), SCENE_AUDIO_MIC, "s1");
  at(18, "built-in BRB, silent");
  streamer_set_scene(STREAMER_SLOT_MANUAL, NULL, SCENE_AUDIO_SILENT, "brb");
  at(24, "back to game, then 'left the game' -> scene B (away slot, silent)");
  streamer_set_brb(0);
  streamer_set_scene(STREAMER_SLOT_AWAY, load(argv[3]), SCENE_AUDIO_SILENT, "s2");
  g_fake_away = 1;
  at(30, "back in the game");
  g_fake_away = 0;
  at(37, "stop");
  streamer_stop("test done");
  return 0;
}
