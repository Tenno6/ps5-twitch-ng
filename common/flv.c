#include "flv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t g_sps[256], g_pps[64];
static size_t g_sps_len, g_pps_len;

static int ensure(flv_t *f, size_t need) {
  if (need <= f->cap) return 0;
  size_t cap = f->cap ? f->cap : 65536;
  while (cap < need) cap *= 2;
  uint8_t *b = realloc(f->buf, cap);
  if (!b) return -1;
  f->buf = b;
  f->cap = cap;
  return 0;
}

static void be16(uint8_t *p, uint32_t v) { p[0] = v >> 8; p[1] = v; }
static void be24(uint8_t *p, uint32_t v) { p[0] = v >> 16; p[1] = v >> 8; p[2] = v; }
static void be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

int flv_init(flv_t *f, flv_sink_fn sink, void *ctx) {
  memset(f, 0, sizeof *f);
  f->sink = sink;
  f->ctx = ctx;
  g_sps_len = g_pps_len = 0;
  return ensure(f, 65536);
}

void flv_free(flv_t *f) {
  free(f->buf);
  f->buf = NULL;
  f->cap = 0;
}

static int emit(flv_t *f, int type, uint32_t ts, size_t len) {
  f->bytes += len;
  return f->sink(f->ctx, type, ts, f->buf, len);
}

/* ---- AMF0 helpers for onMetaData ---- */

static size_t amf_str(uint8_t *p, const char *s) {
  size_t n = strlen(s);
  be16(p, (uint32_t)n);
  memcpy(p + 2, s, n);
  return 2 + n;
}

static size_t amf_num(uint8_t *p, const char *key, double v) {
  size_t o = amf_str(p, key);
  uint64_t bits;
  memcpy(&bits, &v, 8);
  p[o++] = 0x00;
  for (int i = 7; i >= 0; i--) p[o++] = (uint8_t)(bits >> (i * 8));
  return o;
}

int flv_metadata(flv_t *f, int width, int height, int fps, int vkbps, int akbps) {
  uint8_t *p = f->buf;
  size_t o = 0;
  p[o++] = 0x02;
  o += amf_str(p + o, "onMetaData");
  p[o++] = 0x08; /* ECMA array */
  be32(p + o, 8);
  o += 4;
  o += amf_num(p + o, "width", width);
  o += amf_num(p + o, "height", height);
  o += amf_num(p + o, "framerate", fps);
  o += amf_num(p + o, "videocodecid", 7);
  o += amf_num(p + o, "videodatarate", vkbps);
  o += amf_num(p + o, "audiocodecid", 10);
  o += amf_num(p + o, "audiodatarate", akbps);
  o += amf_num(p + o, "audiosamplerate", 48000);
  p[o++] = 0;
  p[o++] = 0;
  p[o++] = 0x09; /* object end */
  return emit(f, FLV_TAG_SCRIPT, 0, o);
}

/* ---- H.264 ---- */

/* Find the next Annex-B start code at or after *pos. Returns NAL start
 * (after the start code) and sets *nal_len, or NULL when done. */
static const uint8_t *next_nal(const uint8_t *d, size_t len, size_t *pos, size_t *nal_len) {
  size_t i = *pos;
  while (i + 3 <= len && !(d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1)) i++;
  if (i + 3 > len) return NULL;
  size_t start = i + 3, j = start;
  while (j + 3 <= len && !(d[j] == 0 && d[j + 1] == 0 && (d[j + 2] == 1 || (d[j + 2] == 0 && j + 3 < len && d[j + 3] == 1))))
    j++;
  if (j + 3 > len) j = len;
  *nal_len = j - start;
  *pos = j;
  return d + start;
}

static int send_video_seq(flv_t *f, uint32_t ts) {
  size_t need = 16 + g_sps_len + g_pps_len;
  if (ensure(f, need)) return -1;
  uint8_t *p = f->buf;
  size_t o = 0;
  p[o++] = 0x17; /* keyframe, AVC */
  p[o++] = 0x00; /* sequence header */
  p[o++] = 0; p[o++] = 0; p[o++] = 0;
  p[o++] = 0x01;      /* configurationVersion */
  p[o++] = g_sps[1];  /* profile */
  p[o++] = g_sps[2];  /* compatibility */
  p[o++] = g_sps[3];  /* level */
  p[o++] = 0xff;      /* 4-byte NAL lengths */
  p[o++] = 0xe1;      /* 1 SPS */
  be16(p + o, (uint32_t)g_sps_len); o += 2;
  memcpy(p + o, g_sps, g_sps_len); o += g_sps_len;
  p[o++] = 0x01;      /* 1 PPS */
  be16(p + o, (uint32_t)g_pps_len); o += 2;
  memcpy(p + o, g_pps, g_pps_len); o += g_pps_len;
  f->have_video_seq = 1;
  return emit(f, FLV_TAG_VIDEO, ts, o);
}

int flv_video(flv_t *f, uint32_t ts, const uint8_t *d, size_t len) {
  size_t pos = 0, nl;
  const uint8_t *nal;
  int key = 0, changed = 0;

  /* Pass 1: parameter sets and frame type. */
  while ((nal = next_nal(d, len, &pos, &nl)) != NULL) {
    if (nl == 0) continue;
    int t = nal[0] & 0x1f;
    if (t == 7 && nl <= sizeof g_sps && nl >= 4) {
      if (nl != g_sps_len || memcmp(nal, g_sps, nl)) { memcpy(g_sps, nal, nl); g_sps_len = nl; changed = 1; }
    } else if (t == 8 && nl <= sizeof g_pps) {
      if (nl != g_pps_len || memcmp(nal, g_pps, nl)) { memcpy(g_pps, nal, nl); g_pps_len = nl; changed = 1; }
    } else if (t == 5) {
      key = 1;
    }
  }
  if (!f->have_video_seq || changed) {
    if (!key || !g_sps_len || !g_pps_len) return 0; /* wait for a keyframe with SPS/PPS */
    if (send_video_seq(f, ts) < 0) return -1;
  }

  /* Pass 2: frame tag with 4-byte length-prefixed NAL units. */
  if (ensure(f, 5 + len + 64)) return -1;
  uint8_t *p = f->buf;
  size_t o = 0;
  p[o++] = key ? 0x17 : 0x27;
  p[o++] = 0x01; /* NALU */
  p[o++] = 0; p[o++] = 0; p[o++] = 0; /* composition time 0: no B-frames */
  pos = 0;
  while ((nal = next_nal(d, len, &pos, &nl)) != NULL) {
    if (nl == 0) continue;
    int t = nal[0] & 0x1f;
    if (t == 7 || t == 8 || t == 9) continue;
    if (ensure(f, o + 4 + nl)) return -1;
    p = f->buf;
    be32(p + o, (uint32_t)nl);
    memcpy(p + o + 4, nal, nl);
    o += 4 + nl;
  }
  if (o == 5) return 0;
  f->video_tags++;
  if (emit(f, FLV_TAG_VIDEO, ts, o) < 0) return -1;
  return key ? 2 : 1;
}

/* ---- AAC ---- */

int flv_audio_config(flv_t *f, const uint8_t *asc, size_t len) {
  if (ensure(f, 2 + len)) return -1;
  f->buf[0] = 0xaf; /* AAC, 44 kHz flag (always for AAC), 16-bit, stereo */
  f->buf[1] = 0x00; /* sequence header */
  memcpy(f->buf + 2, asc, len);
  return emit(f, FLV_TAG_AUDIO, 0, 2 + len);
}

int flv_audio(flv_t *f, uint32_t ts, const uint8_t *au, size_t len) {
  if (ensure(f, 2 + len)) return -1;
  f->buf[0] = 0xaf;
  f->buf[1] = 0x01; /* raw */
  memcpy(f->buf + 2, au, len);
  f->audio_tags++;
  return emit(f, FLV_TAG_AUDIO, ts, 2 + len);
}

/* ---- file sink ---- */

int flv_file_header(void *file) {
  static const uint8_t h[13] = {'F', 'L', 'V', 1, 0x05, 0, 0, 0, 9, 0, 0, 0, 0};
  return fwrite(h, 1, sizeof h, (FILE *)file) == sizeof h ? 0 : -1;
}

int flv_file_sink(void *file, int type, uint32_t ts, const uint8_t *body, size_t len) {
  FILE *fp = file;
  uint8_t h[11], tail[4];
  h[0] = (uint8_t)type;
  be24(h + 1, (uint32_t)len);
  be24(h + 4, ts & 0xffffff);
  h[7] = (uint8_t)(ts >> 24);
  h[8] = h[9] = h[10] = 0;
  be32(tail, (uint32_t)(11 + len));
  if (fwrite(h, 1, 11, fp) != 11 || fwrite(body, 1, len, fp) != len || fwrite(tail, 1, 4, fp) != 4)
    return -1;
  return 0;
}
