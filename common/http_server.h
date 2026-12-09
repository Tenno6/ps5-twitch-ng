#ifndef HTTP_SERVER_H
#define HTTP_SERVER_H

#include <stddef.h>

/* Tiny HTTP/1.1 server for the LAN control page. One thread per request
 * (at most 16 at once), Connection: close, bodies up to 64 KB. */

typedef struct {
  char method[8];
  char path[512];   /* without the query */
  char query[1024]; /* after '?', raw */
  char *body;       /* NUL-terminated */
  size_t body_len;
  char remote[64];
} http_req_t;

typedef struct {
  int status;
  const char *content_type;
  char *body;      /* malloc'd; freed by the server */
  size_t body_len;
} http_resp_t;

typedef void (*http_handler_fn)(const http_req_t *req, http_resp_t *resp);

int http_server_start(int port, http_handler_fn fn);

/* Helpers for handlers. */
void http_reply(http_resp_t *r, int status, const char *type, const char *body);
void http_reply_json(http_resp_t *r, int status, char *json_malloced);
/* Read a query parameter (URL-decoded). Returns 0 if found. */
int http_query(const http_req_t *req, const char *name, char *out, size_t cap);

#endif
