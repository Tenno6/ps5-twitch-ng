#ifndef FLV_H
#define FLV_H

#include <stddef.h>
#include <stdint.h>

/* Builds FLV tag bodies (H.264 + AAC) and hands them to a sink. The same
 * bodies are RTMP message payloads, so phase 4 swaps the file sink for an
 * RTMP one. Tag types: 8 audio, 9 video, 18 script data. */

#define FLV_TAG_AUDIO 8
#define FLV_TAG_VIDEO 9
#define FLV_TAG_SCRIPT 18

typedef int (*flv_sink_fn)(void *ctx, int type, uint32_t ts_ms, const uint8_t *body, size_t len);

typedef struct flv {
  flv_sink_fn sink;
  void *ctx;
  int have_video_seq;
  uint8_t *buf;
  size_t cap;
  uint64_t video_tags, audio_tags, bytes;
} flv_t;

int flv_init(flv_t *f, flv_sink_fn sink, void *ctx);
void flv_free(flv_t *f);

/* onMetaData script tag. Bitrates in kbps. */
int flv_metadata(flv_t *f, int width, int height, int fps, int vkbps, int akbps);

/* Annex-B H.264 access unit. The AVC sequence header is sent automatically
 * from the first SPS/PPS seen (and again if they change). SPS/PPS/AUD NAL
 * units are not repeated in frame tags. Frames before the first keyframe
 * with SPS/PPS are dropped (returns 0). Returns 2 for a keyframe tag, 1 for
 * other frames, <0 when the sink fails. */
int flv_video(flv_t *f, uint32_t ts_ms, const uint8_t *annexb, size_t len);

/* AAC: AudioSpecificConfig once, then raw access units. */
int flv_audio_config(flv_t *f, const uint8_t *asc, size_t len);
int flv_audio(flv_t *f, uint32_t ts_ms, const uint8_t *au, size_t len);

/* File sink: ctx is a FILE*. Write flv_file_header() first. */
int flv_file_header(void *file);
int flv_file_sink(void *file, int type, uint32_t ts_ms, const uint8_t *body, size_t len);

#endif
