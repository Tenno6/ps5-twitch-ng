/* PC-side test of common/av_mux + flv + aac_enc: replays a capture-dump
 * recording (video.h264 + video.csv, audio.f32 + audio.csv) with its real
 * arrival times and writes an FLV file.
 * Usage: host_flv_test <capture dir> <out.flv> [gap_from_ms gap_to_ms]
 * The optional gap drops audio chunks in that window (to test silence fill). */
#include "av_mux.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { long t; long size; } vrow_t;
typedef struct { long t; long frames; } arow_t;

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

int main(int argc, char **argv) {
  char p[1024], line[256];
  long vlen, alen, nv = 0, na = 0;
  static vrow_t vr[200000];
  static arow_t ar[200000];

  long gap_from = -1, gap_to = -1;
  if (argc == 5) { gap_from = atol(argv[3]); gap_to = atol(argv[4]); argc = 3; }
  if (argc != 3) { fprintf(stderr, "usage: %s capdir out.flv\n", argv[0]); return 2; }
  snprintf(p, sizeof p, "%s/video.h264", argv[1]);
  unsigned char *v = slurp(p, &vlen);
  snprintf(p, sizeof p, "%s/audio.f32", argv[1]);
  float *a = (float *)slurp(p, &alen);
  if (!v || !a) { fprintf(stderr, "missing capture files\n"); return 1; }

  snprintf(p, sizeof p, "%s/video.csv", argv[1]);
  FILE *f = fopen(p, "r");
  fgets(line, sizeof line, f);
  while (fgets(line, sizeof line, f)) {
    long t, bytes; unsigned long long pts; char key[16];
    if (sscanf(line, "%ld,%llu,%ld,%15[^,]", &t, &pts, &bytes, key) >= 3 && bytes > 0)
      vr[nv++] = (vrow_t){t, bytes};
  }
  fclose(f);
  snprintf(p, sizeof p, "%s/audio.csv", argv[1]);
  f = fopen(p, "r");
  fgets(line, sizeof line, f);
  while (fgets(line, sizeof line, f)) {
    long t, fr;
    if (sscanf(line, "%ld,%ld", &t, &fr) == 2) ar[na++] = (arow_t){t, fr};
  }
  fclose(f);

  FILE *out = fopen(argv[2], "wb");
  flv_file_header(out);
  av_mux_t m;
  int rc = av_mux_init(&m, flv_file_sink, out, 1920, 1080, 60, 6000000, 160000);
  if (rc) { fprintf(stderr, "av_mux_init %d\n", rc); return 1; }

  long vi = 0, ai = 0, voff = 0, aoff = 0;
  while (vi < nv || ai < na) {
    if (ai >= na || (vi < nv && vr[vi].t <= ar[ai].t)) {
      av_mux_video(&m, vr[vi].t, v + voff, (size_t)vr[vi].size);
      voff += vr[vi].size;
      vi++;
    } else {
      if (ar[ai].t < gap_from || ar[ai].t > gap_to)
        av_mux_audio(&m, ar[ai].t, a + aoff * 2, (int)ar[ai].frames);
      aoff += ar[ai].frames;
      ai++;
    }
  }
  printf("video %ld frames (%ld keys, %ld dropped before first key, %ld re-syncs) | audio delay %u samples, "
         "%lld AUs, %ld silence chunks, %ld dropped chunks | %llu bytes\n",
         m.v_frames, m.v_keys, m.v_dropped, m.v_rebases, m.delay_samples, (long long)m.aus_out,
         m.a_silence_chunks, m.a_dropped_chunks, (unsigned long long)m.flv.bytes);
  av_mux_free(&m);
  fclose(out);
  return 0;
}
