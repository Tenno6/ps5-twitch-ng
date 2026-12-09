#include "rtmp.h"

#include "stream_log.h"
#include "tls.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define OUT_CHUNK 4096
#define CSID_CTRL 2
#define CSID_CMD 3
#define CSID_AUDIO 4
#define CSID_DATA 5
#define CSID_VIDEO 6
#define MAX_CSID 64
#define IO_TIMEOUT_MS 10000
#define INBUF 65536

typedef struct {
  uint32_t len;
  uint8_t type;
  int ext;
  uint8_t *buf;
  uint32_t have;
} in_cs_t;

struct rtmp {
  int fd;
  tls_t *tls;
  int dead;
  char err[160];
  char app[128], tcurl[300];
  uint32_t stream_id;
  uint64_t sent;

  uint8_t in[INBUF];
  size_t in_len;
  uint32_t in_chunk, win_ack, recv_bytes, last_ack;
  in_cs_t ics[MAX_CSID];

  int got_connect, got_stream, got_publish;
  double created_stream;
};

static void be16(uint8_t *p, uint32_t v) { p[0] = v >> 8; p[1] = v; }
static void be24(uint8_t *p, uint32_t v) { p[0] = v >> 16; p[1] = v >> 8; p[2] = v; }
static void be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void le32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint32_t rbe24(const uint8_t *p) { return (uint32_t)p[0] << 16 | p[1] << 8 | p[2]; }
static uint32_t rbe32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static long mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void set_err(rtmp_t *r, const char *msg) {
  if (!r->err[0]) snprintf(r->err, sizeof r->err, "%s", msg);
  r->dead = 1;
}

/* ---------- transport (plain or TLS), non-blocking socket ---------- */

/* Returns bytes moved, 0 if it would block (sets *want), <0 on error. */
static int io_write(rtmp_t *r, const uint8_t *p, size_t len, short *want) {
  if (r->tls) {
    int n = tls_write(r->tls, p, len);
    if (n == 0) *want = tls_want(r->tls) == 1 ? POLLIN : POLLOUT;
    return n;
  }
  ssize_t n = send(r->fd, p, len, 0);
  if (n >= 0) return (int)n;
  if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
    *want = POLLOUT;
    return 0;
  }
  return -1;
}

static int io_read(rtmp_t *r, uint8_t *p, size_t len, short *want) {
  if (r->tls) {
    int n = tls_read(r->tls, p, len);
    if (n == 0) *want = tls_want(r->tls) == 2 ? POLLOUT : POLLIN;
    return n;
  }
  ssize_t n = recv(r->fd, p, len, 0);
  if (n > 0) return (int)n;
  if (n == 0) return -1; /* closed */
  if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
    *want = POLLIN;
    return 0;
  }
  return -1;
}

static int write_all(rtmp_t *r, const uint8_t *p, size_t len) {
  long deadline = mono_ms() + IO_TIMEOUT_MS;
  while (len > 0) {
    short want = 0;
    int n = io_write(r, p, len, &want);
    if (n < 0) {
      set_err(r, "connection lost while sending");
      return -1;
    }
    if (n == 0) {
      long left = deadline - mono_ms();
      if (left <= 0) {
        set_err(r, "send timed out (network stalled 10 s)");
        return -1;
      }
      struct pollfd pf = {.fd = r->fd, .events = want};
      poll(&pf, 1, left > 200 ? 200 : (int)left);
      continue;
    }
    p += n;
    len -= (size_t)n;
    r->sent += (uint64_t)n;
  }
  return 0;
}

/* ---------- AMF0 ---------- */

typedef struct {
  uint8_t b[2048];
  size_t n;
} amf_t;

static void amf_str(amf_t *a, const char *s) {
  size_t l = strlen(s);
  a->b[a->n++] = 0x02;
  be16(a->b + a->n, (uint32_t)l);
  memcpy(a->b + a->n + 2, s, l);
  a->n += 2 + l;
}
static void amf_num(amf_t *a, double v) {
  uint64_t bits;
  memcpy(&bits, &v, 8);
  a->b[a->n++] = 0x00;
  for (int i = 7; i >= 0; i--) a->b[a->n++] = (uint8_t)(bits >> (i * 8));
}
static void amf_null(amf_t *a) { a->b[a->n++] = 0x05; }
static void amf_key(amf_t *a, const char *k) {
  size_t l = strlen(k);
  be16(a->b + a->n, (uint32_t)l);
  memcpy(a->b + a->n + 2, k, l);
  a->n += 2 + l;
}
static void amf_obj_start(amf_t *a) { a->b[a->n++] = 0x03; }
static void amf_obj_end(amf_t *a) { a->b[a->n++] = 0; a->b[a->n++] = 0; a->b[a->n++] = 0x09; }

static size_t amf_read_str(const uint8_t *p, size_t len, char *out, size_t cap) {
  if (len < 3 || p[0] != 0x02) return 0;
  size_t l = (size_t)p[1] << 8 | p[2];
  if (3 + l > len) return 0;
  size_t c = l < cap - 1 ? l : cap - 1;
  memcpy(out, p + 3, c);
  out[c] = 0;
  return 3 + l;
}

static double amf_read_num(const uint8_t *p, size_t len, size_t *used) {
  *used = 0;
  if (len < 9 || p[0] != 0x00) return 0;
  uint64_t bits = 0;
  for (int i = 1; i <= 8; i++) bits = bits << 8 | p[i];
  double v;
  memcpy(&v, &bits, 8);
  *used = 9;
  return v;
}

static void amf_find_str(const uint8_t *p, size_t len, const char *key, char *out, size_t cap) {
  size_t kl = strlen(key);
  out[0] = 0;
  for (size_t i = 0; i + 2 + kl + 3 < len; i++) {
    if (((size_t)p[i] << 8 | p[i + 1]) == kl && !memcmp(p + i + 2, key, kl)) {
      if (amf_read_str(p + i + 2 + kl, len - i - 2 - kl, out, cap)) return;
    }
  }
}

/* ---------- chunked message writer ---------- */

static int send_msg(rtmp_t *r, int csid, uint8_t type, uint32_t sid, uint32_t ts,
                    const uint8_t *body, size_t len) {
  uint8_t h[18];
  size_t hn = 0;
  int ext = ts >= 0xffffff;
  if (r->dead) return -1;

  h[hn++] = (uint8_t)csid; /* fmt 0 */
  be24(h + hn, ext ? 0xffffff : ts); hn += 3;
  be24(h + hn, (uint32_t)len); hn += 3;
  h[hn++] = type;
  le32(h + hn, sid); hn += 4;
  if (ext) { be32(h + hn, ts); hn += 4; }
  if (write_all(r, h, hn) < 0) return -1;

  size_t off = 0;
  while (1) {
    size_t n = len - off < OUT_CHUNK ? len - off : OUT_CHUNK;
    if (n && write_all(r, body + off, n) < 0) return -1;
    off += n;
    if (off >= len) break;
    uint8_t c[5];
    size_t cn = 0;
    c[cn++] = (uint8_t)(0xc0 | csid); /* fmt 3 */
    if (ext) { be32(c + cn, ts); cn += 4; }
    if (write_all(r, c, cn) < 0) return -1;
  }
  return 0;
}

/* ---------- incoming ---------- */

static void handle_command(rtmp_t *r, const uint8_t *p, size_t len) {
  char name[64], code[128], desc[160];
  size_t o = amf_read_str(p, len, name, sizeof name), u;
  if (!o) return;
  double txn = amf_read_num(p + o, len - o, &u);
  o += u;
  if (!strcmp(name, "_result")) {
    if (txn == 1) {
      r->got_connect = 1;
    } else if (txn == 4) {
      if (o < len && p[o] == 0x05) o++;
      double sid = amf_read_num(p + o, len - o, &u);
      if (u) {
        r->created_stream = sid;
        r->got_stream = 1;
      }
    }
  } else if (!strcmp(name, "_error")) {
    amf_find_str(p, len, "description", desc, sizeof desc);
    slog("[rtmp] server error (step %.0f): %s\n", txn, desc[0] ? "see server" : "unknown");
    if (txn == 1 || txn == 4 || txn == 5) set_err(r, "server rejected the request");
  } else if (!strcmp(name, "onStatus")) {
    amf_find_str(p, len, "code", code, sizeof code);
    slog("[rtmp] status: %s\n", code);
    if (!strcmp(code, "NetStream.Publish.Start")) r->got_publish = 1;
    else if (strstr(code, "Failed") || strstr(code, "BadName") || strstr(code, "Rejected"))
      set_err(r, "publish refused by server (check the stream key)");
  }
}

static void handle_message(rtmp_t *r, uint8_t type, const uint8_t *p, uint32_t len) {
  switch (type) {
  case 1:
    if (len >= 4) r->in_chunk = rbe32(p) & 0x7fffffff;
    break;
  case 5:
    if (len >= 4) r->win_ack = rbe32(p);
    break;
  case 4:
    if (len >= 6 && ((p[0] << 8) | p[1]) == 6) {
      uint8_t pong[6] = {0, 7, p[2], p[3], p[4], p[5]};
      send_msg(r, CSID_CTRL, 4, 0, 0, pong, 6);
    }
    break;
  case 20:
    handle_command(r, p, len);
    break;
  default:
    break;
  }
}

/* Parse as many complete chunks from r->in as possible. */
static int parse_input(rtmp_t *r) {
  size_t pos = 0;
  while (1) {
    const uint8_t *b = r->in + pos;
    size_t avail = r->in_len - pos, need = 1;
    if (avail < 1) break;
    int fmt = b[0] >> 6;
    uint32_t csid = b[0] & 0x3f;
    size_t bh = 1;
    if (csid == 0) { need = 2; if (avail < need) break; csid = 64 + b[1]; bh = 2; }
    else if (csid == 1) { need = 3; if (avail < need) break; csid = 64 + b[1] + b[2] * 256; bh = 3; }
    if (csid >= MAX_CSID) { set_err(r, "unsupported chunk stream from server"); return -1; }
    in_cs_t *cs = &r->ics[csid];
    static const size_t hlen[4] = {11, 7, 3, 0};
    need = bh + hlen[fmt];
    if (avail < need) break;
    const uint8_t *h = b + bh;
    int ext = cs->ext;
    uint32_t len = cs->len;
    uint8_t type = cs->type;
    if (fmt <= 2) ext = rbe24(h) == 0xffffff;
    if (fmt <= 1) { len = rbe24(h + 3); type = h[6]; }
    if (ext) need += 4;
    if (avail < need) break;
    uint32_t have = (fmt == 3) ? cs->have : 0;
    if (fmt != 3 && cs->have) have = 0; /* new message replaces a partial one */
    uint32_t n = len - have;
    if (n > r->in_chunk) n = r->in_chunk;
    if (avail < need + n) break;

    /* Commit the chunk. */
    cs->ext = ext;
    cs->len = len;
    cs->type = type;
    if (have == 0) {
      free(cs->buf);
      cs->buf = malloc(len ? len : 1);
      if (!cs->buf) { set_err(r, "out of memory"); return -1; }
    }
    memcpy(cs->buf + have, b + need, n);
    cs->have = have + n;
    pos += need + n;
    if (cs->have >= cs->len) {
      handle_message(r, cs->type, cs->buf, cs->len);
      cs->have = 0;
    }
  }
  if (pos) {
    memmove(r->in, r->in + pos, r->in_len - pos);
    r->in_len -= pos;
  }
  if (r->in_len == sizeof r->in) { set_err(r, "oversized message from server"); return -1; }
  return 0;
}

int rtmp_pump(rtmp_t *r) {
  if (r->dead) return -1;
  for (int i = 0; i < 16; i++) {
    short want = 0;
    int n = io_read(r, r->in + r->in_len, sizeof r->in - r->in_len, &want);
    if (n < 0) {
      set_err(r, "server closed the connection");
      return -1;
    }
    if (n == 0) break;
    r->in_len += (size_t)n;
    r->recv_bytes += (uint32_t)n;
    if (parse_input(r) < 0) return -1;
  }
  if (r->win_ack && r->recv_bytes - r->last_ack >= r->win_ack / 2) {
    uint8_t ack[4];
    be32(ack, r->recv_bytes);
    r->last_ack = r->recv_bytes;
    send_msg(r, CSID_CTRL, 3, 0, 0, ack, 4);
  }
  return r->dead ? -1 : 0;
}

static int wait_for(rtmp_t *r, int *flag, int ms) {
  long end = mono_ms() + ms;
  while (!*flag && !r->dead && mono_ms() < end) {
    struct pollfd pf = {.fd = r->fd, .events = POLLIN};
    poll(&pf, 1, 50);
    if (rtmp_pump(r) < 0) break;
  }
  return *flag ? 0 : -1;
}

/* Blocking exact read used only for the handshake. */
static int read_exact(rtmp_t *r, uint8_t *p, size_t len) {
  long end = mono_ms() + IO_TIMEOUT_MS;
  while (len > 0) {
    short want = 0;
    int n = io_read(r, p, len, &want);
    if (n < 0) return -1;
    if (n == 0) {
      if (mono_ms() > end) return -1;
      struct pollfd pf = {.fd = r->fd, .events = want};
      poll(&pf, 1, 200);
      continue;
    }
    p += n;
    len -= (size_t)n;
  }
  return 0;
}

/* ---------- connect + publish ---------- */

static int parse_url(const char *url, int *tls, char *host, size_t hcap, int *port, char *app,
                     size_t acap) {
  const char *p = url;
  if (!strncmp(p, "rtmps://", 8)) { *tls = 1; p += 8; *port = 443; }
  else if (!strncmp(p, "rtmp://", 7)) { *tls = 0; p += 7; *port = 1935; }
  else return -1;
  const char *slash = strchr(p, '/');
  if (!slash) return -1;
  size_t hl = (size_t)(slash - p);
  char hp[256];
  if (hl >= sizeof hp) return -1;
  memcpy(hp, p, hl);
  hp[hl] = 0;
  char *colon = strchr(hp, ':');
  if (colon) { *colon = 0; *port = atoi(colon + 1); }
  snprintf(host, hcap, "%s", hp);
  snprintf(app, acap, "%s", slash + 1);
  size_t al = strlen(app);
  while (al && app[al - 1] == '/') app[--al] = 0;
  return app[0] ? 0 : -1;
}

rtmp_t *rtmp_publish(const char *url, const char *key) {
  char host[256];
  int port, use_tls;
  rtmp_t *r = calloc(1, sizeof *r);
  if (!r) return NULL;
  r->fd = -1;
  r->in_chunk = 128;

  if (parse_url(url, &use_tls, host, sizeof host, &port, r->app, sizeof r->app) < 0) {
    set_err(r, "bad URL (expected rtmp:// or rtmps://host/app)");
    return r;
  }
  snprintf(r->tcurl, sizeof r->tcurl, "%s://%s:%d/%s", use_tls ? "rtmps" : "rtmp", host, port, r->app);

  struct addrinfo hints, *res = NULL;
  memset(&hints, 0, sizeof hints);
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
    set_err(r, "DNS lookup failed");
    return r;
  }
  struct sockaddr_in sa = *(struct sockaddr_in *)res->ai_addr;
  freeaddrinfo(res);
  sa.sin_port = htons((uint16_t)port);
  char ip[INET_ADDRSTRLEN];
  inet_ntop(AF_INET, &sa.sin_addr, ip, sizeof ip);
  slog("[rtmp] connecting to %s (%s:%d, %s), app '%s'\n", host, ip, port,
       use_tls ? "TLS" : "plain", r->app);

  r->fd = socket(AF_INET, SOCK_STREAM, 0);
  struct timeval tv = {.tv_sec = 10};
  setsockopt(r->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  setsockopt(r->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  int one = 1;
  setsockopt(r->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  int sndbuf = 512 * 1024;
  setsockopt(r->fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
  if (connect(r->fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
    set_err(r, "TCP connect failed");
    return r;
  }
  if (use_tls) {
    char e[160] = "";
    r->tls = tls_connect(r->fd, host, e, sizeof e);
    if (!r->tls) {
      set_err(r, e[0] ? e : "TLS handshake failed");
      return r;
    }
  }
  fcntl(r->fd, F_SETFL, fcntl(r->fd, F_GETFL, 0) | O_NONBLOCK);

  static uint8_t c01[1537], s012[3073];
  c01[0] = 3;
  memset(c01 + 1, 0, 8);
  for (int i = 9; i < 1537; i++) c01[i] = (uint8_t)rand();
  if (write_all(r, c01, sizeof c01) < 0 || read_exact(r, s012, sizeof s012) < 0) {
    r->err[0] = 0;
    set_err(r, "RTMP handshake failed");
    return r;
  }
  if (s012[0] != 3) {
    set_err(r, "not an RTMP server");
    return r;
  }
  if (write_all(r, s012 + 1, 1536) < 0) return r;

  uint8_t cs[4];
  be32(cs, OUT_CHUNK);
  send_msg(r, CSID_CTRL, 1, 0, 0, cs, 4);

  amf_t a = {.n = 0};
  amf_str(&a, "connect");
  amf_num(&a, 1);
  amf_obj_start(&a);
  amf_key(&a, "app"); amf_str(&a, r->app);
  amf_key(&a, "type"); amf_str(&a, "nonprivate");
  amf_key(&a, "flashVer"); amf_str(&a, "FMLE/3.0 (compatible; FMSc/1.0)");
  amf_key(&a, "tcUrl"); amf_str(&a, r->tcurl);
  amf_obj_end(&a);
  send_msg(r, CSID_CMD, 20, 0, 0, a.b, a.n);
  if (wait_for(r, &r->got_connect, 10000) < 0) {
    set_err(r, "no reply to connect");
    return r;
  }
  slog("[rtmp] connect accepted%s\n", r->tls ? " (TLS certificate verified)" : "");

  a.n = 0; amf_str(&a, "releaseStream"); amf_num(&a, 2); amf_null(&a); amf_str(&a, key);
  send_msg(r, CSID_CMD, 20, 0, 0, a.b, a.n);
  a.n = 0; amf_str(&a, "FCPublish"); amf_num(&a, 3); amf_null(&a); amf_str(&a, key);
  send_msg(r, CSID_CMD, 20, 0, 0, a.b, a.n);
  a.n = 0; amf_str(&a, "createStream"); amf_num(&a, 4); amf_null(&a);
  send_msg(r, CSID_CMD, 20, 0, 0, a.b, a.n);
  if (wait_for(r, &r->got_stream, 10000) < 0) {
    set_err(r, "no reply to createStream");
    return r;
  }
  r->stream_id = (uint32_t)r->created_stream;
  slog("[rtmp] stream created; publishing\n");

  a.n = 0; amf_str(&a, "publish"); amf_num(&a, 5); amf_null(&a); amf_str(&a, key); amf_str(&a, "live");
  send_msg(r, CSID_CMD, 20, r->stream_id, 0, a.b, a.n);
  if (wait_for(r, &r->got_publish, 10000) < 0) {
    r->err[0] = 0;
    set_err(r, "server refused to publish (wrong or reset stream key?)");
    return r;
  }
  slog("[rtmp] publishing (stream id %u)\n", r->stream_id);
  return r;
}

int rtmp_send(rtmp_t *r, int type, uint32_t ts, const uint8_t *body, size_t len) {
  int rc;
  if (r->dead) return -1;
  if (type == 18) {
    uint8_t *m = malloc(len + 16);
    if (!m) return -1;
    static const uint8_t pre[16] = {0x02, 0x00, 0x0d, '@', 's', 'e', 't', 'D', 'a', 't', 'a', 'F', 'r', 'a', 'm', 'e'};
    memcpy(m, pre, 16);
    memcpy(m + 16, body, len);
    rc = send_msg(r, CSID_DATA, 18, r->stream_id, ts, m, len + 16);
    free(m);
  } else {
    rc = send_msg(r, type == 8 ? CSID_AUDIO : CSID_VIDEO, (uint8_t)type, r->stream_id, ts, body, len);
  }
  if (rc == 0) rc = rtmp_pump(r);
  return rc;
}

int rtmp_dead(rtmp_t *r) { return r->dead; }
const char *rtmp_error(rtmp_t *r) { return r->err[0] ? r->err : "ok"; }
uint64_t rtmp_bytes_sent(rtmp_t *r) { return r->sent; }
int rtmp_is_tls(rtmp_t *r) { return r->tls != NULL; }

void rtmp_close(rtmp_t *r) {
  if (!r) return;
  if (r->fd >= 0 && !r->dead && r->stream_id) {
    amf_t a = {.n = 0};
    amf_str(&a, "deleteStream"); amf_num(&a, 6); amf_null(&a); amf_num(&a, r->stream_id);
    send_msg(r, CSID_CMD, 20, 0, 0, a.b, a.n);
  }
  if (r->tls) tls_close(r->tls);
  if (r->fd >= 0) close(r->fd);
  for (int i = 0; i < MAX_CSID; i++) free(r->ics[i].buf);
  free(r);
}
