/* streamer: capture -> AAC/FLV -> RTMP(S), with the "Be right back" clip
 * while capture is blocked and automatic reconnects (phase 6 logic, moved out
 * of rtmp-sender/main.c so the control daemon can start and stop it).
 * Log lines go through slog(). The stream key is never logged. */

#include "streamer.h"
#include "focus.h"

#include "av_mux.h"
#include "placeholder.h"
#include "stream_avcap.h"
#include "stream_log.h"
#include "stream_out.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define KEY_EVERY_MS 2000L
#define STATS_EVERY_MS 30000L
#define BLOCKED_PAUSE_MS 500L   /* no real frame for this long -> placeholder */
#define PROBE_EVERY_MS 250L
#define REOPEN_EVERY_MS 2000L

static stream_avcap_cfg_t g_cfg;
static stream_avcap_t *g_cap;              /* swapped only by the video thread, under g_cap_mtx */
static pthread_mutex_t g_cap_mtx = PTHREAD_MUTEX_INITIALIZER;
static av_mux_t g_mux;
static stream_out_t *g_out;
static long g_t0;
static volatile int g_stop;
static volatile int g_key_wanted;
static const char *g_reason = "stopped";
static pthread_t g_ctl;
static pthread_mutex_t g_out_mtx = PTHREAD_MUTEX_INITIALIZER; /* guards g_out for status readers */
static volatile int g_running;
static streamer_cfg_t g_scfg;
static long g_kbps;

static long g_blocked_reads, g_audio_errors, g_audio_reopens, g_pauses, g_cap_reopens;
static long g_placeholder_frames;
static volatile int g_paused;
static volatile int g_brb_manual;     /* "Be right back" button */
static volatile int g_brb_auto = 1;   /* BRB whenever the game isn't in front */
static volatile int g_brb_reason;     /* 0 none, 1 manual, 2 not in game */

/* placeholder pacing (video thread only) */
static long g_ph_base, g_ph_count;
static int g_ph_idx;

static long now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void want_key(void *ctx) {
  (void)ctx;
  g_key_wanted = 1;
}

/* ---------------- video ---------------- */

/* Placeholder frame n of the current pause is due at base + n * 1001/fps ms. */
static long ph_due(void) { return g_ph_base + (g_ph_count * 1001L) / (long)g_cfg.fps; }

static void enter_pause(const char *why) {
  if (g_paused) return;
  g_paused = 1;
  g_pauses++;
  g_ph_idx = 0; /* start on the clip's IDR */
  g_ph_count = 0;
  g_ph_base = now_ms() - g_t0;
  slog("[video] paused at %ld s: %s\n", g_ph_base / 1000, why);
}

static void emit_placeholder(long t) {
  int i = g_ph_idx;
  av_mux_video(&g_mux, t, placeholder_data + placeholder_off[i],
               placeholder_off[i + 1] - placeholder_off[i]);
  av_mux_audio_fill(&g_mux, t);
  g_ph_idx = (i + 1) % PLACEHOLDER_FRAMES;
  g_ph_count++;
  g_placeholder_frames++;
}

/* Close and reopen capture (game closed / fatal read error). Takes the lock
 * the audio thread holds while reading; gives up after 500 ms so the
 * placeholder never stalls. */
static int reopen_capture(void) {
  for (int i = 0; i < 50; i++) {
    if (pthread_mutex_trylock(&g_cap_mtx) == 0) {
      if (g_cap) stream_avcap_close(g_cap);
      g_cap = stream_avcap_open(&g_cfg);
      int ok = g_cap != NULL;
      pthread_mutex_unlock(&g_cap_mtx);
      g_cap_reopens++;
      return ok ? 0 : -1;
    }
    usleep(10 * 1000);
  }
  return -1;
}

/* 1 = manual BRB, 2 = game not in front, 0 = show the game. Checked at most
 * twice a second (the focus query is a system call). */
static int brb_wanted(long t) {
  static long next_check = 0;
  static int not_in_front = 0;
  if (g_brb_manual) return 1;
  if (!g_brb_auto) return 0;
  if (t >= next_check) {
    next_check = t + 500;
    not_in_front = focus_game_in_front() == 0;
  }
  return not_in_front ? 2 : 0;
}

static void *video_thread(void *arg) {
  (void)arg;
  size_t cap = 4 * 1024 * 1024;
  uint8_t *buf = malloc(cap);
  long next_key = 0, last_real = 0, next_probe = 0, next_reopen = 0;
  int cap_dead = g_cap == NULL, need_key = 1;

  if (!buf) return NULL;
  if (cap_dead) enter_pause("capture not available at start");

  while (!g_stop) {
    long t = now_ms() - g_t0;

    if (!g_paused) {
      int w = brb_wanted(t);
      if (w) {
        g_brb_reason = w;
        enter_pause(w == 1 ? "\"Be right back\" switched on" : "game not in front (Home screen or another app)");
        continue;
      }
      if (g_key_wanted || t >= next_key) {
        g_key_wanted = 0;
        stream_avcap_request_keyframe(g_cap);
        next_key = t + KEY_EVERY_MS;
      }
      int key = 0;
      uint64_t pts = 0;
      int n = stream_avcap_read_video(g_cap, buf, cap, &key, &pts);
      t = now_ms() - g_t0;
      if (n > 0) {
        if (need_key && !key) continue;
        need_key = 0;
        last_real = t;
        av_mux_video(&g_mux, t, buf, (size_t)n);
      } else if (n == 0) {
        g_blocked_reads++;
        if (t - last_real > BLOCKED_PAUSE_MS) enter_pause("capture blocked (Home screen or protected scene)");
        else usleep(2000);
      } else {
        slog("[video] read error %#x\n", n);
        cap_dead = 1;
        enter_pause("capture ended (game closed?)");
      }
      continue;
    }

    /* ---- paused: placeholder at 59.94 fps, probe capture in between ---- */
    int brb = brb_wanted(t);
    g_brb_reason = brb;
    if (brb && !cap_dead) {
      /* Game frames still arrive: read and discard them (each read waits for
       * the next frame, ~16.7 ms) so none are stale when we resume. */
      int key = 0;
      uint64_t pts = 0;
      int n = stream_avcap_read_video(g_cap, buf, cap, &key, &pts);
      if (n < 0) cap_dead = 1;
      else if (n == 0) usleep(2000);
      t = now_ms() - g_t0;
    }
    if (t >= ph_due()) {
      emit_placeholder(t);
      if (ph_due() <= t) { /* fell behind (slow probe): skip ahead */
        g_ph_base = t;
        g_ph_count = 0;
      }
      continue;
    }

    if (cap_dead) {
      if (t >= next_reopen) {
        next_reopen = t + REOPEN_EVERY_MS;
        if (reopen_capture() == 0) {
          slog("[video] capture reopened at %ld s\n", t / 1000);
          cap_dead = 0;
          next_probe = 0;
        }
      }
    } else if (!brb && t >= next_probe) {
      next_probe = t + PROBE_EVERY_MS;
      g_key_wanted = 0;
      stream_avcap_request_keyframe(g_cap);
      /* Drain what the encoder has; resume on the first keyframe. */
      for (int tries = 0; tries < 30 && !g_stop; tries++) {
        int key = 0;
        uint64_t pts = 0;
        int n = stream_avcap_read_video(g_cap, buf, cap, &key, &pts);
        if (n < 0) {
          slog("[video] read error %#x while paused\n", n);
          cap_dead = 1;
          break;
        }
        if (n == 0) break;
        if (key) {
          long tt = now_ms() - g_t0;
          slog("[video] resumed at %ld s (%ld placeholder frames so far)\n", tt / 1000, g_placeholder_frames);
          g_paused = 0;
          g_brb_reason = 0;
          need_key = 0;
          last_real = tt;
          next_key = tt + KEY_EVERY_MS;
          av_mux_video(&g_mux, tt, buf, (size_t)n);
          break;
        }
      }
      continue;
    }
    long wait = ph_due() - (now_ms() - g_t0);
    if (wait > 0) usleep((useconds_t)(wait > 5 ? 5 : wait) * 1000);
  }
  free(buf);
  return NULL;
}

/* ---------------- audio ---------------- */

static void *audio_thread(void *arg) {
  (void)arg;
  static float pcm[4096 * 2];
  long next_open = 0;
  int on = 0, consecutive = 0;
  stream_avcap_t *seen = NULL;

  while (!g_stop) {
    long t = now_ms() - g_t0;
    pthread_mutex_lock(&g_cap_mtx);
    stream_avcap_t *c = g_cap;
    if (c != seen) { /* capture was reopened: audio must reopen too */
      seen = c;
      on = 0;
      next_open = 0;
    }
    if (!c) {
      pthread_mutex_unlock(&g_cap_mtx);
      usleep(50 * 1000);
      continue;
    }
    if (!on) {
      if (t < next_open || !stream_avcap_ensure_audio(c)) {
        if (t >= next_open) next_open = t + 2000;
        pthread_mutex_unlock(&g_cap_mtx);
        usleep(50 * 1000);
        continue;
      }
      on = 1;
      slog("[audio] capture on at %ld s\n", t / 1000);
    }
    int n = stream_avcap_read_audio_pcm(c, pcm, 4096, NULL);
    if (n < 0 && ++consecutive >= 3) {
      stream_avcap_reset_audio(c);
      g_audio_reopens++;
      on = 0;
      consecutive = 0;
      next_open = now_ms() - g_t0 + 500;
    }
    pthread_mutex_unlock(&g_cap_mtx);

    if (n < 0) {
      g_audio_errors++;
      if (g_audio_errors <= 10 || g_audio_errors % 100 == 0)
        slog("[audio] read failed: %#x at %ld s (%ld total)\n", n, (now_ms() - g_t0) / 1000, g_audio_errors);
      av_mux_audio_gap(&g_mux);
      usleep(5 * 1000);
      continue;
    }
    consecutive = 0;
    if (g_paused) continue; /* placeholder is up: silence (filled by the video thread) */
    av_mux_audio(&g_mux, now_ms() - g_t0, pcm, n);
  }
  return NULL;
}

/* ---------------- main ---------------- */

static void stats(const char *label, long t) {
  stream_out_stats_t st;
  stream_out_stats(g_out, &st);
  double s = t / 1000.0;
  if (s <= 0) s = 0.001;
  slog("[%s %7.1f s] %s | video %ld frames (%.1f fps) %ld keys %ld re-syncs, %ld placeholder, "
       "%ld pauses, %ld reopens | audio %.1f s, %ld silence, %ld errors | net %s%s %.0f kbps, "
       "queue %ld ms, %ld video dropped, %ld reconnects\n",
       label, s, g_paused ? "PAUSED" : "live", g_mux.v_frames, g_mux.v_frames / s, g_mux.v_keys,
       g_mux.v_rebases, g_placeholder_frames, g_pauses, g_cap_reopens,
       g_mux.aus_out * 1024 / 48000.0, g_mux.a_silence_chunks, g_audio_errors,
       st.connected ? "up" : "DOWN", st.tls ? " TLS" : "", st.bytes_sent * 8.0 / s / 1000.0,
       st.queue_ms, st.video_dropped, st.reconnects);
}

static void reset_counters(void) {
  g_stop = 0;
  g_key_wanted = 0;
  g_reason = "stopped";
  g_blocked_reads = g_audio_errors = g_audio_reopens = g_pauses = g_cap_reopens = 0;
  g_placeholder_frames = 0;
  g_paused = 0;
}

static void *controller(void *arg) {
  (void)arg;
  pthread_t vt, at;
  g_kbps = g_scfg.bitrate_kbps;
  g_cfg = (stream_avcap_cfg_t){1920, 1080, 60, (uint32_t)g_kbps * 1000u, 0};
  slog("[stream] starting: %ux%u@59.94 %ld kbps + AAC 160 kbps -> %s\n", g_cfg.width, g_cfg.height,
       g_kbps, g_scfg.url);

  stream_out_t *so = stream_out_start(g_scfg.url, g_scfg.key, want_key, NULL);
  memset(g_scfg.key, 0, sizeof g_scfg.key);
  pthread_mutex_lock(&g_out_mtx);
  g_out = so;
  pthread_mutex_unlock(&g_out_mtx);
  if (!g_out) {
    slog("[stream] FAILED: sender thread\n");
    g_running = 0;
    return NULL;
  }
  int rc = av_mux_init(&g_mux, stream_out_sink, g_out, g_cfg.width, g_cfg.height, g_cfg.fps,
                       g_cfg.bitrate, 160000);
  if (rc) {
    slog("[stream] FAILED: av_mux_init %d\n", rc);
    pthread_mutex_lock(&g_out_mtx);
    g_out = NULL;
    pthread_mutex_unlock(&g_out_mtx);
    stream_out_stop(so);
    g_running = 0;
    return NULL;
  }
  for (int i = 0; i < 150 && !g_stop; i++) {
    stream_out_stats_t st;
    stream_out_stats(g_out, &st);
    if (st.connected) break;
    usleep(100 * 1000);
  }
  pthread_mutex_lock(&g_cap_mtx);
  g_cap = stream_avcap_open(&g_cfg);
  pthread_mutex_unlock(&g_cap_mtx);
  if (!g_cap) slog("[video] capture not available yet (no game running?)\n");

  g_t0 = now_ms();
  pthread_create(&vt, NULL, video_thread, NULL);
  pthread_create(&at, NULL, audio_thread, NULL);

  long next_stats = STATS_EVERY_MS;
  while (!g_stop) {
    long t = now_ms() - g_t0;
    if (t >= next_stats) {
      stats("live", t);
      next_stats += STATS_EVERY_MS;
    }
    usleep(100 * 1000);
  }
  pthread_join(vt, NULL);
  pthread_join(at, NULL);
  stats("end", now_ms() - g_t0);
  slog("[stream] stopped: %s\n", g_reason);
  pthread_mutex_lock(&g_out_mtx);
  g_out = NULL;
  pthread_mutex_unlock(&g_out_mtx);
  stream_out_stop(so);
  pthread_mutex_lock(&g_cap_mtx);
  if (g_cap) stream_avcap_close(g_cap);
  g_cap = NULL;
  pthread_mutex_unlock(&g_cap_mtx);
  av_mux_free(&g_mux);
  g_running = 0;
  return NULL;
}

int streamer_start(const streamer_cfg_t *cfg) {
  if (g_running) return -1;
  if (g_ctl) {
    pthread_join(g_ctl, NULL);
    g_ctl = 0;
  }
  reset_counters();
  g_scfg = *cfg;
  if (g_scfg.bitrate_kbps < 1000 || g_scfg.bitrate_kbps > 8000) g_scfg.bitrate_kbps = 6000;
  g_running = 1;
  if (pthread_create(&g_ctl, NULL, controller, NULL) != 0) {
    g_running = 0;
    return -1;
  }
  return 0;
}

void streamer_stop(const char *why) {
  if (!g_running && !g_ctl) return;
  if (!g_stop) g_reason = why ? why : "stopped";
  g_stop = 1;
  if (g_ctl) {
    pthread_join(g_ctl, NULL);
    g_ctl = 0;
  }
}

void streamer_status(streamer_status_t *s) {
  memset(s, 0, sizeof *s);
  s->running = g_running;
  stream_out_stats_t st;
  pthread_mutex_lock(&g_out_mtx);
  int have = g_out != NULL;
  if (have) stream_out_stats(g_out, &st);
  pthread_mutex_unlock(&g_out_mtx);
  if (!g_running || !have) return;
  long t = now_ms() - g_t0;
  s->uptime_s = t > 0 ? t / 1000 : 0;
  s->paused = g_paused;
  s->connected = st.connected;
  s->tls = st.tls;
  s->reconnects = st.reconnects;
  s->video_dropped = st.video_dropped;
  s->queue_ms = st.queue_ms;
  s->frames = g_mux.v_frames;
  s->fps = t > 0 ? g_mux.v_frames * 1000.0 / t : 0;
  s->kbps = t > 0 ? st.bytes_sent * 8.0 / t : 0;
  s->audio_s = g_mux.aus_out * 1024 / 48000.0;
  s->silence_chunks = g_mux.a_silence_chunks;
  s->audio_errors = g_audio_errors;
  s->pauses = g_pauses;
  s->brb_manual = g_brb_manual;
  s->brb_reason = g_paused ? g_brb_reason : 0;
  snprintf(s->last_error, sizeof s->last_error, "%s", st.last_error);
}

void streamer_set_brb(int on) { g_brb_manual = on ? 1 : 0; }
void streamer_set_auto_brb(int on) { g_brb_auto = on ? 1 : 0; }
