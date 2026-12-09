#include "https.h"

#include "tls.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

void url_encode(const char *in, char *out, size_t cap) {
  static const char hex[] = "0123456789ABCDEF";
  size_t o = 0;
  for (; *in && o + 4 < cap; in++) {
    unsigned char c = (unsigned char)*in;
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
        c == '_' || c == '.' || c == '~') {
      out[o++] = (char)c;
    } else {
      out[o++] = '%';
      out[o++] = hex[c >> 4];
      out[o++] = hex[c & 15];
    }
  }
  out[o] = 0;
}

static int write_all(tls_t *t, const char *p, size_t len) {
  while (len) {
    int n = tls_write(t, p, len);
    if (n < 0) return -1;
    if (n == 0) continue; /* blocking socket: shouldn't happen */
    p += n;
    len -= (size_t)n;
  }
  return 0;
}

/* Decode a chunked body in place. Returns new length. */
static size_t dechunk(char *b, size_t len) {
  size_t in = 0, out = 0;
  while (in < len) {
    char *end;
    unsigned long n = strtoul(b + in, &end, 16);
    char *crlf = strstr(b + in, "\r\n");
    if (!crlf) break;
    in = (size_t)(crlf - b) + 2;
    if (n == 0 || in + n > len) break;
    memmove(b + out, b + in, n);
    out += n;
    in += n + 2;
    (void)end;
  }
  b[out] = 0;
  return out;
}

int https_request(const char *method, const char *host, const char *path,
                  const char *extra_headers, const char *content_type, const char *req_body,
                  char **body, char *err, size_t errcap) {
  if (body) *body = NULL;
  err[0] = 0;

  struct addrinfo hints, *res = NULL;
  memset(&hints, 0, sizeof hints);
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
    snprintf(err, errcap, "DNS lookup failed for %s", host);
    return -1;
  }
  struct sockaddr_in sa = *(struct sockaddr_in *)res->ai_addr;
  freeaddrinfo(res);
  sa.sin_port = htons(443);
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  struct timeval tv = {.tv_sec = 15};
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
    snprintf(err, errcap, "cannot connect to %s", host);
    close(fd);
    return -1;
  }
  tls_t *t = tls_connect(fd, host, err, errcap);
  if (!t) {
    close(fd);
    return -1;
  }

  size_t blen = req_body ? strlen(req_body) : 0;
  size_t hcap = 1024 + (extra_headers ? strlen(extra_headers) : 0) + strlen(path);
  char *req = malloc(hcap);
  int status = -1;
  char *buf = NULL;
  if (!req) goto out;
  int hl = snprintf(req, hcap,
                    "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: ps5-twitch-ng/1\r\nAccept: application/json\r\n"
                    "Connection: close\r\n%s",
                    method, path, host, extra_headers ? extra_headers : "");
  if (req_body || !strcmp(method, "POST") || !strcmp(method, "PATCH") || !strcmp(method, "PUT"))
    hl += snprintf(req + hl, hcap - (size_t)hl, "Content-Type: %s\r\nContent-Length: %zu\r\n",
                   content_type ? content_type : "application/json", blen);
  hl += snprintf(req + hl, hcap - (size_t)hl, "\r\n");
  if (write_all(t, req, (size_t)hl) < 0 || (blen && write_all(t, req_body, blen) < 0)) {
    snprintf(err, errcap, "send failed");
    goto out;
  }

  size_t cap = 16384, len = 0;
  buf = malloc(cap + 1);
  if (!buf) goto out;
  while (1) {
    if (len == cap) {
      if (cap >= (4u << 20)) break;
      cap *= 2;
      char *nb = realloc(buf, cap + 1);
      if (!nb) break;
      buf = nb;
    }
    int n = tls_read(t, buf + len, cap - len);
    if (n <= 0) break;
    len += (size_t)n;
  }
  buf[len] = 0;
  if (len < 12 || strncmp(buf, "HTTP/1.", 7)) {
    snprintf(err, errcap, "bad HTTP response");
    goto out;
  }
  status = atoi(buf + 9);
  char *hend = strstr(buf, "\r\n\r\n");
  if (body && hend) {
    size_t off = (size_t)(hend + 4 - buf), blen2 = len - off;
    int chunked = 0;
    for (char *h = buf; h < hend; h = strstr(h, "\r\n") + 2) {
      if (!strncasecmp(h, "Transfer-Encoding:", 18) && strstr(h, "chunked") && strstr(h, "chunked") < strstr(h, "\r\n"))
        chunked = 1;
      if (!strstr(h, "\r\n")) break;
    }
    memmove(buf, buf + off, blen2);
    buf[blen2] = 0;
    if (chunked) dechunk(buf, blen2);
    *body = buf;
    buf = NULL;
  }
out:
  free(req);
  free(buf);
  tls_close(t);
  close(fd);
  return status;
}
