#ifndef STREAM_LOG_H
#define STREAM_LOG_H

/* Minimal stand-in for ps5-discord-ng's stream_log: slog() goes to stdout and
 * to the capture-dump log file opened by log_open(). */
void log_open(const char *path);
void log_close(void);
void log_sync(void); /* flush the log to disk (startup checkpoints) */
void slog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void notify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
