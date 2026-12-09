/* PC-side test of the phase 6 output path (av_mux -> stream_out -> rtmp/tls):
 * replays a capture-dump recording in real time, looping, for <seconds>.
 * Usage: host_rtmp_test <capture dir> <rtmp[s]://host/app> <key> <seconds>
 * Build with -DTLS_HOST_OPENSSL ... -lssl -lcrypto. */
#include "av_mux.h"
#include "stream_log.h"
#include "stream_out.h"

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
  char p[1024];
  long vlen, alen;
  if (argc != 5) { fprintf(stderr, "usage: %s capdir url key seconds\n", argv[0]); return 2; }
  long run_ms = atol(argv[4]) * 1000L;
  snprintf(p, sizeof p, "%s/video.h264", argv[1]); unsigned char *v = slurp(p, &vlen);
  snprintf(p, sizeof p, "%s/audio.f32", argv[1]); float *a = (float *)slurp(p, &alen);
  snprintf(p, sizeof p, "%s/video.csv", argv[1]); int nv = load_csv(p, vr, 1);
  snprintf(p, sizeof p, "%s/audio.csv", argv[1]); int na = load_csv(p, ar, 0);
  if (!v || !a || !nv || !na) { fprintf(stderr, "missing capture files\n"); return 1; }
  long loop_ms = vr[nv - 1].t + 17;

  stream_out_t *so = stream_out_start(argv[2], argv[3], NULL, NULL);
  av_mux_t m;
  if (av_mux_init(&m, stream_out_sink, so, 1920, 1080, 60, 6000000, 160000)) return 1;
  for (int i = 0; i < 150; i++) {
    stream_out_stats_t st;
    stream_out_stats(so, &st);
    if (st.connected) break;
    usleep(100000);
  }

  long t0 = mono_ms(), next_stat = 5000;
  long loop = 0;
  int vi = 0, ai = 0;
  long voff = 0, aoff = 0;
  while (mono_ms() - t0 < run_ms) {
    long base = loop * loop_ms;
    long tv = vi < nv ? base + vr[vi].t : 1L << 60, ta = ai < na ? base + ar[ai].t : 1L << 60;
    if (vi >= nv && ai >= na) { loop++; vi = ai = 0; voff = aoff = 0; continue; }
    long next = tv < ta ? tv : ta;
    long wait = t0 + next - mono_ms();
    if (wait > 0) usleep((useconds_t)wait * 1000);
    long now = mono_ms() - t0;
    if (tv <= ta) { av_mux_video(&m, now, v + voff, (size_t)vr[vi].size); voff += vr[vi].size; vi++; }
    else { av_mux_audio(&m, now, a + aoff * 2, (int)ar[ai].size); aoff += ar[ai].size; ai++; }
    if (now >= next_stat) {
      stream_out_stats_t st;
      stream_out_stats(so, &st);
      printf("[stat %3ld s] net %s%s, sent %.1f MB, queue %ld ms, %ld video dropped, %ld reconnects%s%s\n",
             now / 1000, st.connected ? "up" : "DOWN", st.tls ? " TLS" : "", st.bytes_sent / 1e6,
             st.queue_ms, st.video_dropped, st.reconnects, st.last_error[0] ? ", last error: " : "",
             st.last_error);
      fflush(stdout);
      next_stat += 5000;
    }
  }
  stream_out_stop(so);
  printf("done: video %ld frames, %ld re-syncs, audio %lld AUs, %ld silence\n", m.v_frames,
         m.v_rebases, (long long)m.aus_out, m.a_silence_chunks);
  av_mux_free(&m);
  return 0;
}
