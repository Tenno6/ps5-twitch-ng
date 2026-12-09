#ifndef RTMP_H
#define RTMP_H

#include <stddef.h>
#include <stdint.h>

/* Minimal RTMP / RTMPS publisher: simple handshake, connect /
 * releaseStream / FCPublish / createStream / publish, then audio, video and
 * metadata messages. Single-threaded: only the thread that calls
 * rtmp_publish / rtmp_send / rtmp_pump may touch the object. Incoming
 * messages (pings, acknowledgement windows, status) are handled inside
 * rtmp_send and rtmp_pump. The stream key is never logged. */

typedef struct rtmp rtmp_t;

/* url: rtmp://host[:port]/app or rtmps://host[:port]/app (default ports 1935
 * and 443). key: stream name. Returns NULL only when out of memory; on
 * failure rtmp_dead() is non-zero and rtmp_error() says why. Always
 * rtmp_close(). */
rtmp_t *rtmp_publish(const char *url, const char *key);

/* Send one message: type 8 audio, 9 video, 18 metadata (onMetaData is
 * wrapped in @setDataFrame). Blocks until written (10 s timeout).
 * Returns <0 when the connection is gone. */
int rtmp_send(rtmp_t *r, int type, uint32_t ts_ms, const uint8_t *body, size_t len);

/* Process whatever the server sent (non-blocking). <0 when gone. */
int rtmp_pump(rtmp_t *r);

int rtmp_dead(rtmp_t *r);
const char *rtmp_error(rtmp_t *r);
uint64_t rtmp_bytes_sent(rtmp_t *r);
int rtmp_is_tls(rtmp_t *r);

void rtmp_close(rtmp_t *r);

#endif
