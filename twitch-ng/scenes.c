/* scenes: custom full-screen scenes. See scenes.h. */
#include "scenes.h"

#include "scene_enc.h"
#include "stream_log.h"
#include "streamer.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define W 1920
#define H 1080
#define YUV_BYTES ((size_t)W * H * 3 / 2)
#define BG_MAX (4u << 20)
#define THUMB_MAX (64u << 10)
#define META_MAX (64u << 10)
#define CLIP_MAX (16u << 20)
#define NAME_MAX_LEN 40

static char g_dir[200];
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;

/* rules (under g_mtx) */
typedef struct {
  char away[8], blocked[8], start[8], end[8]; /* "brb", "s1".."s8"; start/end may be "" (none) */
  int start_min;                              /* 0 = until you switch back */
  int end_s;
} rules_t;
static rules_t g_rules = {"brb", "brb", "", "", 0, 15};

static char g_showing[8];    /* manual scene on screen ("" = game) */
static unsigned g_show_gen;  /* bumps on every manual switch */
static time_t g_start_until; /* timed start scene: back to the game then */
static unsigned g_start_gen;

/* ---------------- helpers ---------------- */

static int valid_id(const char *id) {
  return id && id[0] == 's' && id[1] >= '1' && id[1] <= '0' + SCENES_MAX && id[2] == 0;
}
static int valid_ref(const char *id, int allow_none) {
  return (allow_none && id && !id[0]) || (id && !strcmp(id, "brb")) || valid_id(id);
}

static void path_of(char *out, size_t cap, const char *id, const char *ext) {
  snprintf(out, cap, "%s/%s%s", g_dir, id, ext);
}

static int exists(const char *p) {
  struct stat st;
  return stat(p, &st) == 0;
}

static long file_size(const char *p) {
  FILE *f = fopen(p, "rb");
  if (!f) return -1;
  long n = -1;
  if (fseek(f, 0, SEEK_END) == 0) n = ftell(f);
  fclose(f);
  return n;
}

/* Whole file into memory (NUL-terminated), at most max bytes. */
static char *slurp(const char *p, size_t max, size_t *len) {
  long n = file_size(p);
  if (n < 0 || (size_t)n > max) return NULL;
  FILE *f = fopen(p, "rb");
  if (!f) return NULL;
  char *b = malloc((size_t)n + 1);
  if (b && fread(b, 1, (size_t)n, f) != (size_t)n) {
    free(b);
    b = NULL;
  }
  fclose(f);
  if (b) {
    b[n] = 0;
    if (len) *len = (size_t)n;
  }
  return b;
}

static int write_file(const char *p, const char *data, size_t len) {
  char tmp[260];
  snprintf(tmp, sizeof tmp, "%s.tmp", p);
  FILE *f = fopen(tmp, "wb");
  if (!f) return -1;
  int ok = fwrite(data, 1, len, f) == len;
  if (fclose(f) != 0) ok = 0;
  if (!ok || rename(tmp, p) != 0) {
    unlink(tmp);
    return -1;
  }
  return 0;
}

static int is_jpeg(const char *p) {
  FILE *f = fopen(p, "rb");
  if (!f) return 0;
  unsigned char b[3] = {0};
  size_t n = fread(b, 1, 3, f);
  fclose(f);
  return n == 3 && b[0] == 0xff && b[1] == 0xd8 && b[2] == 0xff;
}

static cJSON *load_meta(const char *id) {
  char p[260];
  path_of(p, sizeof p, id, ".json");
  char *s = slurp(p, META_MAX, NULL);
  cJSON *j = s ? cJSON_Parse(s) : NULL;
  free(s);
  return j;
}

static int audio_code(const char *a) {
  if (a && !strcmp(a, "game")) return SCENE_AUDIO_GAME;
  if (a && !strcmp(a, "mic")) return SCENE_AUDIO_MIC;
  return SCENE_AUDIO_SILENT;
}

/* Put scene `id` ("brb" or sN) into a streamer slot. Falls back to the
 * built-in clip if the scene is missing. Call with g_mtx held. */
static void apply_slot(int slot, const char *id) {
  if (valid_id(id)) {
    char p[260];
    path_of(p, sizeof p, id, ".scn");
    scene_clip_t *c = malloc(sizeof *c);
    cJSON *m = load_meta(id);
    if (c && m && scene_clip_load(c, p, CLIP_MAX) == 0) {
      cJSON *a = cJSON_GetObjectItem(m, "audio");
      streamer_set_scene(slot, c, audio_code(cJSON_IsString(a) ? a->valuestring : NULL), id);
      cJSON_Delete(m);
      return;
    }
    free(c);
    cJSON_Delete(m);
    slog("[scenes] %s can't be loaded; using the built-in clip\n", id);
  }
  streamer_set_scene(slot, NULL, SCENE_AUDIO_SILENT, "brb");
}

static void apply_rules_locked(void) {
  apply_slot(STREAMER_SLOT_AWAY, g_rules.away);
  apply_slot(STREAMER_SLOT_BLOCKED, g_rules.blocked);
}

static void save_rules_locked(void) {
  cJSON *j = cJSON_CreateObject();
  cJSON_AddStringToObject(j, "away", g_rules.away);
  cJSON_AddStringToObject(j, "blocked", g_rules.blocked);
  cJSON_AddStringToObject(j, "start", g_rules.start);
  cJSON_AddNumberToObject(j, "start_min", g_rules.start_min);
  cJSON_AddStringToObject(j, "end", g_rules.end);
  cJSON_AddNumberToObject(j, "end_s", g_rules.end_s);
  char *s = cJSON_Print(j);
  char p[260];
  snprintf(p, sizeof p, "%s/rules.json", g_dir);
  if (s) write_file(p, s, strlen(s));
  free(s);
  cJSON_Delete(j);
}

/* Read rules from a JSON object (rules.json or a request); 0 = all valid.
 * On a bad value nothing changes. A scene a rule names must exist (check_exist). */
static int read_rules(cJSON *j, int check_exist) {
  rules_t keep = g_rules;
  cJSON *x;
  const char *k[4] = {"away", "blocked", "start", "end"};
  char *dst[4] = {g_rules.away, g_rules.blocked, g_rules.start, g_rules.end};
  int bad = 0;
  for (int i = 0; i < 4; i++) {
    x = cJSON_GetObjectItem(j, k[i]);
    if (!x) continue;
    char p[260] = "";
    if (cJSON_IsString(x) && valid_id(x->valuestring)) path_of(p, sizeof p, x->valuestring, ".scn");
    if (cJSON_IsString(x) && valid_ref(x->valuestring, i >= 2) && (!check_exist || !p[0] || exists(p)))
      snprintf(dst[i], 8, "%s", x->valuestring);
    else bad = 1;
  }
  x = cJSON_GetObjectItem(j, "start_min");
  if (x) {
    if (cJSON_IsNumber(x) && x->valuedouble >= 0 && x->valuedouble <= 120) g_rules.start_min = (int)x->valuedouble;
    else bad = 1;
  }
  x = cJSON_GetObjectItem(j, "end_s");
  if (x) {
    if (cJSON_IsNumber(x) && x->valuedouble >= 3 && x->valuedouble <= 300) g_rules.end_s = (int)x->valuedouble;
    else bad = 1;
  }
  if (bad) g_rules = keep;
  return bad ? -1 : 0;
}

/* Manual switch: "" = game, "brb" or sN = that scene. Call with g_mtx held. */
static int show_locked(const char *id) {
  if (!valid_ref(id, 1)) return -1;
  if (valid_id(id)) {
    char p[260];
    path_of(p, sizeof p, id, ".scn");
    if (!exists(p)) return -1;
  }
  if (id[0]) apply_slot(STREAMER_SLOT_MANUAL, id);
  streamer_set_brb(id[0] != 0);
  snprintf(g_showing, sizeof g_showing, "%s", id);
  g_show_gen++;
  return 0;
}

/* ---------------- public ---------------- */

void scenes_init(const char *dir) {
  snprintf(g_dir, sizeof g_dir, "%s", dir);
  mkdir(g_dir, 0755);
  pthread_mutex_lock(&g_mtx);
  char p[260];
  snprintf(p, sizeof p, "%s/rules.json", g_dir);
  char *s = slurp(p, META_MAX, NULL);
  cJSON *j = s ? cJSON_Parse(s) : NULL;
  if (j) read_rules(j, 0); /* a missing scene falls back to the built-in clip */
  cJSON_Delete(j);
  free(s);
  apply_rules_locked();
  streamer_set_scene(STREAMER_SLOT_MANUAL, NULL, SCENE_AUDIO_SILENT, "brb");
  pthread_mutex_unlock(&g_mtx);
}

void scenes_show_brb(int on) {
  pthread_mutex_lock(&g_mtx);
  show_locked(on ? "brb" : "");
  g_start_until = 0;
  pthread_mutex_unlock(&g_mtx);
}

void scenes_status(cJSON *root) {
  cJSON *sc = cJSON_AddObjectToObject(root, "scenes");
  cJSON_AddNumberToObject(sc, "max", SCENES_MAX);
  pthread_mutex_lock(&g_mtx);
  cJSON *list = cJSON_AddArrayToObject(sc, "list");
  for (int i = 1; i <= SCENES_MAX; i++) {
    char id[4];
    snprintf(id, sizeof id, "s%d", i);
    cJSON *m = load_meta(id);
    if (!m) continue;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", id);
    cJSON *x = cJSON_GetObjectItem(m, "name");
    cJSON_AddStringToObject(o, "name", cJSON_IsString(x) ? x->valuestring : id);
    x = cJSON_GetObjectItem(m, "audio");
    cJSON_AddStringToObject(o, "audio", cJSON_IsString(x) ? x->valuestring : "silent");
    x = cJSON_GetObjectItem(m, "updated");
    cJSON_AddNumberToObject(o, "updated", cJSON_IsNumber(x) ? x->valuedouble : 0);
    x = cJSON_GetObjectItem(m, "key_kb");
    cJSON_AddNumberToObject(o, "key_kb", cJSON_IsNumber(x) ? x->valuedouble : 0);
    cJSON_AddItemToArray(list, o);
    cJSON_Delete(m);
  }
  cJSON *r = cJSON_AddObjectToObject(sc, "rules");
  cJSON_AddStringToObject(r, "away", g_rules.away);
  cJSON_AddStringToObject(r, "blocked", g_rules.blocked);
  cJSON_AddStringToObject(r, "start", g_rules.start);
  cJSON_AddNumberToObject(r, "start_min", g_rules.start_min);
  cJSON_AddStringToObject(r, "end", g_rules.end);
  cJSON_AddNumberToObject(r, "end_s", g_rules.end_s);
  cJSON_AddStringToObject(sc, "showing", g_showing);
  cJSON_AddNumberToObject(sc, "start_left_s",
                          g_start_until ? (double)(g_start_until > time(NULL) ? g_start_until - time(NULL) : 0) : -1);
  pthread_mutex_unlock(&g_mtx);
}

void scenes_stream_started(void) {
  pthread_mutex_lock(&g_mtx);
  g_start_until = 0;
  if (g_rules.start[0] && show_locked(g_rules.start) == 0) {
    slog("[scenes] stream start: showing %s%s\n", g_rules.start, g_rules.start_min ? " (timed)" : "");
    if (g_rules.start_min) {
      g_start_until = time(NULL) + 60L * g_rules.start_min;
      g_start_gen = g_show_gen;
    }
  }
  pthread_mutex_unlock(&g_mtx);
}

void scenes_stream_stopped(void) {
  pthread_mutex_lock(&g_mtx);
  g_start_until = 0;
  show_locked(""); /* the next stream starts on the game (or its start scene) */
  pthread_mutex_unlock(&g_mtx);
}

int scenes_stop_delay(void) {
  streamer_status_t s;
  streamer_status(&s);
  if (!s.running) return 0;
  pthread_mutex_lock(&g_mtx);
  int d = 0;
  g_start_until = 0;
  if (g_rules.end[0] && show_locked(g_rules.end) == 0) d = g_rules.end_s;
  pthread_mutex_unlock(&g_mtx);
  return d;
}

void scenes_tick(void) {
  pthread_mutex_lock(&g_mtx);
  if (g_start_until && time(NULL) >= g_start_until) {
    if (g_show_gen == g_start_gen) { /* still on the start scene: back to the game */
      show_locked("");
      slog("[scenes] start scene time is up: back to the game\n");
    }
    g_start_until = 0;
  }
  pthread_mutex_unlock(&g_mtx);
}

/* ---------------- HTTP ---------------- */

static char *msg(int ok, const char *m) {
  cJSON *j = cJSON_CreateObject();
  cJSON_AddBoolToObject(j, "ok", ok);
  cJSON_AddStringToObject(j, "message", m);
  char *s = cJSON_PrintUnformatted(j);
  cJSON_Delete(j);
  return s;
}

static void reply_file(http_resp_t *r, const char *p, size_t max) {
  size_t n = 0;
  char *b = slurp(p, max, &n);
  if (!b) {
    http_reply(r, 404, "text/plain", "not found");
    return;
  }
  r->status = 200;
  r->content_type = "image/jpeg";
  r->body = b;
  r->body_len = n;
}

/* POST /api/scenes/part?id=sN&kind=yuv|bg|thumb&off=N, raw bytes. Parts must
 * come in order: off is the size received so far (0 starts over). */
static void part(const http_req_t *q, http_resp_t *r) {
  char id[8], kind[8], offs[16];
  if (http_query(q, "id", id, sizeof id) || !valid_id(id) || http_query(q, "kind", kind, sizeof kind) ||
      http_query(q, "off", offs, sizeof offs)) {
    http_reply_json(r, 400, msg(0, "bad upload"));
    return;
  }
  size_t max = !strcmp(kind, "yuv") ? YUV_BYTES : !strcmp(kind, "bg") ? BG_MAX : !strcmp(kind, "thumb") ? THUMB_MAX : 0;
  long off = strtol(offs, NULL, 10);
  if (!max || off < 0 || (size_t)off + q->body_len > max || !q->body_len) {
    http_reply_json(r, 400, msg(0, "bad upload part"));
    return;
  }
  char p[260], ext[16];
  snprintf(ext, sizeof ext, ".%s.part", kind);
  path_of(p, sizeof p, id, ext);
  long have = off == 0 ? 0 : file_size(p);
  if (have != off) {
    http_reply_json(r, 409, msg(0, "upload out of order; start again"));
    return;
  }
  FILE *f = fopen(p, off == 0 ? "wb" : "ab");
  int ok = f && fwrite(q->body, 1, q->body_len, f) == q->body_len;
  if (f && fclose(f) != 0) ok = 0;
  http_reply_json(r, ok ? 200 : 500, msg(ok, ok ? "part saved" : "can't write the upload"));
}

/* POST /api/scenes/save {id, name, audio, layers, bg: "keep"|"new"|"none"} */
static void save(cJSON *b, http_resp_t *r) {
  cJSON *x = cJSON_GetObjectItem(b, "id");
  const char *id = cJSON_IsString(x) ? x->valuestring : NULL;
  if (!valid_id(id)) {
    http_reply_json(r, 400, msg(0, "bad scene id"));
    return;
  }
  x = cJSON_GetObjectItem(b, "name");
  char name[NAME_MAX_LEN + 1] = "";
  if (cJSON_IsString(x)) snprintf(name, sizeof name, "%s", x->valuestring);
  if (!name[0]) snprintf(name, sizeof name, "Scene %c", id[1]);
  x = cJSON_GetObjectItem(b, "audio");
  const char *audio = cJSON_IsString(x) ? x->valuestring : "silent";
  if (strcmp(audio, "silent") && strcmp(audio, "game") && strcmp(audio, "mic")) audio = "silent";
  cJSON *layers = cJSON_GetObjectItem(b, "layers");
  x = cJSON_GetObjectItem(b, "bg");
  const char *bg = cJSON_IsString(x) ? x->valuestring : "keep";

  char pyuv[260], pscn[260], pthumb[260], pthumbp[260], pbg[260], pbgp[260], pjson[260];
  path_of(pyuv, sizeof pyuv, id, ".yuv.part");
  path_of(pscn, sizeof pscn, id, ".scn");
  path_of(pthumb, sizeof pthumb, id, ".jpg");
  path_of(pthumbp, sizeof pthumbp, id, ".thumb.part");
  path_of(pbg, sizeof pbg, id, ".bg.jpg");
  path_of(pbgp, sizeof pbgp, id, ".bg.part");
  path_of(pjson, sizeof pjson, id, ".json");

  cJSON *old = load_meta(id);
  double key_kb = 0, qp = 0;
  if (old) {
    cJSON *k = cJSON_GetObjectItem(old, "key_kb"), *qq = cJSON_GetObjectItem(old, "qp");
    if (cJSON_IsNumber(k)) key_kb = k->valuedouble;
    if (cJSON_IsNumber(qq)) qp = qq->valuedouble;
  }
  cJSON_Delete(old);

  /* a new picture: encode it */
  if (file_size(pyuv) == (long)YUV_BYTES) {
    size_t n = 0;
    char *yuv = slurp(pyuv, YUV_BYTES, &n);
    scene_clip_t c;
    char err[128] = "";
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int rc = yuv && n == YUV_BYTES ? scene_enc_clip((const uint8_t *)yuv, W, H, 24, &c, err, sizeof err) : -1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    free(yuv);
    unlink(pyuv);
    if (rc < 0) {
      slog("[scenes] %s: encoding failed: %s\n", id, err);
      http_reply_json(r, 500, msg(0, "couldn't encode the picture"));
      return;
    }
    char tmp[270];
    snprintf(tmp, sizeof tmp, "%s.tmp", pscn);
    int ok = scene_clip_save(&c, tmp) == 0 && rename(tmp, pscn) == 0;
    key_kb = c.key_bytes / 1024.0;
    qp = c.qp;
    long ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L;
    slog("[scenes] %s encoded in %ld ms: keyframe %.0f KB at qp %d, clip %zu bytes\n", id, ms, key_kb, c.qp, c.size);
    scene_clip_free(&c);
    if (!ok) {
      unlink(tmp);
      http_reply_json(r, 500, msg(0, "couldn't save the scene"));
      return;
    }
  } else if (!exists(pscn)) {
    unlink(pyuv);
    http_reply_json(r, 400, msg(0, "the picture didn't upload; try again"));
    return;
  }

  if (exists(pthumbp)) {
    if (is_jpeg(pthumbp)) rename(pthumbp, pthumb);
    else unlink(pthumbp);
  }
  if (!strcmp(bg, "new")) {
    if (is_jpeg(pbgp)) rename(pbgp, pbg);
    else unlink(pbgp);
  } else if (!strcmp(bg, "none")) {
    unlink(pbg);
    unlink(pbgp);
  }

  cJSON *m = cJSON_CreateObject();
  cJSON_AddStringToObject(m, "name", name);
  cJSON_AddStringToObject(m, "audio", audio);
  cJSON_AddNumberToObject(m, "updated", (double)time(NULL));
  cJSON_AddNumberToObject(m, "key_kb", key_kb);
  cJSON_AddNumberToObject(m, "qp", qp);
  cJSON_AddBoolToObject(m, "has_bg", exists(pbg));
  if (layers) cJSON_AddItemReferenceToObject(m, "layers", layers);
  char *s = cJSON_PrintUnformatted(m);
  cJSON_Delete(m);
  int ok = s && strlen(s) <= META_MAX && write_file(pjson, s, strlen(s)) == 0;
  free(s);
  if (!ok) {
    http_reply_json(r, 500, msg(0, "couldn't save the scene (too many layers?)"));
    return;
  }
  /* a slot showing this scene picks up the new version */
  if (!strcmp(g_rules.away, id)) apply_slot(STREAMER_SLOT_AWAY, id);
  if (!strcmp(g_rules.blocked, id)) apply_slot(STREAMER_SLOT_BLOCKED, id);
  if (!strcmp(g_showing, id)) apply_slot(STREAMER_SLOT_MANUAL, id);
  slog("[scenes] %s saved (\"%s\", audio %s)\n", id, name, audio);

  cJSON *j = cJSON_CreateObject();
  cJSON_AddBoolToObject(j, "ok", 1);
  cJSON_AddStringToObject(j, "message", "Scene saved");
  cJSON_AddStringToObject(j, "id", id);
  cJSON_AddNumberToObject(j, "key_kb", key_kb);
  cJSON_AddNumberToObject(j, "qp", qp);
  http_reply_json(r, 200, cJSON_PrintUnformatted(j));
  cJSON_Delete(j);
}

static void del(const char *id, http_resp_t *r) {
  static const char *ext[] = {".json", ".scn", ".jpg", ".bg.jpg", ".yuv.part", ".thumb.part", ".bg.part"};
  char p[260];
  for (size_t i = 0; i < sizeof ext / sizeof *ext; i++) {
    path_of(p, sizeof p, id, ext[i]);
    unlink(p);
  }
  int changed = 0;
  char *refs[4] = {g_rules.away, g_rules.blocked, g_rules.start, g_rules.end};
  for (int i = 0; i < 4; i++)
    if (!strcmp(refs[i], id)) {
      snprintf(refs[i], 8, "%s", i < 2 ? "brb" : "");
      changed = 1;
    }
  if (changed) {
    save_rules_locked();
    apply_rules_locked();
  }
  if (!strcmp(g_showing, id)) show_locked("");
  slog("[scenes] %s deleted\n", id);
  http_reply_json(r, 200, msg(1, "Scene deleted"));
}

int scenes_handle(const http_req_t *q, http_resp_t *r) {
  if (strncmp(q->path, "/api/scenes", 11)) return 0;
  const char *sub = q->path + 11;
  int post = !strcmp(q->method, "POST");
  char id[8] = "";
  http_query(q, "id", id, sizeof id);

  if (post && !strcmp(sub, "/part")) { /* raw body: not JSON */
    pthread_mutex_lock(&g_mtx);
    part(q, r);
    pthread_mutex_unlock(&g_mtx);
    return 1;
  }
  if (!strcmp(sub, "/thumb") || !strcmp(sub, "/bg")) {
    if (!valid_id(id)) {
      http_reply(r, 404, "text/plain", "not found");
      return 1;
    }
    char p[260];
    pthread_mutex_lock(&g_mtx);
    path_of(p, sizeof p, id, !strcmp(sub, "/thumb") ? ".jpg" : ".bg.jpg");
    reply_file(r, p, !strcmp(sub, "/thumb") ? THUMB_MAX : BG_MAX);
    pthread_mutex_unlock(&g_mtx);
    return 1;
  }
  if (!strcmp(sub, "/get")) {
    pthread_mutex_lock(&g_mtx);
    cJSON *m = valid_id(id) ? load_meta(id) : NULL;
    pthread_mutex_unlock(&g_mtx);
    if (!m) {
      http_reply_json(r, 404, msg(0, "no such scene"));
      return 1;
    }
    cJSON_AddStringToObject(m, "id", id);
    http_reply_json(r, 200, cJSON_PrintUnformatted(m));
    cJSON_Delete(m);
    return 1;
  }
  if (!post) {
    http_reply_json(r, 404, msg(0, "not found"));
    return 1;
  }

  cJSON *b = q->body_len ? cJSON_Parse(q->body) : NULL;
  if (!b) {
    http_reply_json(r, 400, msg(0, "bad request"));
    return 1;
  }
  cJSON *x = cJSON_GetObjectItem(b, "id");
  const char *bid = cJSON_IsString(x) ? x->valuestring : NULL;
  pthread_mutex_lock(&g_mtx);
  if (!strcmp(sub, "/save")) {
    save(b, r);
  } else if (!strcmp(sub, "/delete")) {
    if (valid_id(bid)) del(bid, r);
    else http_reply_json(r, 400, msg(0, "bad scene id"));
  } else if (!strcmp(sub, "/show")) {
    if (bid && show_locked(bid) == 0) {
      g_start_until = 0;
      http_reply_json(r, 200, msg(1, bid[0] ? "Scene on" : "Back to the game"));
    } else {
      http_reply_json(r, 400, msg(0, "no such scene"));
    }
  } else if (!strcmp(sub, "/rules")) {
    if (read_rules(b, 1) == 0) {
      save_rules_locked();
      apply_rules_locked();
      http_reply_json(r, 200, msg(1, "Saved"));
    } else {
      http_reply_json(r, 400, msg(0, "bad rule"));
    }
  } else {
    http_reply_json(r, 404, msg(0, "not found"));
  }
  pthread_mutex_unlock(&g_mtx);
  cJSON_Delete(b);
  return 1;
}
