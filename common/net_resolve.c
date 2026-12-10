#include "net_resolve.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static char g_fallback[INET_ADDRSTRLEN];

int net_set_dns_fallback(const char *ipv4) {
  struct in_addr a;
  if (ipv4 && ipv4[0] && inet_pton(AF_INET, ipv4, &a) != 1) return -1;
  pthread_mutex_lock(&g_mtx);
  snprintf(g_fallback, sizeof g_fallback, "%s", ipv4 ? ipv4 : "");
  pthread_mutex_unlock(&g_mtx);
  return 0;
}

/* 127.0.0.0/8 or 0.0.0.0: what DNS blockers answer instead of the real host. */
static int blocked_addr(struct in_addr a) {
  uint32_t h = ntohl(a.s_addr);
  return h == 0 || (h >> 24) == 127;
}

/* Skip a (possibly compressed) name at p; returns the offset after it or -1. */
static int skip_name(const uint8_t *m, int len, int p) {
  for (int hops = 0; hops < 128; hops++) {
    if (p >= len) return -1;
    uint8_t c = m[p];
    if (c == 0) return p + 1;
    if ((c & 0xc0) == 0xc0) return p + 2 <= len ? p + 2 : -1; /* pointer ends the name */
    if (c & 0xc0) return -1;
    p += 1 + c;
  }
  return -1;
}

int net_dns_query_a(const char *server_ipv4, const char *host, struct in_addr *out, int max, int timeout_ms) {
  struct sockaddr_in sa;
  memset(&sa, 0, sizeof sa);
  sa.sin_family = AF_INET;
  sa.sin_port = htons(53);
  if (inet_pton(AF_INET, server_ipv4, &sa.sin_addr) != 1) return -1;

  /* query: header + QNAME + QTYPE A + QCLASS IN */
  uint8_t q[300];
  size_t hl = strlen(host);
  if (hl == 0 || hl > 253) return -1;
  uint16_t id = (uint16_t)((unsigned)rand() ^ (unsigned)time(NULL));
  memset(q, 0, 12);
  q[0] = (uint8_t)(id >> 8);
  q[1] = (uint8_t)id;
  q[2] = 0x01; /* RD: recursion desired */
  q[5] = 1;    /* QDCOUNT = 1 */
  size_t n = 12;
  const char *s = host;
  while (*s) {
    const char *dot = strchr(s, '.');
    size_t l = dot ? (size_t)(dot - s) : strlen(s);
    if (l == 0 || l > 63 || n + 1 + l + 5 > sizeof q) return -1;
    q[n++] = (uint8_t)l;
    memcpy(q + n, s, l);
    n += l;
    s += l;
    if (*s == '.') s++;
  }
  q[n++] = 0;
  q[n++] = 0; q[n++] = 1; /* A */
  q[n++] = 0; q[n++] = 1; /* IN */

  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return -1;
  struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  int found = -1;
  for (int attempt = 0; attempt < 2 && found < 0; attempt++) {
    if (sendto(fd, q, n, 0, (struct sockaddr *)&sa, sizeof sa) != (ssize_t)n) continue;
    uint8_t m[1500];
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t r = recvfrom(fd, m, sizeof m, 0, (struct sockaddr *)&from, &fl);
    if (r < 12) continue;
    int len = (int)r;
    if (from.sin_addr.s_addr != sa.sin_addr.s_addr) continue;
    if (m[0] != q[0] || m[1] != q[1]) continue;    /* not our answer */
    if (!(m[2] & 0x80) || (m[3] & 0x0f) != 0) {    /* not a response, or an error code */
      found = 0;
      break;
    }
    int qd = (m[4] << 8) | m[5], an = (m[6] << 8) | m[7];
    int p = 12;
    for (int i = 0; i < qd && p >= 0; i++) {
      p = skip_name(m, len, p);
      if (p >= 0) p += 4;
    }
    found = 0;
    for (int i = 0; i < an && p >= 0 && p <= len; i++) {
      p = skip_name(m, len, p);
      if (p < 0 || p + 10 > len) break;
      int type = (m[p] << 8) | m[p + 1], cls = (m[p + 2] << 8) | m[p + 3];
      int rdlen = (m[p + 8] << 8) | m[p + 9];
      p += 10;
      if (p + rdlen > len) break;
      if (type == 1 && cls == 1 && rdlen == 4 && found < max) memcpy(&out[found++], m + p, 4);
      p += rdlen;
    }
  }
  close(fd);
  return found;
}

int net_resolve4(const char *host, struct in_addr *out, char *via, size_t via_cap, char *err, size_t err_cap) {
  if (via && via_cap) via[0] = 0;
  if (err && err_cap) err[0] = 0;
  /* a literal address needs no lookup */
  if (inet_pton(AF_INET, host, out) == 1) {
    if (via) snprintf(via, via_cap, "literal");
    return 0;
  }
  struct addrinfo hints, *res = NULL;
  memset(&hints, 0, sizeof hints);
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  int sys_ok = getaddrinfo(host, NULL, &hints, &res) == 0 && res;
  struct in_addr sys = {0};
  if (sys_ok) sys = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
  if (res) freeaddrinfo(res);
  if (sys_ok && !blocked_addr(sys)) {
    *out = sys;
    if (via) snprintf(via, via_cap, "system");
    return 0;
  }

  char fb[INET_ADDRSTRLEN];
  pthread_mutex_lock(&g_mtx);
  snprintf(fb, sizeof fb, "%s", g_fallback);
  pthread_mutex_unlock(&g_mtx);
  char sysip[INET_ADDRSTRLEN] = "";
  if (sys_ok) inet_ntop(AF_INET, &sys, sysip, sizeof sysip);
  if (!fb[0]) {
    if (sys_ok)
      snprintf(err, err_cap,
               "%s points to %s on this PS5's DNS (blocked, e.g. for Y2JB). Set a DNS server for streaming on the "
               "Setup tab",
               host, sysip);
    else
      snprintf(err, err_cap, "DNS lookup failed for %s", host);
    return -1;
  }
  struct in_addr a[8];
  int k = net_dns_query_a(fb, host, a, 8, 2000);
  for (int i = 0; i < k; i++) {
    if (blocked_addr(a[i])) continue;
    *out = a[i];
    if (via) snprintf(via, via_cap, "DNS %s", fb);
    return 0;
  }
  snprintf(err, err_cap, "%s: %s%s%s, and the streaming DNS server %s %s", host, sys_ok ? "PS5 DNS says " : "",
           sys_ok ? sysip : "PS5 DNS lookup failed", sys_ok ? " (blocked)" : "", fb,
           k < 0 ? "did not answer" : k == 0 ? "had no address for it" : "also blocks it");
  return -1;
}
