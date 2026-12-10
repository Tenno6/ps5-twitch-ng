/* PC test tool: raw I420 picture -> scene clip (.h264 Annex-B and .scn).
 * Usage: scene_clip in.yuv width height qp out.h264 [out.scn]
 * Make the input with: ffmpeg -i pic.png -vf scale=1920:1080 -pix_fmt yuv420p -f rawvideo in.yuv */
#include "../common/scene_enc.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
  if (argc < 6) {
    fprintf(stderr, "usage: %s in.yuv width height qp out.h264 [out.scn]\n", argv[0]);
    return 2;
  }
  int w = atoi(argv[2]), h = atoi(argv[3]), qp = atoi(argv[4]);
  size_t sz = (size_t)w * h * 3 / 2;
  unsigned char *pic = malloc(sz);
  FILE *f = fopen(argv[1], "rb");
  if (!pic || !f || fread(pic, 1, sz, f) != sz) { fprintf(stderr, "can't read %s\n", argv[1]); return 1; }
  fclose(f);

  scene_clip_t c;
  char err[128];
  double t0 = now();
  if (scene_enc_clip(pic, w, h, qp, &c, err, sizeof err) < 0) { fprintf(stderr, "encode: %s\n", err); return 1; }
  double t1 = now();
  printf("frames %d, total %zu bytes, keyframe %d bytes at qp %d, P frames avg %.0f bytes, %.2f s\n",
         c.frames, c.size, c.key_bytes, c.qp, (double)(c.size - c.key_bytes) / (c.frames - 1), t1 - t0);

  FILE *o = fopen(argv[5], "wb");
  if (!o || fwrite(c.data, 1, c.size, o) != c.size) { fprintf(stderr, "can't write %s\n", argv[5]); return 1; }
  fclose(o);
  if (argc > 6) {
    if (scene_clip_save(&c, argv[6]) < 0) { fprintf(stderr, "save failed\n"); return 1; }
    scene_clip_t back;
    if (scene_clip_load(&back, argv[6], 64u << 20) < 0) { fprintf(stderr, "load failed\n"); return 1; }
    int same = back.frames == c.frames && back.size == c.size;
    for (int i = 0; same && i <= c.frames; i++) same = back.off[i] == c.off[i];
    for (size_t i = 0; same && i < c.size; i++) same = back.data[i] == c.data[i];
    printf("save/load round trip: %s\n", same ? "identical" : "DIFFERENT");
    scene_clip_free(&back);
  }
  scene_clip_free(&c);
  free(pic);
  return 0;
}
