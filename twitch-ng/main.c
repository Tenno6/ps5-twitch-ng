/* twitch-ng: PS5 Twitch streaming daemon (phase 7).
 *
 * Load once after the jailbreak; it keeps running and serves a control page
 * on http://<ps5>:8098 (home network only):
 *   - start / stop the stream, see its health
 *   - stream key, quality, ingest (secrets kept in the encrypted vault)
 *   - Twitch login (device code), title + category, auto category from the
 *     running game, chat (read in the browser; send through the PS5) and
 *     moderation tools.
 * Files: /data/twitch-ng/settings.json, vault.bin, daemon.log.
 */

#include "cJSON.h"
#include "game_detect.h"
#include "http_server.h"
#include "net_resolve.h"
#include "scenes.h"
#include "https.h"
#include "stream_log.h"
#include "streamer.h"
#include "twitch_api.h"
#include "web_index.h"

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef DIR
#define DIR "/data/twitch-ng"
#endif
#define SETTINGS DIR "/settings.json"
#define OLD_CONFIG DIR "/config.ini"
#define YT_KEY_FILE DIR "/youtube.bin" /* YouTube stream key, encrypted like vault.bin */
#define YT_INGEST_RTMPS "rtmps://a.rtmps.youtube.com:443/live2"
#define PORT 8098
#ifdef NO_PREVIEW
#define VERSION "7.3-faac-nopreview"
#else
#define VERSION "7.3-faac"
#endif

/* ---------------- settings ---------------- */

static pthread_mutex_t g_smtx = PTHREAD_MUTEX_INITIALIZER;
static struct {
  char ingest[256];
  long bitrate_kbps;
  int auto_category;
  int test_mode; /* Twitch bandwidth test: nothing shows on the channel */
  int auto_brb;  /* "Be right back" whenever the game isn't in front */
  int twitch_on;  /* destinations: one encode goes to each that is on */
  int youtube_on;
  char yt_ingest[256];
  char stream_dns[16]; /* optional DNS server for the stream servers (YouTube is blocked in DNS on Y2JB setups) */
  int mic_on;          /* include the PS5's mic mix (needs its "Include Your Mic's Audio" clip setting) */
  double duck_db;      /* game gain while talking, dB (0 = no ducking) */
  double mic_gain_db;  /* mic level, dB */
  int attack_ms, hold_ms, release_ms; /* ducking: fade down, hold after talking, fade back up */
  double voice_min_db; /* sensitivity: quietest level that counts as talking */
} g_set = {"rtmps://ingest.global-contribute.live-video.net/app", 6000, 1, 0, 1, 1, 0, YT_INGEST_RTMPS, "", 0, -12, 8,
           20, 300, 500, -60};

/* Read one bounded number from a settings object (settings.json or a request). */
static void num_setting(cJSON *o, const char *name, double lo, double hi, double *dst) {
  cJSON *x = cJSON_GetObjectItem(o, name);
  if (cJSON_IsNumber(x) && x->valuedouble >= lo && x->valuedouble <= hi) *dst = x->valuedouble;
}
static void int_setting(cJSON *o, const char *name, int lo, int hi, int *dst) {
  double v = *dst;
  num_setting(o, name, lo, hi, &v);
  *dst = (int)v;
}
static void duck_settings(cJSON *o) {
  int_setting(o, "attack_ms", 5, 200, &g_set.attack_ms);
  int_setting(o, "hold_ms", 0, 2000, &g_set.hold_ms);
  int_setting(o, "release_ms", 100, 3000, &g_set.release_ms);
  num_setting(o, "voice_min_db", -75, -30, &g_set.voice_min_db);
}

static volatile int g_yt_key_set; /* youtube.bin holds a key */
static volatile time_t g_ending_until; /* showing the end scene; the stream stops then */

static void settings_save_locked(void) {
  cJSON *j = cJSON_CreateObject();
  cJSON_AddStringToObject(j, "ingest", g_set.ingest);
  cJSON_AddNumberToObject(j, "bitrate_kbps", (double)g_set.bitrate_kbps);
  cJSON_AddBoolToObject(j, "auto_category", g_set.auto_category);
  cJSON_AddBoolToObject(j, "test_mode", g_set.test_mode);
  cJSON_AddBoolToObject(j, "auto_brb", g_set.auto_brb);
  cJSON_AddBoolToObject(j, "twitch_on", g_set.twitch_on);
  cJSON_AddBoolToObject(j, "youtube_on", g_set.youtube_on);
  cJSON_AddStringToObject(j, "yt_ingest", g_set.yt_ingest);
  cJSON_AddStringToObject(j, "stream_dns", g_set.stream_dns);
  cJSON_AddBoolToObject(j, "mic_on", g_set.mic_on);
  cJSON_AddNumberToObject(j, "duck_db", g_set.duck_db);
  cJSON_AddNumberToObject(j, "mic_gain_db", g_set.mic_gain_db);
  cJSON_AddNumberToObject(j, "attack_ms", g_set.attack_ms);
  cJSON_AddNumberToObject(j, "hold_ms", g_set.hold_ms);
  cJSON_AddNumberToObject(j, "release_ms", g_set.release_ms);
  cJSON_AddNumberToObject(j, "voice_min_db", g_set.voice_min_db);
  char *s = cJSON_Print(j);
  FILE *f = fopen(SETTINGS ".tmp", "w");
  if (f && s) {
    fputs(s, f);
    fclose(f);
    rename(SETTINGS ".tmp", SETTINGS);
  } else if (f) {
    fclose(f);
  }
  free(s);
  cJSON_Delete(j);
}

static void settings_load(void) {
  FILE *f = fopen(SETTINGS, "r");
  if (!f) return;
  char buf[4096];
  size_t n = fread(buf, 1, sizeof buf - 1, f);
  fclose(f);
  buf[n] = 0;
  cJSON *j = cJSON_Parse(buf);
  if (!j) return;
  cJSON *x;
  if (cJSON_IsString(x = cJSON_GetObjectItem(j, "ingest"))) snprintf(g_set.ingest, sizeof g_set.ingest, "%s", x->valuestring);
  if (cJSON_IsNumber(x = cJSON_GetObjectItem(j, "bitrate_kbps"))) g_set.bitrate_kbps = (long)x->valuedouble;
  if (cJSON_IsBool(x = cJSON_GetObjectItem(j, "auto_category"))) g_set.auto_category = cJSON_IsTrue(x);
  if (cJSON_IsBool(x = cJSON_GetObjectItem(j, "test_mode"))) g_set.test_mode = cJSON_IsTrue(x);
  if (cJSON_IsBool(x = cJSON_GetObjectItem(j, "auto_brb"))) g_set.auto_brb = cJSON_IsTrue(x);
  if (cJSON_IsBool(x = cJSON_GetObjectItem(j, "twitch_on"))) g_set.twitch_on = cJSON_IsTrue(x);
  if (cJSON_IsBool(x = cJSON_GetObjectItem(j, "youtube_on"))) g_set.youtube_on = cJSON_IsTrue(x);
  if (cJSON_IsString(x = cJSON_GetObjectItem(j, "yt_ingest"))) snprintf(g_set.yt_ingest, sizeof g_set.yt_ingest, "%s", x->valuestring);
  if (cJSON_IsString(x = cJSON_GetObjectItem(j, "stream_dns")) && net_set_dns_fallback(x->valuestring) == 0)
    snprintf(g_set.stream_dns, sizeof g_set.stream_dns, "%s", x->valuestring);
  if (cJSON_IsBool(x = cJSON_GetObjectItem(j, "mic_on"))) g_set.mic_on = cJSON_IsTrue(x);
  if (cJSON_IsNumber(x = cJSON_GetObjectItem(j, "duck_db")) && x->valuedouble <= 0 && x->valuedouble >= -30)
    g_set.duck_db = x->valuedouble;
  if (cJSON_IsNumber(x = cJSON_GetObjectItem(j, "mic_gain_db")) && x->valuedouble >= -10 && x->valuedouble <= 20)
    g_set.mic_gain_db = x->valuedouble;
  duck_settings(j);
  cJSON_Delete(j);
}

/* The YouTube key lives in its own encrypted file (vault.bin keeps its layout). */
static int yt_key_load(char *key, size_t cap) {
  char buf[128];
  int ok = vault_load_secret(YT_KEY_FILE, buf, sizeof buf) == 0 && buf[0];
  buf[sizeof buf - 1] = 0;
  snprintf(key, cap, "%s", ok ? buf : "");
  memset(buf, 0, sizeof buf);
  return ok ? 0 : -1;
}

static int yt_key_save(const char *key) {
  if (!key[0]) {
    unlink(YT_KEY_FILE);
    g_yt_key_set = 0;
    return 0;
  }
  char buf[128];
  memset(buf, 0, sizeof buf);
  snprintf(buf, sizeof buf, "%s", key);
  int rc = vault_save_secret(YT_KEY_FILE, buf, sizeof buf);
  memset(buf, 0, sizeof buf);
  if (rc == 0) g_yt_key_set = 1;
  return rc;
}

/* One-time import of the stream key from the phase 4-6 config.ini, then
 * strip the key from that file. */
static void import_old_key(void) {
  FILE *f = fopen(OLD_CONFIG, "r");
  if (!f) return;
  char line[512], key[160] = "";
  while (fgets(line, sizeof line, f)) {
    if (!strncmp(line, "key=", 4)) {
      snprintf(key, sizeof key, "%s", line + 4);
      key[strcspn(key, "\r\n?")] = 0;
    }
  }
  fclose(f);
  memset(line, 0, sizeof line);
  vault_t *v = twitch_vault_lock();
  int imported = 0;
  if (!v->stream_key[0] && key[0] && strcmp(key, "ps5")) {
    snprintf(v->stream_key, sizeof v->stream_key, "%s", key);
    imported = 1;
  }
  twitch_vault_unlock(imported);
  memset(key, 0, sizeof key);
  if (imported) slog("[setup] stream key moved from config.ini into the encrypted vault\n");
  unlink(OLD_CONFIG);
}

/* ---------------- game watcher / auto category ---------------- */

static pthread_mutex_t g_gmtx = PTHREAD_MUTEX_INITIALIZER;
static char g_game_tid[16], g_game_name[256], g_cat_status[256] = "";

static int find_category(const char *name, char *id, size_t icap, char *cname, size_t ccap) {
  char enc[600], path[700], *resp = NULL;
  url_encode(name, enc, sizeof enc);
  snprintf(path, sizeof path, "/games?name=%s", enc);
  int st = twitch_helix("GET", path, NULL, &resp);
  int found = 0;
  for (int pass = 0; pass < 2 && !found; pass++) {
    if (pass == 1) {
      free(resp);
      resp = NULL;
      snprintf(path, sizeof path, "/search/categories?first=1&query=%s", enc);
      st = twitch_helix("GET", path, NULL, &resp);
    }
    if (st == 200 && resp) {
      cJSON *j = cJSON_Parse(resp);
      cJSON *d = j ? cJSON_GetArrayItem(cJSON_GetObjectItem(j, "data"), 0) : NULL;
      cJSON *i = d ? cJSON_GetObjectItem(d, "id") : NULL, *n = d ? cJSON_GetObjectItem(d, "name") : NULL;
      if (cJSON_IsString(i) && cJSON_IsString(n)) {
        snprintf(id, icap, "%s", i->valuestring);
        snprintf(cname, ccap, "%s", n->valuestring);
        found = 1;
      }
      cJSON_Delete(j);
    }
  }
  free(resp);
  return found ? 0 : -1;
}

static void set_category_for(const char *game) {
  char id[32], cname[256], uid[32], path[128], body[96], *resp = NULL;
  if (find_category(game, id, sizeof id, cname, sizeof cname) != 0) {
    pthread_mutex_lock(&g_gmtx);
    snprintf(g_cat_status, sizeof g_cat_status, "no Twitch category found for \"%s\"", game);
    pthread_mutex_unlock(&g_gmtx);
    slog("[category] none found for %s\n", game);
    return;
  }
  vault_t *v = twitch_vault_lock();
  snprintf(uid, sizeof uid, "%s", v->user_id);
  twitch_vault_unlock(0);
  snprintf(path, sizeof path, "/channels?broadcaster_id=%s", uid);
  snprintf(body, sizeof body, "{\"game_id\":\"%s\"}", id);
  int st = twitch_helix("PATCH", path, body, &resp);
  free(resp);
  pthread_mutex_lock(&g_gmtx);
  if (st == 204) snprintf(g_cat_status, sizeof g_cat_status, "category set to %s", cname);
  else snprintf(g_cat_status, sizeof g_cat_status, "could not set category (%d)", st);
  pthread_mutex_unlock(&g_gmtx);
  slog("[category] %s -> %s (%d)\n", game, cname, st);
}

static void *watcher(void *arg) {
  (void)arg;
  char tid[16], name[256], last_set[256] = "";
  long next_keepalive = 0;
  while (1) {
    int found = game_detect(tid, sizeof tid, name, sizeof name);
    pthread_mutex_lock(&g_gmtx);
    int changed = found && strcmp(name, g_game_name) != 0;
    snprintf(g_game_tid, sizeof g_game_tid, "%s", found ? tid : "");
    if (found) snprintf(g_game_name, sizeof g_game_name, "%s", name);
    else g_game_name[0] = 0;
    pthread_mutex_unlock(&g_gmtx);
    if (changed) slog("[game] now playing %s (%s)\n", name, tid);

    pthread_mutex_lock(&g_smtx);
    int autocat = g_set.auto_category;
    pthread_mutex_unlock(&g_smtx);
    if (found && autocat && twitch_logged_in() && strcmp(name, last_set) != 0) {
      set_category_for(name);
      snprintf(last_set, sizeof last_set, "%s", name);
    }

    scenes_tick();

    if (time(NULL) >= next_keepalive) { /* Twitch requires hourly validation */
      twitch_keepalive();
      next_keepalive = time(NULL) + 3600;
    }
    sleep(5);
  }
  return NULL;
}

/* ---------------- HTTP API ---------------- */

static char *json_status(void) {
  streamer_status_t s;
  streamer_status(&s);
  cJSON *j = cJSON_CreateObject();
  cJSON *st = cJSON_AddObjectToObject(j, "stream");
  cJSON_AddBoolToObject(st, "running", s.running);
  cJSON_AddBoolToObject(st, "connected", s.connected);
  cJSON_AddBoolToObject(st, "tls", s.tls);
  cJSON_AddBoolToObject(st, "paused", s.paused);
  cJSON_AddBoolToObject(st, "brb_manual", s.brb_manual);
  cJSON_AddBoolToObject(st, "mic_live", s.mic_live);
  cJSON_AddBoolToObject(st, "mic_muted", streamer_mic_muted());
  cJSON_AddBoolToObject(st, "mic_unavailable", streamer_mic_unavailable());
  cJSON_AddBoolToObject(st, "mic_ducking", s.mic_ducking);
  cJSON_AddBoolToObject(st, "voice", s.voice);
  cJSON_AddNumberToObject(st, "mic_db", s.mic_db);
  cJSON_AddNumberToObject(st, "duck_now_db", s.duck_now_db);
  cJSON_AddBoolToObject(st, "mix_fallback", s.mix_fallback);
  cJSON_AddNumberToObject(st, "mix_cancel_db", s.mix_cancel_db);
  cJSON_AddNumberToObject(st, "mix_offset", s.mix_offset);
  cJSON_AddNumberToObject(st, "mix_lag", s.mix_lag);
  cJSON_AddNumberToObject(st, "mic_threshold_db", s.mic_threshold_db);
  cJSON_AddNumberToObject(st, "brb_reason", s.brb_reason);
  cJSON_AddStringToObject(st, "scene", s.scene);
  cJSON_AddNumberToObject(st, "ending_s", g_ending_until ? (double)(g_ending_until > time(NULL) ? g_ending_until - time(NULL) : 0) : -1);
  cJSON_AddNumberToObject(st, "uptime_s", (double)s.uptime_s);
  cJSON_AddNumberToObject(st, "fps", s.fps);
  cJSON_AddNumberToObject(st, "kbps", s.kbps);
  cJSON_AddNumberToObject(st, "reconnects", (double)s.reconnects);
  cJSON_AddNumberToObject(st, "video_dropped", (double)s.video_dropped);
  cJSON_AddNumberToObject(st, "queue_ms", (double)s.queue_ms);
  cJSON_AddNumberToObject(st, "pauses", (double)s.pauses);
  cJSON_AddNumberToObject(st, "audio_errors", (double)s.audio_errors);
  cJSON_AddStringToObject(st, "last_error", s.last_error);
  cJSON *outs = cJSON_AddArrayToObject(st, "outputs");
  for (int i = 0; i < s.n_out; i++) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "name", s.out[i].name);
    cJSON_AddBoolToObject(o, "connected", s.out[i].connected);
    cJSON_AddBoolToObject(o, "tls", s.out[i].tls);
    cJSON_AddNumberToObject(o, "kbps", s.out[i].kbps);
    cJSON_AddNumberToObject(o, "reconnects", (double)s.out[i].reconnects);
    cJSON_AddNumberToObject(o, "video_dropped", (double)s.out[i].video_dropped);
    cJSON_AddNumberToObject(o, "queue_ms", (double)s.out[i].queue_ms);
    cJSON_AddStringToObject(o, "last_error", s.out[i].last_error);
    cJSON_AddItemToArray(outs, o);
  }

  pthread_mutex_lock(&g_gmtx);
  cJSON *g = cJSON_AddObjectToObject(j, "game");
  cJSON_AddStringToObject(g, "title_id", g_game_tid);
  cJSON_AddStringToObject(g, "name", g_game_name);
  cJSON_AddStringToObject(g, "category_status", g_cat_status);
  pthread_mutex_unlock(&g_gmtx);

  vault_t *v = twitch_vault_lock();
  cJSON *t = cJSON_AddObjectToObject(j, "twitch");
  cJSON_AddBoolToObject(t, "key_set", v->stream_key[0] != 0);
  cJSON_AddBoolToObject(t, "client_id_set", v->client_id[0] != 0);
  cJSON_AddBoolToObject(t, "logged_in", v->refresh_token[0] && v->user_id[0]);
  cJSON_AddStringToObject(t, "login", v->login);
  cJSON_AddStringToObject(t, "display_name", v->display_name);
  cJSON_AddStringToObject(t, "user_id", v->user_id);
  twitch_vault_unlock(0);
  cJSON *yt = cJSON_AddObjectToObject(j, "youtube");
  cJSON_AddBoolToObject(yt, "key_set", g_yt_key_set);

  pthread_mutex_lock(&g_smtx);
  cJSON *se = cJSON_AddObjectToObject(j, "settings");
  cJSON_AddStringToObject(se, "ingest", g_set.ingest);
  cJSON_AddNumberToObject(se, "bitrate_kbps", (double)g_set.bitrate_kbps);
  cJSON_AddBoolToObject(se, "auto_category", g_set.auto_category);
  cJSON_AddBoolToObject(se, "test_mode", g_set.test_mode);
  cJSON_AddBoolToObject(se, "auto_brb", g_set.auto_brb);
  cJSON_AddBoolToObject(se, "twitch_on", g_set.twitch_on);
  cJSON_AddBoolToObject(se, "youtube_on", g_set.youtube_on);
  cJSON_AddStringToObject(se, "yt_ingest", g_set.yt_ingest);
  cJSON_AddStringToObject(se, "stream_dns", g_set.stream_dns);
  cJSON_AddBoolToObject(se, "mic_on", g_set.mic_on);
  cJSON_AddNumberToObject(se, "duck_db", g_set.duck_db);
  cJSON_AddNumberToObject(se, "mic_gain_db", g_set.mic_gain_db);
  cJSON_AddNumberToObject(se, "attack_ms", g_set.attack_ms);
  cJSON_AddNumberToObject(se, "hold_ms", g_set.hold_ms);
  cJSON_AddNumberToObject(se, "release_ms", g_set.release_ms);
  cJSON_AddNumberToObject(se, "voice_min_db", g_set.voice_min_db);
  pthread_mutex_unlock(&g_smtx);
  scenes_status(j);
  cJSON_AddStringToObject(j, "version", VERSION);
  char *out = cJSON_PrintUnformatted(j);
  cJSON_Delete(j);
  return out;
}

static char *msg_json(int ok, const char *msg) {
  cJSON *j = cJSON_CreateObject();
  cJSON_AddBoolToObject(j, "ok", ok);
  cJSON_AddStringToObject(j, "message", msg ? msg : "");
  char *s = cJSON_PrintUnformatted(j);
  cJSON_Delete(j);
  return s;
}

/* Pass a Helix response through: 2xx with body -> body; 204 -> {"ok":true}. */
static void reply_helix(http_resp_t *r, int st, char *resp) {
  if (st == 204 || (st >= 200 && st < 300 && (!resp || !resp[0]))) {
    free(resp);
    http_reply_json(r, 200, msg_json(1, "done"));
  } else if (st >= 200 && st < 300) {
    http_reply_json(r, 200, resp);
  } else {
    char m[300];
    cJSON *j = resp ? cJSON_Parse(resp) : NULL;
    cJSON *msg = j ? cJSON_GetObjectItem(j, "message") : NULL;
    snprintf(m, sizeof m, "Twitch said %d%s%s", st, cJSON_IsString(msg) ? ": " : "",
             cJSON_IsString(msg) ? msg->valuestring : "");
    cJSON_Delete(j);
    free(resp);
    http_reply_json(r, st == 401 ? 401 : 502, msg_json(0, st == 401 ? "log in to Twitch first" : m));
  }
}

static int uid(char *out, size_t cap) {
  vault_t *v = twitch_vault_lock();
  snprintf(out, cap, "%s", v->user_id);
  twitch_vault_unlock(0);
  return out[0] ? 0 : -1;
}

/* Look up a user id from a login name. */
static int user_id_for(const char *login, char *out, size_t cap) {
  char enc[200], path[260], *resp = NULL;
  url_encode(login, enc, sizeof enc);
  snprintf(path, sizeof path, "/users?login=%s", enc);
  int st = twitch_helix("GET", path, NULL, &resp);
  int ok = -1;
  if (st == 200 && resp) {
    cJSON *j = cJSON_Parse(resp);
    cJSON *d = j ? cJSON_GetArrayItem(cJSON_GetObjectItem(j, "data"), 0) : NULL;
    cJSON *i = d ? cJSON_GetObjectItem(d, "id") : NULL;
    if (cJSON_IsString(i)) {
      snprintf(out, cap, "%s", i->valuestring);
      ok = 0;
    }
    cJSON_Delete(j);
  }
  free(resp);
  return ok;
}

static const char *jget(cJSON *j, const char *k) {
  cJSON *x = cJSON_GetObjectItem(j, k);
  return cJSON_IsString(x) ? x->valuestring : NULL;
}

static void boot_mark(const char *step); /* below main()'s helpers */

static void *quit_later(void *arg) {
  (void)arg;
  sleep(1); /* let the reply go out */
  slog("[http] exiting\n");
  log_sync();
  boot_mark("quit: exiting");
  log_close();
  exit(0);
  return NULL;
}

/* Ending with an end scene: the stream stops after it has been up a while.
 * Another stop press (or a new stream) cancels the wait. */
static unsigned g_end_gen;

static void *end_later(void *arg) {
  unsigned gen = (unsigned)(uintptr_t)arg;
  while (time(NULL) < g_ending_until && g_end_gen == gen) sleep(1);
  if (g_end_gen != gen) return NULL;
  g_ending_until = 0;
  streamer_stop("stopped after the end scene");
  scenes_stream_stopped();
  notify("Stream stopped");
  return NULL;
}

static void handle(const http_req_t *q, http_resp_t *r) {
  if (scenes_handle(q, r)) return; /* scene uploads are raw bytes, not JSON */
  int post = !strcmp(q->method, "POST");
  cJSON *body = post && q->body_len ? cJSON_Parse(q->body) : NULL;
  char me[32], path[700], *resp = NULL;

  if (!strcmp(q->path, "/") || !strcmp(q->path, "/index.html")) {
    http_reply(r, 200, "text/html; charset=utf-8", WEB_INDEX_HTML);
  } else if (!strcmp(q->path, "/api/status")) {
    http_reply_json(r, 200, json_status());

  } else if (post && !strcmp(q->path, "/api/stream/start")) {
    streamer_cfg_t c;
    memset(&c, 0, sizeof c);
    pthread_mutex_lock(&g_smtx);
    c.bitrate_kbps = g_set.bitrate_kbps;
    int test = g_set.test_mode, tw = g_set.twitch_on, yt = g_set.youtube_on;
    char tw_url[256], yt_url[256];
    snprintf(tw_url, sizeof tw_url, "%s", g_set.ingest);
    snprintf(yt_url, sizeof yt_url, "%s", g_set.yt_ingest);
    pthread_mutex_unlock(&g_smtx);
    const char *err = NULL;
    if (!tw && !yt) err = "turn on Twitch or YouTube on the Setup tab first";
    if (!err && tw) {
      streamer_dest_t *d = &c.out[c.n_out];
      vault_t *v = twitch_vault_lock();
      if (!v->stream_key[0]) err = "save your Twitch stream key first";
      else snprintf(d->key, sizeof d->key, "%s%s", v->stream_key, test ? "?bandwidthtest=true" : "");
      twitch_vault_unlock(0);
      snprintf(d->name, sizeof d->name, "twitch");
      snprintf(d->url, sizeof d->url, "%s", tw_url);
      c.n_out++;
    }
    if (!err && yt) {
      streamer_dest_t *d = &c.out[c.n_out];
      if (yt_key_load(d->key, sizeof d->key) != 0) err = "save your YouTube stream key first";
      snprintf(d->name, sizeof d->name, "youtube");
      snprintf(d->url, sizeof d->url, "%s", yt_url);
      c.n_out++;
    }
    char where[64], m[120];
    snprintf(where, sizeof where, "%s%s%s", tw ? "Twitch" : "", tw && yt ? " + " : "", yt ? "YouTube" : "");
    if (err) http_reply_json(r, 400, msg_json(0, err));
    else if (streamer_start(&c) != 0) http_reply_json(r, 409, msg_json(0, "already streaming"));
    else {
      g_end_gen++;
      g_ending_until = 0;
      scenes_stream_started();
      if (tw && test) snprintf(m, sizeof m, "%s started (Twitch as a test stream)", where);
      else snprintf(m, sizeof m, "Streaming to %s", where);
      notify("%s", m);
      http_reply_json(r, 200, msg_json(1, tw && test ? "starting (Twitch test stream)" : "going live"));
    }
    memset(&c, 0, sizeof c);
  } else if (post && !strcmp(q->path, "/api/stream/stop")) {
    /* With an end scene: show it, stop when its time is up. Pressing stop
     * again (or {"now":true}) stops right away. */
    int now = cJSON_IsTrue(body ? cJSON_GetObjectItem(body, "now") : NULL) || g_ending_until;
    int d = now ? 0 : scenes_stop_delay();
    if (d > 0) {
      g_ending_until = time(NULL) + d;
      pthread_t t;
      if (pthread_create(&t, NULL, end_later, (void *)(uintptr_t)++g_end_gen) == 0) {
        pthread_detach(t);
        char m[80];
        snprintf(m, sizeof m, "Showing your end scene for %d s, then stopping", d);
        http_reply_json(r, 200, msg_json(1, m));
        goto out;
      }
    }
    g_end_gen++;
    g_ending_until = 0;
    streamer_stop("stopped from the control page");
    scenes_stream_stopped();
    notify("Stream stopped");
    http_reply_json(r, 200, msg_json(1, "stopped"));

  } else if (post && !strcmp(q->path, "/api/quit")) {
    /* For updates: stop any stream and exit so a new build can take the port. */
    streamer_stop("daemon exiting");
    http_reply_json(r, 200, msg_json(1, "exiting"));
    slog("[http] quit requested from %s\n", q->remote);
    pthread_t t;
    pthread_create(&t, NULL, quit_later, NULL);
  } else if (post && !strcmp(q->path, "/api/mic/mute")) {
    cJSON *m = body ? cJSON_GetObjectItem(body, "mute") : NULL;
    int v = cJSON_IsTrue(m);
    streamer_set_mic_mute(v);
    http_reply_json(r, 200, msg_json(1, v ? "Mic muted" : "Mic on"));
  } else if (post && !strcmp(q->path, "/api/brb")) {
    cJSON *on = body ? cJSON_GetObjectItem(body, "on") : NULL;
    int v = cJSON_IsTrue(on);
    scenes_show_brb(v);
    http_reply_json(r, 200, msg_json(1, v ? "Be right back is on" : "Back to the game"));
  } else if (post && !strcmp(q->path, "/api/settings")) {
    if (!body) { http_reply_json(r, 400, msg_json(0, "bad request")); goto out; }
    cJSON *x;
    pthread_mutex_lock(&g_smtx);
    if (cJSON_IsNumber(x = cJSON_GetObjectItem(body, "bitrate_kbps")) && x->valuedouble >= 1000 && x->valuedouble <= 8000)
      g_set.bitrate_kbps = (long)x->valuedouble;
    if (cJSON_IsString(x = cJSON_GetObjectItem(body, "ingest")) &&
        (!strncmp(x->valuestring, "rtmp://", 7) || !strncmp(x->valuestring, "rtmps://", 8)))
      snprintf(g_set.ingest, sizeof g_set.ingest, "%s", x->valuestring);
    if (cJSON_IsBool(x = cJSON_GetObjectItem(body, "auto_category"))) g_set.auto_category = cJSON_IsTrue(x);
    if (cJSON_IsBool(x = cJSON_GetObjectItem(body, "test_mode"))) g_set.test_mode = cJSON_IsTrue(x);
    if (cJSON_IsBool(x = cJSON_GetObjectItem(body, "auto_brb"))) g_set.auto_brb = cJSON_IsTrue(x);
    if (cJSON_IsBool(x = cJSON_GetObjectItem(body, "twitch_on"))) g_set.twitch_on = cJSON_IsTrue(x);
    if (cJSON_IsBool(x = cJSON_GetObjectItem(body, "youtube_on"))) g_set.youtube_on = cJSON_IsTrue(x);
    if (cJSON_IsString(x = cJSON_GetObjectItem(body, "yt_ingest")) &&
        (!strncmp(x->valuestring, "rtmp://", 7) || !strncmp(x->valuestring, "rtmps://", 8)))
      snprintf(g_set.yt_ingest, sizeof g_set.yt_ingest, "%s", x->valuestring);
    if (cJSON_IsString(x = cJSON_GetObjectItem(body, "stream_dns"))) {
      if (net_set_dns_fallback(x->valuestring) != 0) {
        pthread_mutex_unlock(&g_smtx);
        http_reply_json(r, 400, msg_json(0, "the DNS server must be an IPv4 address like 192.168.1.2, or empty"));
        goto out;
      }
      snprintf(g_set.stream_dns, sizeof g_set.stream_dns, "%s", x->valuestring);
    }
    if (cJSON_IsBool(x = cJSON_GetObjectItem(body, "mic_on"))) g_set.mic_on = cJSON_IsTrue(x);
    if (cJSON_IsNumber(x = cJSON_GetObjectItem(body, "duck_db")) && x->valuedouble <= 0 && x->valuedouble >= -30)
      g_set.duck_db = x->valuedouble;
    if (cJSON_IsNumber(x = cJSON_GetObjectItem(body, "mic_gain_db")) && x->valuedouble >= -10 && x->valuedouble <= 20)
      g_set.mic_gain_db = x->valuedouble;
    streamer_set_auto_brb(g_set.auto_brb);
    streamer_set_mic(g_set.mic_on);
    duck_settings(body);
    streamer_set_mic_levels((float)g_set.duck_db, (float)g_set.mic_gain_db);
    streamer_set_duck_timing(g_set.attack_ms, g_set.hold_ms, g_set.release_ms, (float)g_set.voice_min_db);
    settings_save_locked();
    pthread_mutex_unlock(&g_smtx);
    http_reply_json(r, 200, msg_json(1, "saved (quality changes apply to the next stream)"));
  } else if (post && !strcmp(q->path, "/api/streamkey")) {
    const char *k = body ? jget(body, "key") : NULL;
    if (!k || strlen(k) < 10 || strlen(k) > 120 || strchr(k, ' ')) {
      http_reply_json(r, 400, msg_json(0, "that doesn't look like a stream key"));
    } else {
      vault_t *v = twitch_vault_lock();
      snprintf(v->stream_key, sizeof v->stream_key, "%s", k);
      twitch_vault_unlock(1);
      http_reply_json(r, 200, msg_json(1, "stream key saved (encrypted)"));
    }
  } else if (post && !strcmp(q->path, "/api/youtube/streamkey")) {
    const char *k = body ? jget(body, "key") : NULL;
    if (k && !k[0]) {
      yt_key_save("");
      http_reply_json(r, 200, msg_json(1, "YouTube stream key removed"));
    } else if (!k || strlen(k) < 10 || strlen(k) > 120 || strchr(k, ' ')) {
      http_reply_json(r, 400, msg_json(0, "that doesn't look like a YouTube stream key"));
    } else if (yt_key_save(k) != 0) {
      http_reply_json(r, 500, msg_json(0, "could not save the key"));
    } else {
      http_reply_json(r, 200, msg_json(1, "YouTube stream key saved (encrypted)"));
    }
  } else if (post && !strcmp(q->path, "/api/twitch/client")) {
    const char *c = body ? jget(body, "client_id") : NULL;
    if (!c || strlen(c) < 10 || strlen(c) > 60) {
      http_reply_json(r, 400, msg_json(0, "that doesn't look like a client ID"));
    } else {
      vault_t *v = twitch_vault_lock();
      snprintf(v->client_id, sizeof v->client_id, "%s", c);
      twitch_vault_unlock(1);
      http_reply_json(r, 200, msg_json(1, "client ID saved"));
    }
  } else if (!strcmp(q->path, "/api/twitch/login")) {
    char state[160], code[32], uri[160], m[200] = "";
    if (post && twitch_login_start(code, sizeof code, uri, sizeof uri, m, sizeof m) != 0) {
      http_reply_json(r, 400, msg_json(0, m));
      goto out;
    }
    twitch_login_state(state, sizeof state, code, sizeof code, uri, sizeof uri);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "state", state);
    cJSON_AddStringToObject(j, "user_code", code);
    cJSON_AddStringToObject(j, "verification_uri", uri);
    http_reply_json(r, 200, cJSON_PrintUnformatted(j));
    cJSON_Delete(j);
  } else if (post && !strcmp(q->path, "/api/twitch/logout")) {
    twitch_logout();
    http_reply_json(r, 200, msg_json(1, "logged out"));

  } else if (!strncmp(q->path, "/api/", 5) && uid(me, sizeof me) != 0) {
    http_reply_json(r, 401, msg_json(0, "log in to Twitch first"));

  } else if (!strcmp(q->path, "/api/channel")) {
    snprintf(path, sizeof path, "/channels?broadcaster_id=%s", me);
    if (post) {
      cJSON *b = cJSON_CreateObject();
      const char *t = body ? jget(body, "title") : NULL, *g = body ? jget(body, "game_id") : NULL;
      if (t) cJSON_AddStringToObject(b, "title", t);
      if (g) cJSON_AddStringToObject(b, "game_id", g);
      char *s = cJSON_PrintUnformatted(b);
      cJSON_Delete(b);
      int st = twitch_helix("PATCH", path, s, &resp);
      free(s);
      reply_helix(r, st, resp);
    } else {
      reply_helix(r, twitch_helix("GET", path, NULL, &resp), resp);
    }
  } else if (!strcmp(q->path, "/api/categories")) {
    char qq[200], enc[600];
    http_query(q, "q", qq, sizeof qq);
    url_encode(qq, enc, sizeof enc);
    snprintf(path, sizeof path, "/search/categories?first=8&query=%s", enc);
    reply_helix(r, twitch_helix("GET", path, NULL, &resp), resp);
  } else if (!strcmp(q->path, "/api/live")) {
    snprintf(path, sizeof path, "/streams?user_id=%s", me);
    reply_helix(r, twitch_helix("GET", path, NULL, &resp), resp);
  } else if (post && !strcmp(q->path, "/api/chat/send")) {
    const char *m = body ? jget(body, "message") : NULL;
    if (!m || !m[0]) { http_reply_json(r, 400, msg_json(0, "empty message")); goto out; }
    cJSON *b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "broadcaster_id", me);
    cJSON_AddStringToObject(b, "sender_id", me);
    cJSON_AddStringToObject(b, "message", m);
    char *s = cJSON_PrintUnformatted(b);
    cJSON_Delete(b);
    reply_helix(r, twitch_helix("POST", "/chat/messages", s, &resp), resp);
    free(s);
  } else if (!strcmp(q->path, "/api/chat/settings")) {
    snprintf(path, sizeof path, "/chat/settings?broadcaster_id=%s&moderator_id=%s", me, me);
    if (post && body) {
      char *s = cJSON_PrintUnformatted(body);
      reply_helix(r, twitch_helix("PATCH", path, s, &resp), resp);
      free(s);
    } else {
      reply_helix(r, twitch_helix("GET", path, NULL, &resp), resp);
    }
  } else if (post && !strcmp(q->path, "/api/mod/delete")) {
    const char *mid = body ? jget(body, "message_id") : NULL;
    if (mid) snprintf(path, sizeof path, "/moderation/chat?broadcaster_id=%s&moderator_id=%s&message_id=%s", me, me, mid);
    else snprintf(path, sizeof path, "/moderation/chat?broadcaster_id=%s&moderator_id=%s", me, me);
    reply_helix(r, twitch_helix("DELETE", path, NULL, &resp), resp);
  } else if (post && !strcmp(q->path, "/api/mod/ban")) {
    const char *u = body ? jget(body, "user_id") : NULL, *why = body ? jget(body, "reason") : NULL;
    cJSON *dur = body ? cJSON_GetObjectItem(body, "duration") : NULL;
    if (!u) { http_reply_json(r, 400, msg_json(0, "user_id missing")); goto out; }
    cJSON *b = cJSON_CreateObject(), *d = cJSON_AddObjectToObject(b, "data");
    cJSON_AddStringToObject(d, "user_id", u);
    if (cJSON_IsNumber(dur) && dur->valuedouble > 0) cJSON_AddNumberToObject(d, "duration", dur->valuedouble);
    if (why) cJSON_AddStringToObject(d, "reason", why);
    char *s = cJSON_PrintUnformatted(b);
    cJSON_Delete(b);
    snprintf(path, sizeof path, "/moderation/bans?broadcaster_id=%s&moderator_id=%s", me, me);
    reply_helix(r, twitch_helix("POST", path, s, &resp), resp);
    free(s);
  } else if (post && !strcmp(q->path, "/api/mod/unban")) {
    const char *u = body ? jget(body, "user_id") : NULL, *login = body ? jget(body, "login") : NULL;
    char id[32] = "";
    if (u) snprintf(id, sizeof id, "%s", u);
    else if (login) user_id_for(login, id, sizeof id);
    if (!id[0]) { http_reply_json(r, 400, msg_json(0, "user not found")); goto out; }
    snprintf(path, sizeof path, "/moderation/bans?broadcaster_id=%s&moderator_id=%s&user_id=%s", me, me, id);
    reply_helix(r, twitch_helix("DELETE", path, NULL, &resp), resp);
  } else if (post && !strcmp(q->path, "/api/marker")) {
    const char *d = body ? jget(body, "description") : NULL;
    cJSON *b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "user_id", me);
    if (d && d[0]) cJSON_AddStringToObject(b, "description", d);
    char *s = cJSON_PrintUnformatted(b);
    cJSON_Delete(b);
    reply_helix(r, twitch_helix("POST", "/streams/markers", s, &resp), resp);
    free(s);
  } else if (post && (!strcmp(q->path, "/api/raid") || !strcmp(q->path, "/api/shoutout"))) {
    const char *login = body ? jget(body, "login") : NULL;
    char to[32];
    if (!login || user_id_for(login, to, sizeof to) != 0) {
      http_reply_json(r, 400, msg_json(0, "channel not found"));
      goto out;
    }
    if (!strcmp(q->path, "/api/raid"))
      snprintf(path, sizeof path, "/raids?from_broadcaster_id=%s&to_broadcaster_id=%s", me, to);
    else
      snprintf(path, sizeof path, "/chat/shoutouts?from_broadcaster_id=%s&to_broadcaster_id=%s&moderator_id=%s", me, to, me);
    reply_helix(r, twitch_helix("POST", path, NULL, &resp), resp);
  } else if (!strcmp(q->path, "/api/chatters")) {
    snprintf(path, sizeof path, "/chat/chatters?first=100&broadcaster_id=%s&moderator_id=%s", me, me);
    reply_helix(r, twitch_helix("GET", path, NULL, &resp), resp);
  }
out:
  cJSON_Delete(body);
}

/* Startup checkpoints in their own file (boot.log), written with plain
 * open/write/fsync so each line is on disk before the next step runs. Older
 * builds wipe daemon.log when they start; they never touch this file, so a
 * crash during startup still shows the last step reached. */
static void boot_mark(const char *step) {
  char line[160];
  int n = snprintf(line, sizeof line, "%ld v%s %s\n", (long)time(NULL), VERSION, step);
  int fd = open(DIR "/boot.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (fd < 0) return;
  if (n > 0) write(fd, line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
  fsync(fd);
  close(fd);
}

int main(void) {
  /* A peer that closes its connection (Twitch/YouTube ingest, a browser)
   * must become a write error the reconnect logic handles, not SIGPIPE,
   * which would kill the whole daemon. */
  mkdir(DIR, 0755);
  boot_mark("1 process started");
  signal(SIGPIPE, SIG_IGN);
  boot_mark("2 SIGPIPE ignored");
  log_open(DIR "/daemon.log");
  slog("twitch-ng v%s starting\n", VERSION);
  log_sync(); /* startup checkpoints go straight to disk, so a crash shows the last step */
  twitch_init();
  slog("[boot] secrets loaded\n");
  log_sync();
  boot_mark("3 secrets loaded");
  settings_load();
  streamer_set_auto_brb(g_set.auto_brb);
  streamer_set_mic(g_set.mic_on);
  streamer_set_mic_levels((float)g_set.duck_db, (float)g_set.mic_gain_db);
  streamer_set_duck_timing(g_set.attack_ms, g_set.hold_ms, g_set.release_ms, (float)g_set.voice_min_db);
  import_old_key();
  scenes_init(DIR "/scenes");
  slog("[boot] settings loaded\n");
  log_sync();
  boot_mark("4 settings loaded");
  {
    char k[128];
    g_yt_key_set = yt_key_load(k, sizeof k) == 0;
    memset(k, 0, sizeof k);
  }
  slog("[boot] YouTube key %s\n", g_yt_key_set ? "found" : "not set");
  log_sync();
  boot_mark("5 YouTube key checked");
  if (http_server_start(PORT, handle) != 0) {
    notify("twitch-ng: port %d busy (already running?)", PORT);
    log_close();
    return 1;
  }
  pthread_t w;
  pthread_create(&w, NULL, watcher, NULL);
  notify("Twitch control page: http://<PS5 IP>:%d", PORT);
  slog("[boot] started\n");
  log_sync();
  boot_mark("6 control page up, all started");
  while (1) sleep(60);
  return 0;
}
