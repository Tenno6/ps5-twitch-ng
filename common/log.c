/* slog() to stdout + a log file, and console notifications. The notification
 * request struct follows geodox/ps5-discord-ng (MIT, see
 * common/LICENSE.ps5-discord-ng). */
#include "stream_log.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef struct notify_request {
  char useless1[45];
  char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);

static FILE *g_log;
static pthread_mutex_t g_log_mtx = PTHREAD_MUTEX_INITIALIZER;

void log_open(const char *path) { g_log = fopen(path, "w"); }

void log_close(void) {
  pthread_mutex_lock(&g_log_mtx);
  if (g_log) fclose(g_log);
  g_log = NULL;
  pthread_mutex_unlock(&g_log_mtx);
}

void slog(const char *fmt, ...) {
  va_list ap;
  pthread_mutex_lock(&g_log_mtx);
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  if (g_log) {
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fflush(g_log);
  }
  pthread_mutex_unlock(&g_log_mtx);
}

void notify(const char *fmt, ...) {
  notify_request_t req;
  va_list ap;
  memset(&req, 0, sizeof req);
  va_start(ap, fmt);
  vsnprintf(req.message, sizeof req.message, fmt, ap);
  va_end(ap);
  sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
}
