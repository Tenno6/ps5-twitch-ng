#ifndef AV_MUX_H
#define AV_MUX_H

#include "flv.h"

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

/* Timestamps both streams against one clock (ms since the session start) and
 * writes them through an flv_t. Thread-safe: video and audio threads call in
 * parallel.
 *   video: ts = frame index on an even 1001/fps grid, re-synced to arrival
 *          time if it runs 50 ms ahead or falls 1 s behind
 *   audio: ts = time of the first sample + samples / 48 kHz, minus the AAC
 *          encoder delay. When audio is 100 ms behind the clock, silence is
 *          inserted at once after a known gap (av_mux_audio_gap), otherwise
 *          only if it stays behind for 1.5 s (a stalled send catches up
 *          sooner). If audio runs 100 ms ahead a chunk is dropped. */

typedef struct aac_enc aac_enc_t;

typedef struct av_mux {
  flv_t flv;
  pthread_mutex_t mtx;
  aac_enc_t *aac;
  int failed;

  /* video: frame n of a run is stamped base + n * 1001/fps (59.94 fps) (an even grid,
   * like OBS); the run restarts when the grid drifts 50 ms from the clock. */
  int fps;
  int64_t v_base_ms, v_index;
  long v_rebases;
  int64_t last_vts;
  long v_frames, v_keys, v_dropped;

  /* audio */
  int audio_started;
  int64_t a_base_ms;        /* clock time of the first input sample */
  int64_t samples_in;       /* input samples (per channel) accepted */
  int64_t aus_out;          /* AAC access units written */
  int64_t last_ats;
  uint32_t delay_samples;
  uint8_t asc[16];
  size_t asc_len;
  float pend[1024 * 2];
  int pend_n;
  long a_silence_chunks, a_dropped_chunks;
  int a_gap;                /* a read error happened since the last chunk */
  int64_t a_last_push_ms;   /* clock time of the last real audio chunk */
  int64_t a_behind_since;   /* clock time audio first fell 100 ms behind, or -1 */
} av_mux_t;

int av_mux_init(av_mux_t *m, flv_sink_fn sink, void *ctx, int width, int height, int fps,
                uint32_t vbps, uint32_t abps);
void av_mux_free(av_mux_t *m);

/* now_ms: session clock (ms since start). Return <0 when the sink failed. */
int av_mux_video(av_mux_t *m, int64_t now_ms, const uint8_t *annexb, size_t len);
int av_mux_audio(av_mux_t *m, int64_t now_ms, const float *pcm, int frames);

/* Tell the muxer audio was lost (read error / capture reopened). */
void av_mux_audio_gap(av_mux_t *m);

/* Keep audio going while capture delivers none (Home screen, game closed):
 * if no real audio arrived for 300 ms, encode silence up to now. Starts the
 * audio track if it never started. Call regularly (e.g. per placeholder
 * frame). */
int av_mux_audio_fill(av_mux_t *m, int64_t now_ms);

#endif
