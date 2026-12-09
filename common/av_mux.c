#include "av_mux.h"

#include "aac_enc.h"

#include <string.h>

#define SR 48000
#define DRIFT_SAMPLES (SR / 10) /* 100 ms */
#define BEHIND_WAIT_MS 1500     /* unexplained lag must last this long before filling */

int av_mux_init(av_mux_t *m, flv_sink_fn sink, void *ctx, int width, int height, int fps,
                uint32_t vbps, uint32_t abps) {
  memset(m, 0, sizeof *m);
  pthread_mutex_init(&m->mtx, NULL);
  m->last_vts = -1;
  m->fps = fps > 0 ? fps : 60;
  m->v_base_ms = -1;
  m->a_behind_since = -1;
  m->last_ats = -1;
  if (flv_init(&m->flv, sink, ctx) < 0) return -1;
  m->aac = aac_enc_open(abps);
  if (!m->aac) return -2;
  m->delay_samples = aac_enc_delay(m->aac);
  m->asc_len = aac_enc_asc(m->aac, m->asc, sizeof m->asc);
  if (!m->asc_len) return -3;
  if (flv_metadata(&m->flv, width, height, fps, (int)(vbps / 1000), (int)(abps / 1000)) < 0) return -4;
  return 0;
}

void av_mux_free(av_mux_t *m) {
  aac_enc_close(m->aac);
  m->aac = NULL;
  flv_free(&m->flv);
  pthread_mutex_destroy(&m->mtx);
}

int av_mux_video(av_mux_t *m, int64_t now, const uint8_t *d, size_t len) {
  int rc;
  pthread_mutex_lock(&m->mtx);
  if (m->failed) {
    pthread_mutex_unlock(&m->mtx);
    return -1;
  }
  /* The PS5 encoder runs at NTSC rates (60000/1001 = 59.94 fps): a frame
   * lasts 1001/fps ms, not 1000/fps (measured 2026-12-08). */
  int64_t ts = m->v_base_ms < 0 ? -1 : m->v_base_ms + (m->v_index * 1001) / m->fps;
  /* Frames read late (a send stalled, so they queued in the encoder) keep
   * their grid time: the grid is when they were made. Re-sync only when the
   * grid runs ahead of the clock (a burst after start) or falls more than
   * 1 s behind (frames really were skipped). */
  if (ts < 0 || ts - now > 50 || now - ts > 1000) {
    if (m->v_base_ms >= 0) m->v_rebases++;
    m->v_base_ms = now;
    m->v_index = 0;
    ts = now;
  }
  if (ts <= m->last_vts) ts = m->last_vts + 1;
  rc = flv_video(&m->flv, (uint32_t)ts, d, len);
  if (rc > 0) {
    m->v_index++;
    m->last_vts = ts;
    m->v_frames++;
    if (rc == 2) m->v_keys++;
  } else if (rc == 0) {
    m->v_dropped++;
  } else {
    m->failed = 1;
  }
  pthread_mutex_unlock(&m->mtx);
  return rc < 0 ? -1 : 0;
}

/* Encode one full 1024-frame chunk (or silence when pcm is NULL). Lock held. */
static int encode_chunk(av_mux_t *m, const float *pcm) {
  uint8_t au[2048];
  int n = aac_enc_encode(m->aac, pcm, au, sizeof au);
  if (n < 0) return -1;
  m->samples_in += AAC_FRAME_SAMPLES;
  if (n == 0) return 0;
  /* AU j decodes to input samples starting at j*1024 - delay. */
  int64_t first = m->aus_out * AAC_FRAME_SAMPLES - (int64_t)m->delay_samples;
  m->aus_out++;
  if (first < 0) return 0; /* encoder start-up padding: decodes to nothing real */
  int64_t ts = m->a_base_ms + (first * 1000) / SR;
  if (ts <= m->last_ats) ts = m->last_ats + 1;
  m->last_ats = ts;
  if (flv_audio(&m->flv, (uint32_t)ts, au, (size_t)n) < 0) return -1;
  return 0;
}

int av_mux_audio(av_mux_t *m, int64_t now, const float *pcm, int frames) {
  int rc = 0;
  pthread_mutex_lock(&m->mtx);
  if (m->failed) {
    pthread_mutex_unlock(&m->mtx);
    return -1;
  }
  if (!m->flv.have_video_seq) {
    /* Start audio only after the first video keyframe, so the stream opens
     * with video (as OBS does). */
    pthread_mutex_unlock(&m->mtx);
    return 0;
  }
  m->a_last_push_ms = now;
  if (!m->audio_started) {
    /* The chunk just read ends roughly now; never start before the video. */
    m->a_base_ms = now - ((int64_t)frames * 1000) / SR;
    if (m->a_base_ms < m->last_vts) m->a_base_ms = m->last_vts;
    if (flv_audio_config(&m->flv, m->asc, m->asc_len) < 0) { rc = -1; goto out; }
    m->audio_started = 1;
  }

  /* Drift check against the clock, on chunk boundaries only. */
  if (m->pend_n == 0) {
    int64_t expected = ((now - m->a_base_ms) * SR) / 1000 - frames;
    int behind = m->samples_in < expected - DRIFT_SAMPLES;
    if (!behind) {
      m->a_behind_since = -1;
    } else if (m->a_gap || (m->a_behind_since >= 0 && now - m->a_behind_since >= BEHIND_WAIT_MS)) {
      while (m->samples_in < expected) {
        if (encode_chunk(m, NULL) < 0) { rc = -1; goto out; }
        m->a_silence_chunks++;
      }
      m->a_behind_since = -1;
    } else if (m->a_behind_since < 0) {
      m->a_behind_since = now;
    }
    m->a_gap = 0;
    if (m->samples_in > expected + DRIFT_SAMPLES) {
      m->a_dropped_chunks++;
      goto out;
    }
  }

  for (int i = 0; i < frames; i++) {
    m->pend[m->pend_n * 2] = pcm[i * 2];
    m->pend[m->pend_n * 2 + 1] = pcm[i * 2 + 1];
    if (++m->pend_n == AAC_FRAME_SAMPLES) {
      m->pend_n = 0;
      if (encode_chunk(m, m->pend) < 0) { rc = -1; goto out; }
    }
  }
out:
  if (rc < 0) m->failed = 1;
  pthread_mutex_unlock(&m->mtx);
  return rc;
}

void av_mux_audio_gap(av_mux_t *m) {
  pthread_mutex_lock(&m->mtx);
  m->a_gap = 1;
  pthread_mutex_unlock(&m->mtx);
}

int av_mux_audio_fill(av_mux_t *m, int64_t now) {
  int rc = 0;
  pthread_mutex_lock(&m->mtx);
  if (m->failed || !m->flv.have_video_seq) goto out;
  if (!m->audio_started) {
    m->a_base_ms = now < m->last_vts ? m->last_vts : now;
    if (flv_audio_config(&m->flv, m->asc, m->asc_len) < 0) { rc = -1; goto out; }
    m->audio_started = 1;
    m->a_last_push_ms = now;
    goto out;
  }
  if (now - m->a_last_push_ms < 300) goto out;
  if (m->pend_n) {
    /* Flush a partial chunk, padded with silence. */
    memset(m->pend + m->pend_n * 2, 0, (size_t)(AAC_FRAME_SAMPLES - m->pend_n) * 2 * sizeof(float));
    m->pend_n = 0;
    if (encode_chunk(m, m->pend) < 0) { rc = -1; goto out; }
  }
  {
    int64_t expected = ((now - m->a_base_ms) * SR) / 1000;
    while (m->samples_in + AAC_FRAME_SAMPLES <= expected) {
      if (encode_chunk(m, NULL) < 0) { rc = -1; goto out; }
      m->a_silence_chunks++;
    }
  }
out:
  if (rc < 0) m->failed = 1;
  pthread_mutex_unlock(&m->mtx);
  return rc;
}
