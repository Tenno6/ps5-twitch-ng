#ifndef HTTPS_H
#define HTTPS_H

#include <stddef.h>

/* Blocking HTTPS/1.1 request over common/tls (certificate + host checked).
 * extra_headers: zero or more "Name: value\r\n" lines (may be NULL).
 * Returns the HTTP status (or -1 on connection failure); *body gets a
 * malloc'd, NUL-terminated response body (caller frees; may be NULL). */
int https_request(const char *method, const char *host, const char *path,
                  const char *extra_headers, const char *content_type, const char *req_body,
                  char **body, char *err, size_t errcap);

/* application/x-www-form-urlencoded escaping. */
void url_encode(const char *in, char *out, size_t cap);

#endif
