#include "http_server.h"

#include "stream_log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define MAX_HDR 16384
#define MAX_BODY 65536
#define MAX_ACTIVE 16

static http_handler_fn g_fn;
static int g_listen = -1;
static int g_port;
static volatile int g_active;
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;

void http_reply(http_resp_t *r, int status, const char *type, const char *body) {
  r->status = status;
  r->content_type = type;
  r->body_len = body ? strlen(body) : 0;
  r->body = malloc(r->body_len + 1);
  if (r->body) memcpy(r->body, body ? body : "", r->body_len + 1);
}

void http_reply_json(http_resp_t *r, int status, char *json) {
  r->status = status;
  r->content_type = "application/json";
  r->body = json;
  r->body_len = json ? strlen(json) : 0;
}

static int hexv(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

int http_query(const http_req_t *req, const char *name, char *out, size_t cap) {
  size_t nl = strlen(name);
  const char *p = req->query;
  while (*p) {
    const char *amp = strchr(p, '&');
    size_t seg = amp ? (size_t)(amp - p) : strlen(p);
    if (seg > nl && !strncmp(p, name, nl) && p[nl] == '=') {
      size_t o = 0;
      for (size_t i = nl + 1; i < seg && o + 1 < cap; i++) {
        if (p[i] == '+') out[o++] = ' ';
        else if (p[i] == '%' && i + 2 < seg && hexv(p[i + 1]) >= 0 && hexv(p[i + 2]) >= 0) {
          out[o++] = (char)(hexv(p[i + 1]) * 16 + hexv(p[i + 2]));
          i += 2;
        } else out[o++] = p[i];
      }
      out[o] = 0;
      return 0;
    }
    if (!amp) break;
    p = amp + 1;
  }
  out[0] = 0;
  return -1;
}

static const char *reason(int s) {
  switch (s) {
  case 200: return "OK";
  case 204: return "No Content";
  case 400: return "Bad Request";
  case 401: return "Unauthorized";
  case 404: return "Not Found";
  case 409: return "Conflict";
  case 413: return "Payload Too Large";
  case 429: return "Too Many Requests";
  case 502: return "Bad Gateway";
  case 503: return "Service Unavailable";
  default: return s < 400 ? "OK" : "Error";
  }
}

static void send_all(int fd, const char *p, size_t n) {
  while (n) {
    ssize_t w = send(fd, p, n, 0);
    if (w <= 0) return;
    p += w;
    n -= (size_t)w;
  }
}

static void *conn_thread(void *arg) {
  int fd = (int)(intptr_t)arg;
  char *hdr = malloc(MAX_HDR + 1);
  http_req_t req;
  http_resp_t resp;
  memset(&req, 0, sizeof req);
  memset(&resp, 0, sizeof resp);
  size_t len = 0;
  char *hend = NULL;

  struct timeval tv = {.tv_sec = 10};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  struct sockaddr_in peer;
  socklen_t pl = sizeof peer;
  if (getpeername(fd, (struct sockaddr *)&peer, &pl) == 0)
    inet_ntop(AF_INET, &peer.sin_addr, req.remote, sizeof req.remote);

  if (!hdr) goto done;
  while (len < MAX_HDR) {
    ssize_t n = recv(fd, hdr + len, MAX_HDR - len, 0);
    if (n <= 0) goto done;
    len += (size_t)n;
    hdr[len] = 0;
    if ((hend = strstr(hdr, "\r\n\r\n")) != NULL) break;
  }
  if (!hend) goto done;

  char target[1600] = "";
  if (sscanf(hdr, "%7s %1599s", req.method, target) != 2) goto done;
  char *q = strchr(target, '?');
  if (q) {
    *q = 0;
    snprintf(req.query, sizeof req.query, "%s", q + 1);
  }
  snprintf(req.path, sizeof req.path, "%s", target);

  size_t clen = 0;
  for (char *h = hdr; h && h < hend; h = strstr(h, "\r\n")) {
    h += 2;
    if (!strncasecmp(h, "Content-Length:", 15)) clen = (size_t)strtoul(h + 15, NULL, 10);
  }
  if (clen > MAX_BODY) {
    http_reply(&resp, 413, "text/plain", "too large");
    goto respond;
  }
  req.body = malloc(clen + 1);
  if (!req.body) goto done;
  size_t have = len - (size_t)(hend + 4 - hdr);
  if (have > clen) have = clen;
  memcpy(req.body, hend + 4, have);
  while (have < clen) {
    ssize_t n = recv(fd, req.body + have, clen - have, 0);
    if (n <= 0) goto done;
    have += (size_t)n;
  }
  req.body[clen] = 0;
  req.body_len = clen;

  g_fn(&req, &resp);
  if (!resp.status) http_reply(&resp, 404, "text/plain", "not found");

respond: {
  char h[512];
  int hl = snprintf(h, sizeof h,
                    "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                    "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
                    "Connection: close\r\n\r\n",
                    resp.status, reason(resp.status), resp.content_type ? resp.content_type : "text/plain",
                    resp.body_len);
  send_all(fd, h, (size_t)hl);
  if (resp.body_len && strcmp(req.method, "HEAD")) send_all(fd, resp.body, resp.body_len);
}
done:
  free(resp.body);
  free(req.body);
  free(hdr);
  close(fd);
  pthread_mutex_lock(&g_mtx);
  g_active--;
  pthread_mutex_unlock(&g_mtx);
  return NULL;
}

static int open_listen(int port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in sa;
  memset(&sa, 0, sizeof sa);
  sa.sin_family = AF_INET;
  sa.sin_port = htons((uint16_t)port);
  sa.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(fd, 16) < 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static int64_t now_ms(clockid_t c) {
  struct timespec ts;
  clock_gettime(c, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Rest mode takes the network down and leaves sockets opened before it dead,
 * so the page would never come back. Close the port and open it again, once a
 * second until it works. */
static void reopen_listen(const char *why) {
  slog("[http] port %d stopped working (%s), reopening\n", g_port, why);
  if (g_listen >= 0) close(g_listen);
  g_listen = -1;
  while ((g_listen = open_listen(g_port)) < 0) sleep(1);
  slog("[http] control page back on port %d\n", g_port);
}

static void handle_conn(int fd) {
  pthread_mutex_lock(&g_mtx);
  int busy = g_active >= MAX_ACTIVE;
  if (!busy) g_active++;
  pthread_mutex_unlock(&g_mtx);
  if (busy) {
    static const char r[] = "HTTP/1.1 503 Busy\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    send_all(fd, r, sizeof r - 1);
    close(fd);
    return;
  }
  pthread_t t;
  pthread_attr_t at;
  pthread_attr_init(&at);
  pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&at, 512 * 1024);
  if (pthread_create(&t, &at, conn_thread, (void *)(intptr_t)fd) != 0) {
    close(fd);
    pthread_mutex_lock(&g_mtx);
    g_active--;
    pthread_mutex_unlock(&g_mtx);
  }
  pthread_attr_destroy(&at);
}

static void *accept_thread(void *arg) {
  (void)arg;
  int64_t last_wall = now_ms(CLOCK_REALTIME), last_mono = now_ms(CLOCK_MONOTONIC);
  int fails = 0;
  while (1) {
    /* Wake at least once a second, so a freeze (rest mode) is noticed even
     * if the dead socket never reports anything. */
    struct pollfd p = {.fd = g_listen, .events = POLLIN};
    int pr = poll(&p, 1, 1000);
    int64_t wall = now_ms(CLOCK_REALTIME), mono = now_ms(CLOCK_MONOTONIC);
    int64_t gap = wall - last_wall > mono - last_mono ? wall - last_wall : mono - last_mono;
    last_wall = wall;
    last_mono = mono;
    if (gap > 10000) {
      reopen_listen("woke after a pause, probably rest mode");
      fails = 0;
      continue;
    }
    if (pr < 0) {
      if (errno != EINTR && ++fails >= 10) { reopen_listen("poll failed"); fails = 0; }
      continue;
    }
    if (pr == 0) continue;
    if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) {
      reopen_listen("socket error");
      fails = 0;
      continue;
    }
    int fd = accept(g_listen, NULL, NULL);
    if (fd < 0) {
      /* Per-connection hiccups are normal; a run of failures is not. */
      if (errno == EINTR || errno == EAGAIN || errno == ECONNABORTED) continue;
      if (++fails >= 10) { reopen_listen("accept failed"); fails = 0; }
      else usleep(100 * 1000);
      continue;
    }
    fails = 0;
    handle_conn(fd);
  }
  return NULL;
}

int http_server_start(int port, http_handler_fn fn) {
  g_fn = fn;
  g_port = port;
  g_listen = open_listen(port);
  if (g_listen < 0) {
    slog("[http] cannot listen on port %d\n", port);
    return -1;
  }
  pthread_t t;
  pthread_create(&t, NULL, accept_thread, NULL);
  pthread_detach(t);
  slog("[http] control page on port %d\n", port);
  return 0;
}
