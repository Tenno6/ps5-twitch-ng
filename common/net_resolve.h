#ifndef NET_RESOLVE_H
#define NET_RESOLVE_H

#include <netinet/in.h>
#include <stddef.h>

/* Host name -> IPv4 for the streaming connections.
 *
 * Asks the console's normal resolver first. If that fails, or answers with a
 * loopback / unspecified address (127.x.x.x, 0.0.0.0), and a fallback DNS
 * server is set, it asks that server directly (plain DNS over UDP, port 53).
 *
 * Why: PS5 jailbreaks that use the YouTube app (Y2JB) point youtube.com and
 * its subdomains at 127.0.0.1 in DNS, which also blocks the YouTube ingest
 * server (a.rtmps.youtube.com). Only this lookup goes to the fallback server;
 * the rest of the console keeps its DNS, so the jailbreak stays protected. */

/* "" or NULL turns the fallback off. Must be a dotted IPv4 address. */
int net_set_dns_fallback(const char *ipv4); /* 0 ok, -1 not an IPv4 address */

/* 0 ok: *out holds the address, via ("system" or the fallback's IP) says
 * where it came from. -1: err explains (including the Y2JB case). */
int net_resolve4(const char *host, struct in_addr *out, char *via, size_t via_cap, char *err, size_t err_cap);

/* One A-record query straight to a DNS server (exposed for tests).
 * Returns how many addresses it put in out (0..max), or -1 on error. */
int net_dns_query_a(const char *server_ipv4, const char *host, struct in_addr *out, int max, int timeout_ms);

#endif
