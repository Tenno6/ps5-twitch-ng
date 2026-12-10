#include "stream_out.h"

#include "rtmp.h"
#include "stream_log.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CONGESTED_MS 1000  /* queued media beyond this drops video to the next key */
#define HARD_CAP_BYTES (24u << 20)

typedef struct msg {
  struct msg *next;
  int type;
  uint32_t ts;
  int key;
  size_t len;
  uint8_t data[];
} msg_t;

typedef struct {
  uint8_t *data;
  size_t len;
} blob_t;

struct stream_out {
  char name[16], url[256], key[256];
  keyframe_fn want_key;
  void *ctx;

  pthread_t thr;
  pthread_mutex_t mtx;
  pthread_cond_t cv;
  int stop;

  msg_t *head, *tail;
  size_t q_bytes;
  int drop_video;        /* waiting for a keyframe after congestion/reconnect */
  int connected;
  int ever_connected;
  uint64_t sent_before;   /* bytes sent on earlier connections */

  blob_t meta, vseq, aseq; /* cached headers, re-sent on every connect */

  stream_out_stats_t st;
};

static long mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void set_blob(blob_t *b, const uint8_t *d, size_t len) {
  uint8_t *n = malloc(len);
  if (!n) return;
  memcpy(n, d, len);
  free(b->data);
  b->data = n;
  b->len = len;
}

static long queue_ms_locked(stream_out_t *so) {
  if (!so->head || !so->tail) return 0;
  return (long)so->tail->ts - (long)so->head->ts;
}

static void free_queue_locked(stream_out_t *so) {
  msg_t *m = so->head;
  while (m) {
    msg_t *n = m->next;
    free(m);
    m = n;
  }
  so->head = so->tail = NULL;
  so->q_bytes = 0;
}

int stream_out_sink(void *p, int type, uint32_t ts, const uint8_t *body, size_t len) {
  stream_out_t *so = p;
  int is_vseq = type == 9 && len >= 2 && body[1] == 0;
  int is_aseq = type == 8 && len >= 2 && body[1] == 0;
  int is_key = type == 9 && len >= 1 && (body[0] >> 4) == 1;
  int ask_key = 0;

  pthread_mutex_lock(&so->mtx);
  if (type == 18) {
    set_blob(&so->meta, body, len);
  } else if (is_vseq) {
    set_blob(&so->vseq, body, len);
  } else if (is_aseq) {
    set_blob(&so->aseq, body, len);
  }
  /* Headers go out through the cache when (re)connecting; while connected
   * a changed header must also go in order with the media. */
  if ((type == 18 || is_vseq || is_aseq) && !so->connected) goto out;

  if (type == 9 && !is_vseq) {
    if (!so->connected) {
      so->drop_video = 1;
      goto out;
    }
    if (so->drop_video && !is_key) {
      so->st.video_dropped++;
      goto out;
    }
    if (!so->drop_video && queue_ms_locked(so) > CONGESTED_MS && !is_key) {
      so->drop_video = 1;
      so->st.video_dropped++;
      ask_key = 1;
      goto out;
    }
    if (is_key) so->drop_video = 0;
  }
  if (type == 8 && !is_aseq && !so->connected) goto out;

  if (so->q_bytes + len > HARD_CAP_BYTES) {
    if (type == 8) so->st.audio_dropped++;
    else so->st.video_dropped++;
    goto out;
  }
  msg_t *m = malloc(sizeof *m + len);
  if (!m) goto out;
  m->next = NULL;
  m->type = type;
  m->ts = ts;
  m->key = is_key;
  m->len = len;
  memcpy(m->data, body, len);
  if (so->tail) so->tail->next = m;
  else so->head = m;
  so->tail = m;
  so->q_bytes += len;
  pthread_cond_signal(&so->cv);
out:
  pthread_mutex_unlock(&so->mtx);
  if (ask_key && so->want_key) so->want_key(so->ctx);
  return 0;
}

static int send_headers(stream_out_t *so, rtmp_t *r) {
  blob_t meta = {0}, vseq = {0}, aseq = {0};
  pthread_mutex_lock(&so->mtx);
  if (so->meta.len) { meta.data = malloc(so->meta.len); if (meta.data) { memcpy(meta.data, so->meta.data, so->meta.len); meta.len = so->meta.len; } }
  if (so->vseq.len) { vseq.data = malloc(so->vseq.len); if (vseq.data) { memcpy(vseq.data, so->vseq.data, so->vseq.len); vseq.len = so->vseq.len; } }
  if (so->aseq.len) { aseq.data = malloc(so->aseq.len); if (aseq.data) { memcpy(aseq.data, so->aseq.data, so->aseq.len); aseq.len = so->aseq.len; } }
  pthread_mutex_unlock(&so->mtx);
  int rc = 0;
  if (meta.len && rtmp_send(r, 18, 0, meta.data, meta.len) < 0) rc = -1;
  if (!rc && vseq.len && rtmp_send(r, 9, 0, vseq.data, vseq.len) < 0) rc = -1;
  if (!rc && aseq.len && rtmp_send(r, 8, 0, aseq.data, aseq.len) < 0) rc = -1;
  free(meta.data);
  free(vseq.data);
  free(aseq.data);
  return rc;
}

static void *sender(void *arg) {
  stream_out_t *so = arg;
  static const int backoff_s[] = {2, 4, 8, 15, 30};
  int attempt = 0;

  while (1) {
    pthread_mutex_lock(&so->mtx);
    int stop = so->stop;
    pthread_mutex_unlock(&so->mtx);
    if (stop) break;

    /* ---- connect ---- */
    rtmp_t *r = rtmp_publish(so->url, so->key);
    if (!r || rtmp_dead(r)) {
      const char *e = r ? rtmp_error(r) : "out of memory";
      pthread_mutex_lock(&so->mtx);
      snprintf(so->st.last_error, sizeof so->st.last_error, "%s", e);
      pthread_mutex_unlock(&so->mtx);
      slog("[out %s] connect failed: %s\n", so->name, e);
      rtmp_close(r);
      int wait = backoff_s[attempt < 4 ? attempt : 4];
      attempt++;
      for (int i = 0; i < wait * 10; i++) {
        pthread_mutex_lock(&so->mtx);
        stop = so->stop;
        pthread_mutex_unlock(&so->mtx);
        if (stop) break;
        usleep(100 * 1000);
      }
      continue;
    }
    if (send_headers(so, r) < 0) {
      slog("[out %s] sending headers failed: %s\n", so->name, rtmp_error(r));
      rtmp_close(r);
      continue;
    }
    pthread_mutex_lock(&so->mtx);
    free_queue_locked(so);   /* nothing stale goes out after a gap */
    so->drop_video = 1;      /* resume at a keyframe */
    so->connected = 1;
    so->st.connected = 1;
    so->st.tls = rtmp_is_tls(r);
    if (so->ever_connected) so->st.reconnects++;
    so->ever_connected = 1;
    pthread_mutex_unlock(&so->mtx);
    if (so->want_key) so->want_key(so->ctx);
    attempt = 0;
    slog("[out %s] connected (%s)\n", so->name, rtmp_is_tls(r) ? "RTMPS" : "RTMP");

    /* ---- send loop ---- */
    while (1) {
      pthread_mutex_lock(&so->mtx);
      while (!so->head && !so->stop) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&so->cv, &so->mtx, &ts);
        if (!so->head) break;
      }
      if (so->stop) {
        pthread_mutex_unlock(&so->mtx);
        break;
      }
      msg_t *m = so->head;
      if (m) {
        so->head = m->next;
        if (!so->head) so->tail = NULL;
        so->q_bytes -= m->len;
      }
      so->st.queue_ms = queue_ms_locked(so);
      pthread_mutex_unlock(&so->mtx);

      int rc = m ? rtmp_send(r, m->type, m->ts, m->data, m->len) : rtmp_pump(r);
      free(m);
      pthread_mutex_lock(&so->mtx);
      so->st.bytes_sent = so->sent_before + rtmp_bytes_sent(r);
      pthread_mutex_unlock(&so->mtx);
      if (rc < 0) break;
    }

    pthread_mutex_lock(&so->mtx);
    so->connected = 0;
    so->st.connected = 0;
    stop = so->stop;
    if (!stop) snprintf(so->st.last_error, sizeof so->st.last_error, "%s", rtmp_error(r));
    free_queue_locked(so);
    so->sent_before += rtmp_bytes_sent(r);
    pthread_mutex_unlock(&so->mtx);
    if (!stop) slog("[out %s] connection lost: %s; reconnecting\n", so->name, rtmp_error(r));
    rtmp_close(r);
  }
  return NULL;
}

stream_out_t *stream_out_start(const char *name, const char *url, const char *key, keyframe_fn want_key,
                               void *ctx) {
  stream_out_t *so = calloc(1, sizeof *so);
  if (!so) return NULL;
  snprintf(so->name, sizeof so->name, "%s", name ? name : "rtmp");
  snprintf(so->url, sizeof so->url, "%s", url);
  snprintf(so->key, sizeof so->key, "%s", key);
  so->want_key = want_key;
  so->ctx = ctx;
  so->drop_video = 1;
  pthread_mutex_init(&so->mtx, NULL);
  pthread_cond_init(&so->cv, NULL);
  if (pthread_create(&so->thr, NULL, sender, so) != 0) {
    free(so);
    return NULL;
  }
  return so;
}

void stream_out_stats(stream_out_t *so, stream_out_stats_t *st) {
  pthread_mutex_lock(&so->mtx);
  *st = so->st;
  st->queue_ms = queue_ms_locked(so);
  pthread_mutex_unlock(&so->mtx);
}

void stream_out_stop(stream_out_t *so) {
  if (!so) return;
  pthread_mutex_lock(&so->mtx);
  so->stop = 1;
  pthread_cond_signal(&so->cv);
  pthread_mutex_unlock(&so->mtx);
  pthread_join(so->thr, NULL);
  free_queue_locked(so);
  free(so->meta.data);
  free(so->vseq.data);
  free(so->aseq.data);
  memset(so->key, 0, sizeof so->key);
  pthread_mutex_destroy(&so->mtx);
  pthread_cond_destroy(&so->cv);
  free(so);
}
