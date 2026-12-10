/* PC stand-ins for the PS5-only parts of twitch-ng, so the real main.c,
 * scenes.c, web server and page run on a PC for testing (tools/host_daemon/run.sh).
 * The streamer is simulated: no capture, nothing is sent anywhere. */
#include "game_detect.h"
#include "https.h"
#include "scene_enc.h"
#include "stream_log.h"
#include "streamer.h"
#include "twitch_api.h"
#include "vault.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void log_open(const char *path) { (void)path; }
void log_close(void) {}
void log_sync(void) { fflush(stdout); }
void slog(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  fflush(stdout);
}
void notify(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  printf("[notify] ");
  vprintf(fmt, ap);
  printf("\n");
  va_end(ap);
  fflush(stdout);
}

int game_detect(char *tid, size_t tc, char *name, size_t nc) {
  snprintf(tid, tc, "PPSA00000");
  snprintf(name, nc, "Test Game");
  return 1;
}

static vault_t g_v = {.stream_key = "test-key-not-real", .client_id = "x"};
static pthread_mutex_t g_vm = PTHREAD_MUTEX_INITIALIZER;
void twitch_init(void) {}
vault_t *twitch_vault_lock(void) { pthread_mutex_lock(&g_vm); return &g_v; }
void twitch_vault_unlock(int save) { (void)save; pthread_mutex_unlock(&g_vm); }
int twitch_login_start(char *u, size_t uc, char *uri, size_t urc, char *m, size_t mc) {
  (void)u; (void)uc; (void)uri; (void)urc;
  snprintf(m, mc, "not on a PC");
  return -1;
}
void twitch_login_state(char *o, size_t c, char *u, size_t uc, char *uri, size_t urc) {
  (void)u; (void)uc; (void)uri; (void)urc;
  snprintf(o, c, "idle");
}
void twitch_logout(void) {}
int twitch_logged_in(void) { return 0; }
int twitch_helix(const char *m, const char *p, const char *b, char **r) { (void)m; (void)p; (void)b; *r = NULL; return 401; }
void twitch_keepalive(void) {}
void url_encode(const char *in, char *out, size_t cap) { snprintf(out, cap, "%s", in); }
int vault_save_secret(const char *path, const void *d, size_t n) { (void)path; (void)d; (void)n; return 0; }
int vault_load_secret(const char *path, void *d, size_t n) { (void)path; memset(d, 0, n); return -1; }

/* ---- simulated streamer ---- */
static int g_running, g_brb, g_auto = 1;
static time_t g_t0;
static pthread_mutex_t g_sm = PTHREAD_MUTEX_INITIALIZER;
static struct { scene_clip_t *clip; int audio; char id[24]; } g_slot[STREAMER_SLOTS];

int streamer_start(const streamer_cfg_t *c) {
  if (g_running) return -1;
  printf("[sim] stream start: %d destination(s)\n", c->n_out);
  g_running = 1;
  g_t0 = time(NULL);
  return 0;
}
void streamer_stop(const char *why) {
  if (g_running) printf("[sim] stream stop: %s\n", why);
  g_running = 0;
}
void streamer_status(streamer_status_t *s) {
  memset(s, 0, sizeof *s);
  s->running = g_running;
  if (!g_running) return;
  s->connected = s->tls = 1;
  s->uptime_s = time(NULL) - g_t0;
  s->fps = 59.9;
  s->kbps = g_brb ? 900 : 6100;
  s->paused = g_brb;
  s->brb_manual = g_brb;
  s->brb_reason = g_brb ? 1 : 0;
  s->n_out = 1;
  snprintf(s->out[0].name, sizeof s->out[0].name, "twitch");
  s->out[0].connected = s->out[0].tls = 1;
  s->out[0].kbps = s->kbps;
  if (g_brb) {
    pthread_mutex_lock(&g_sm);
    snprintf(s->scene, sizeof s->scene, "%s", g_slot[STREAMER_SLOT_MANUAL].id);
    pthread_mutex_unlock(&g_sm);
  }
}
void streamer_set_brb(int on) {
  if (on != g_brb) printf("[sim] manual scene %s\n", on ? "ON" : "off (game)");
  g_brb = on;
}
void streamer_set_auto_brb(int on) { g_auto = on; }
void streamer_set_scene(int slot, scene_clip_t *clip, int audio, const char *id) {
  static const char *sn[] = {"manual", "away", "blocked"};
  static const char *an[] = {"silent", "game", "mic"};
  printf("[sim] slot %s <- %s (%s, %d frames)\n", sn[slot], id, an[audio], clip ? clip->frames : 120);
  pthread_mutex_lock(&g_sm);
  scene_clip_t *old = g_slot[slot].clip;
  g_slot[slot].clip = clip;
  g_slot[slot].audio = audio;
  snprintf(g_slot[slot].id, sizeof g_slot[slot].id, "%s", id);
  pthread_mutex_unlock(&g_sm);
  if (old) scene_clip_free(old);
  free(old);
}
void streamer_set_mic(int on) { (void)on; }
void streamer_set_mic_mute(int m) { (void)m; }
int streamer_mic_muted(void) { return 0; }
int streamer_mic_unavailable(void) { return 0; }
void streamer_set_mic_levels(float a, float b) { (void)a; (void)b; }
void streamer_set_duck_timing(int a, int h, int r, float v) { (void)a; (void)h; (void)r; (void)v; }
