/* PC-side test of the output path (av_mux -> stream_out -> rtmp/tls):
 * replays a capture-dump recording in real time, looping, for <seconds>,
 * to one or more destinations at once (the same fan-out as common/streamer.c).
 * Usage: host_rtmp_test <capture dir> <seconds> <rtmp[s]://host/app> <key> [<url2> <key2>]
 * STREAM_DNS=<ip> sets the fallback DNS server, as the daemon's setting does.
 * SCENE=<file.scn> SCENE_EVERY=<s> switches between the game and that scene
 * clip every <s> seconds, the way the daemon's "Be right back" pause does
 * (scene frames at 59.94 fps, audio filled with silence, back to the game on
 * its next keyframe). Link common/scene_enc.c for it.
 * Build with -DTLS_HOST_OPENSSL ... -lssl -lcrypto. */
#include "av_mux.h"
#include "scene_enc.h"
#include "net_resolve.h"
#include "stream_log.h"
#include "stream_out.h"

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void slog(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  printf("[%ld] ", (long)time(NULL) % 1000);
  vprintf(fmt, ap);
  va_end(ap);
  fflush(stdout);
}

static long mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

typedef struct { long t, size; } row_t;

#define MAX_OUT 2
static stream_out_t *g_so[MAX_OUT];
static int g_n;
static int fan_sink(void *ctx, int type, uint32_t ts, const uint8_t *body, size_t len) {
  (void)ctx;
  for (int i = 0; i < g_n; i++) stream_out_sink(g_so[i], type, ts, body, len);
  return 0;
}

static unsigned char *slurp(const char *path, long *len) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  *len = ftell(f);
  fseek(f, 0, SEEK_SET);
  unsigned char *b = malloc(*len);
  if (fread(b, 1, *len, f) != (size_t)*len) { free(b); b = NULL; }
  fclose(f);
  return b;
}

static int load_csv(const char *path, row_t *rows, int video) {
  char line[256];
  int n = 0;
  FILE *f = fopen(path, "r");
  if (!f) return 0;
  if (!fgets(line, sizeof line, f)) { fclose(f); return 0; }
  while (fgets(line, sizeof line, f)) {
    long t, a; unsigned long long pts;
    if (video) {
      if (sscanf(line, "%ld,%llu,%ld", &t, &pts, &a) == 3 && a > 0) rows[n++] = (row_t){t, a};
    } else if (sscanf(line, "%ld,%ld", &t, &a) == 2) {
      rows[n++] = (row_t){t, a};
    }
  }
  fclose(f);
  return n;
}

int main(int argc, char **argv) {
  static row_t vr[200000], ar[200000];
  signal(SIGPIPE, SIG_IGN); /* as the daemon does: a closed peer is an error, not a kill */
  if (getenv("STREAM_DNS")) net_set_dns_fallback(getenv("STREAM_DNS")); /* like the daemon's setting */
  char p[1024];
  long vlen, alen;
  if (argc < 5 || argc % 2 == 0 || (argc - 3) / 2 > MAX_OUT) {
    fprintf(stderr, "usage: %s capdir seconds url key [url2 key2]\n", argv[0]);
    return 2;
  }
  long run_ms = atol(argv[2]) * 1000L;
  snprintf(p, sizeof p, "%s/video.h264", argv[1]); unsigned char *v = slurp(p, &vlen);
  snprintf(p, sizeof p, "%s/audio.f32", argv[1]); float *a = (float *)slurp(p, &alen);
  snprintf(p, sizeof p, "%s/video.csv", argv[1]); int nv = load_csv(p, vr, 1);
  snprintf(p, sizeof p, "%s/audio.csv", argv[1]); int na = load_csv(p, ar, 0);
  if (!v || !a || !nv || !na) { fprintf(stderr, "missing capture files\n"); return 1; }
  long loop_ms = vr[nv - 1].t + 17;

  static const char *names[MAX_OUT] = {"dest1", "dest2"};
  for (int k = 3; k + 1 < argc; k += 2, g_n++) g_so[g_n] = stream_out_start(names[g_n], argv[k], argv[k + 1], NULL, NULL);
  av_mux_t m;
  if (av_mux_init(&m, fan_sink, NULL, 1920, 1080, 60, 6000000, 160000)) return 1;
  for (int i = 0, up = 0; i < 150 && !up; i++) { /* start once any destination is up */
    for (int k = 0; k < g_n; k++) {
      stream_out_stats_t st;
      stream_out_stats(g_so[k], &st);
      up |= st.connected;
    }
    if (!up) usleep(100000);
  }

  scene_clip_t sc = {0};
  long scene_every = getenv("SCENE_EVERY") ? atol(getenv("SCENE_EVERY")) * 1000L : 0;
  if (getenv("SCENE")) {
    if (scene_clip_load(&sc, getenv("SCENE"), 64u << 20) < 0) { fprintf(stderr, "can't load scene\n"); return 1; }
    if (scene_every <= 0) scene_every = 10000;
    printf("scene: %d frames, keyframe %d bytes, switching every %ld s\n", sc.frames, sc.key_bytes, scene_every / 1000);
  }
  int in_scene = 0, want_key = 0, sidx = 0;
  long scene_base = 0, scene_count = 0, scenes_shown = 0, scene_frames = 0, game_frames_skipped = 0;

  long t0 = mono_ms(), next_stat = 5000;
  long loop = 0;
  int vi = 0, ai = 0;
  long voff = 0, aoff = 0;
  while (mono_ms() - t0 < run_ms) {
    long base = loop * loop_ms;
    long tv = vi < nv ? base + vr[vi].t : 1L << 60, ta = ai < na ? base + ar[ai].t : 1L << 60;
    if (vi >= nv && ai >= na) { loop++; vi = ai = 0; voff = aoff = 0; continue; }
    long next = tv < ta ? tv : ta;
    long ts = in_scene ? scene_base + scene_count * 1001L / 60 : 1L << 60;
    if (ts < next) next = ts;
    long wait = t0 + next - mono_ms();
    if (wait > 0) usleep((useconds_t)wait * 1000);
    long now = mono_ms() - t0;
    if (sc.frames) { /* game <-> scene on the SCENE_EVERY grid */
      int want_scene = (now / scene_every) % 2 == 1;
      if (want_scene && !in_scene) {
        in_scene = 1; sidx = 0; scene_count = 0; scene_base = now; scenes_shown++;
        printf("[%ld ms] -> scene\n", now);
      } else if (want_scene && want_key) {
        want_key = 0; /* back to the scene before the game had a keyframe */
      } else if (!want_scene && in_scene && !want_key) {
        want_key = 1; /* the scene keeps playing until the game has a keyframe */
        printf("[%ld ms] -> game (scene stays up until a keyframe)\n", now);
      }
    }
    if (in_scene && next == ts) {
      av_mux_video(&m, now, sc.data + sc.off[sidx], sc.off[sidx + 1] - sc.off[sidx]);
      av_mux_audio_fill(&m, now);
      sidx = (sidx + 1) % sc.frames;
      scene_count++;
      scene_frames++;
    } else if (tv <= ta) {
      const uint8_t *fr = v + voff;
      size_t fl = (size_t)vr[vi].size;
      if (want_key) { /* resume only on an IDR, as the daemon does */
        for (size_t i = 0; i + 4 < fl && want_key; i++)
          if (fr[i] == 0 && fr[i + 1] == 0 && fr[i + 2] == 1 && (fr[i + 3] & 0x1f) == 5) want_key = 0;
        if (!want_key) { in_scene = 0; printf("[%ld ms] game resumed on a keyframe\n", now); }
      }
      if (!in_scene) av_mux_video(&m, now, fr, fl);
      else game_frames_skipped++;
      voff += vr[vi].size; vi++;
    } else {
      if (!in_scene) av_mux_audio(&m, now, a + aoff * 2, (int)ar[ai].size);
      else av_mux_audio_fill(&m, now);
      aoff += ar[ai].size; ai++;
    }
    if (now >= next_stat) {
      for (int k = 0; k < g_n; k++) {
        stream_out_stats_t st;
        stream_out_stats(g_so[k], &st);
        printf("[stat %3ld s] %s %s%s, sent %.1f MB, queue %ld ms, %ld video dropped, %ld reconnects%s%s\n",
               now / 1000, names[k], st.connected ? "up" : "DOWN", st.tls ? " TLS" : "", st.bytes_sent / 1e6,
               st.queue_ms, st.video_dropped, st.reconnects, st.last_error[0] ? ", last error: " : "",
               st.last_error);
      }
      fflush(stdout);
      next_stat += 5000;
    }
  }
  for (int k = 0; k < g_n; k++) stream_out_stop(g_so[k]);
  printf("done: video %ld frames, %ld re-syncs, audio %lld AUs, %ld silence\n", m.v_frames,
         m.v_rebases, (long long)m.aus_out, m.a_silence_chunks);
  if (sc.frames)
    printf("scenes: shown %ld times, %ld scene frames, %ld game frames skipped\n", scenes_shown, scene_frames,
           game_frames_skipped);
  scene_clip_free(&sc);
  av_mux_free(&m);
  return 0;
}
