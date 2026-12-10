/* PC stand-in for common/stream_avcap.c and focus.c: replays a capture-dump
 * folder (video.h264 + video.csv, audio.f32) in real time, so the real
 * common/streamer.c can be tested on a PC.
 * Audio profile 5 = the recording's audio (the game). Profile 0 = the PS5's
 * clip mix as measured on the console: game at x0.4, 256 samples late, plus a
 * "mic": a 1 kHz tone, on for 1 s, off for 1 s. Both feeds count on the same
 * timeline (ReadAudio info bytes 8-15, 5 units per sample). */
#include "focus.h"
#include "stream_avcap.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

volatile int g_fake_away; /* focus_game_in_front() returns 0 while set */
int focus_game_in_front(void) { return g_fake_away ? 0 : 1; }

static uint8_t *g_v;
static long g_vlen, *g_vsz, *g_voff;
static int g_nv;
static char *g_vkey;
static volatile int g_want_key;
static float *g_a;
static long g_na; /* stereo frames */
static uint32_t g_profile = 5;

struct stream_avcap {
  double t0;
  long vi;
  int a_on, a2_on, a_prof, a2_prof;
  long ai, a2i;
};

static double now_s(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}
static void sleep_until(double t) {
  double d = t - now_s();
  if (d > 0) usleep((useconds_t)(d * 1e6));
}

int fake_avcap_load(const char *dir) {
  char p[1024];
  snprintf(p, sizeof p, "%s/video.h264", dir);
  FILE *f = fopen(p, "rb");
  if (!f) return -1;
  fseek(f, 0, SEEK_END);
  g_vlen = ftell(f);
  fseek(f, 0, SEEK_SET);
  g_v = malloc(g_vlen);
  if (fread(g_v, 1, g_vlen, f) != (size_t)g_vlen) return -1;
  fclose(f);
  snprintf(p, sizeof p, "%s/video.csv", dir);
  f = fopen(p, "r");
  if (!f) return -1;
  g_vsz = calloc(200000, sizeof *g_vsz);
  g_voff = calloc(200000, sizeof *g_voff);
  char line[256];
  long off = 0;
  if (!fgets(line, sizeof line, f)) return -1;
  while (fgets(line, sizeof line, f) && g_nv < 200000) {
    long t, sz;
    unsigned long long pts;
    if (sscanf(line, "%ld,%llu,%ld", &t, &pts, &sz) == 3) {
      g_voff[g_nv] = off;
      g_vsz[g_nv++] = sz;
      off += sz;
    }
  }
  fclose(f);
  g_vkey = calloc(g_nv, 1);
  for (int i = 0; i < g_nv; i++)
    for (long k = 0; k + 4 < g_vsz[i]; k++) {
      const uint8_t *b = g_v + g_voff[i] + k;
      if (b[0] == 0 && b[1] == 0 && b[2] == 1 && (b[3] & 0x1f) == 5) { g_vkey[i] = 1; break; }
    }
  snprintf(p, sizeof p, "%s/audio.f32", dir);
  f = fopen(p, "rb");
  if (!f) return -1;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  g_a = malloc(n);
  if (fread(g_a, 1, n, f) != (size_t)n) return -1;
  fclose(f);
  g_na = n / 8;
  return 0;
}

int stream_avcap_global_init(void) { return 0; }
stream_avcap_t *stream_avcap_open(const stream_avcap_cfg_t *cfg) {
  (void)cfg;
  stream_avcap_t *c = calloc(1, sizeof *c);
  c->t0 = now_s();
  return c;
}
void stream_avcap_close(stream_avcap_t *c) { free(c); }
/* The PS5 makes the next frame a keyframe; the recording can't, so the next
 * read jumps to the recording's next keyframe instead. */
void stream_avcap_request_keyframe(stream_avcap_t *c) { (void)c; g_want_key = 1; }

int stream_avcap_read_video(stream_avcap_t *c, uint8_t *out, size_t cap, int *key, uint64_t *pts) {
  sleep_until(c->t0 + c->vi * 1001.0 / 60000.0);
  int i = (int)(c->vi % g_nv);
  c->vi++;
  static long jump; /* frames skipped by keyframe jumps */
  if (g_want_key) {
    g_want_key = 0;
    while (!g_vkey[(i + jump) % g_nv]) jump++;
  }
  i = (int)((i + jump) % g_nv);
  long n = g_vsz[i];
  if ((size_t)n > cap) return -1;
  memcpy(out, g_v + g_voff[i], n);
  *key = 0;
  for (long k = 0; k + 4 < n; k++)
    if (out[k] == 0 && out[k + 1] == 0 && out[k + 2] == 1 && (out[k + 3] & 0x1f) == 5) { *key = 1; break; }
  *pts = 0;
  return (int)n;
}

void stream_avcap_set_audio_profile(uint32_t p) { g_profile = p; }
int stream_avcap_audio_profile(stream_avcap_t *c) { return c && c->a_on ? c->a_prof : -1; }
int stream_avcap_ensure_audio(stream_avcap_t *c) {
  if (!c->a_on) {
    c->a_on = 1;
    c->a_prof = (int)g_profile;
    c->ai = (long)((now_s() - c->t0) * 48000) / 1024 * 1024;
  }
  return 1;
}
int stream_avcap_ensure_audio2(stream_avcap_t *c, uint32_t p) {
  if (!c->a2_on) {
    c->a2_on = 1;
    c->a2_prof = (int)p;
    c->a2i = (long)((now_s() - c->t0) * 48000) / 1024 * 1024;
  }
  return 1;
}
void stream_avcap_reset_audio(stream_avcap_t *c) { c->a_on = 0; }
void stream_avcap_reset_audio2(stream_avcap_t *c) { c->a2_on = 0; }

static float game(long i, int ch) {
  if (i < 0) return 0;
  return g_a[(i % g_na) * 2 + ch];
}
static int fill(stream_avcap_t *c, long *idx, int prof, float *out, size_t max, uint8_t *info) {
  long i0 = *idx;
  sleep_until(c->t0 + (i0 + 1024) / 48000.0);
  int n = max < 1024 ? (int)max : 1024;
  for (int k = 0; k < n; k++) {
    long i = i0 + k;
    for (int ch = 0; ch < 2; ch++) {
      if (prof == 0) {
        float mic = ((i / 48000) % 2 == 0) ? 0.2f * sinf(2 * 3.14159265f * 1000.0f * i / 48000.0f) : 0.0f;
        out[2 * k + ch] = 0.4f * game(i - 256, ch) + mic;
      } else {
        out[2 * k + ch] = game(i, ch);
      }
    }
  }
  *idx = i0 + n;
  if (info) {
    memset(info, 0, 16);
    uint64_t cnt = (uint64_t)i0 * 5;
    for (int b = 0; b < 8; b++) info[8 + b] = (uint8_t)(cnt >> (8 * b));
  }
  return n;
}
int stream_avcap_read_audio_pcm(stream_avcap_t *c, float *out, size_t max, uint8_t *info) {
  if (!c->a_on) return -1;
  return fill(c, &c->ai, c->a_prof, out, max, info);
}
int stream_avcap_read_audio2_pcm(stream_avcap_t *c, float *out, size_t max, uint8_t *info) {
  if (!c->a2_on) return -1;
  return fill(c, &c->a2i, c->a2_prof, out, max, info);
}
