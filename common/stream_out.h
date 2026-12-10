#ifndef STREAM_OUT_H
#define STREAM_OUT_H

#include <stddef.h>
#include <stdint.h>

/* Send queue + sender thread between av_mux and the RTMP connection.
 * - stream_out_sink() (an flv_sink_fn) only copies the tag into a queue, so
 *   capture threads never wait on the network.
 * - Congestion: when the queue holds more than ~1 s of media, new video is
 *   dropped until the next keyframe (one is requested); audio is kept.
 * - The sender reconnects with backoff (2, 4, 8, 15, 30 s) after a drop. On
 *   every (re)connect it first sends the cached metadata and AVC / AAC
 *   sequence headers, discards stale queued media, and waits for a fresh
 *   keyframe. */

typedef struct stream_out stream_out_t;

typedef void (*keyframe_fn)(void *ctx);

/* name labels log lines (e.g. "twitch", "youtube"). */
stream_out_t *stream_out_start(const char *name, const char *url, const char *key, keyframe_fn want_key,
                               void *ctx);

/* flv_sink_fn-compatible. ctx = stream_out_t*. Never blocks on the network. */
int stream_out_sink(void *so, int type, uint32_t ts_ms, const uint8_t *body, size_t len);

typedef struct {
  int connected;
  int tls;
  long reconnects;
  long video_dropped;
  long audio_dropped;
  long queue_ms;
  uint64_t bytes_sent;
  char last_error[160];
} stream_out_stats_t;

void stream_out_stats(stream_out_t *so, stream_out_stats_t *st);

/* Stop the sender, close the connection, free everything. */
void stream_out_stop(stream_out_t *so);

#endif
