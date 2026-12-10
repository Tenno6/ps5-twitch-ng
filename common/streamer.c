/* streamer: capture -> AAC/FLV -> RTMP(S), with the "Be right back" clip
 * while capture is blocked and automatic reconnects (phase 6 logic, moved out
 * of rtmp-sender/main.c so the control daemon can start and stop it).
 * Log lines go through slog(). The stream key is never logged. */

#include "streamer.h"
#include "focus.h"
#include "mic_mix.h"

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
static stream_out_t *g_out[STREAMER_MAX_OUT]; /* set before capture starts, cleared after it stops */
static int g_nout;
static long g_t0;
static volatile int g_stop;
static volatile int g_key_wanted;
static const char *g_reason = "stopped";
static pthread_t g_ctl;
static pthread_mutex_t g_out_mtx = PTHREAD_MUTEX_INITIALIZER; /* guards g_out/g_nout for status readers */
static volatile int g_running;
static streamer_cfg_t g_scfg;
static long g_kbps;

static long g_blocked_reads, g_audio_errors, g_audio_reopens, g_pauses, g_cap_reopens;
static long g_placeholder_frames;
static volatile int g_paused;
static volatile int g_brb_manual;     /* "Be right back" button */
static volatile int g_brb_auto = 1;   /* BRB whenever the game isn't in front */
static volatile int g_brb_reason;     /* 0 none, 1 manual, 2 not in game */

/* Mic: the PS5 mixes the mic into its clip feed (audio profile 0) when its
 * "Include Your Mic's Audio" setting is on; profile 5 is game audio only. */
static volatile int g_mic_on;          /* setting: include the mic */
static volatile int g_mic_muted;       /* mute button (this stream only) */
static volatile int g_mic_unavailable; /* profile 0 wouldn't open: game audio only for now */
static volatile int g_audio_live_profile = -1;
static volatile int g_mic_dual;        /* game ducking on: mix and game feeds both open */
static volatile int g_dual_unavailable;/* game feed wouldn't open beside the mix: plain PS5 mix */
static volatile float g_duck_db = -12.0f, g_mic_gain_db = 8.0f;
static volatile int g_attack_ms = 20, g_hold_ms = 300, g_release_ms = 500;
static volatile float g_voice_min_db = -60.0f;
static mic_mix_t *g_mx;                /* owned by the audio thread; stats read under g_mx_mtx */
static pthread_mutex_t g_mx_mtx = PTHREAD_MUTEX_INITIALIZER;

static uint64_t info_counter(const uint8_t info[16]) {
  uint64_t v = 0;
  for (int i = 15; i >= 8; i--) v = (v << 8) | info[i];
  return v;
}

static int want_profile(long t, long retry_at) {
  if (!g_mic_on || g_mic_muted) return 5;
  if (g_mic_unavailable && t < retry_at) return 5;
  return 0;
}

/* placeholder pacing (video thread only) */
static long g_ph_base, g_ph_count;
static int g_ph_idx;
static int g_ph_slot = -1;   /* slot whose clip is playing */
static unsigned g_ph_gen;    /* ...and which version of it */

/* Scenes: one clip per reason (NULL = built-in "Be right back"). Written by
 * streamer_set_scene(), read by the video thread; both under g_scene_mtx, so a
 * clip is never freed while a frame of it is being sent. */
static pthread_mutex_t g_scene_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct {
  scene_clip_t *clip;
  int audio;
  char id[24];
  unsigned gen;
} g_slot[STREAMER_SLOTS];
static const scene_clip_t g_builtin = {(uint8_t *)placeholder_data, sizeof placeholder_data,
                                       (uint32_t *)placeholder_off, PLACEHOLDER_FRAMES, 0, 0};
static char g_scene_on[24];             /* id on screen, under g_scene_mtx */
static volatile int g_pause_audio;      /* SCENE_AUDIO_* of the scene on screen */

static int slot_for(int reason) {
  return reason == 1 ? STREAMER_SLOT_MANUAL : reason == 2 ? STREAMER_SLOT_AWAY : STREAMER_SLOT_BLOCKED;
}

static long now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void want_key(void *ctx) {
  (void)ctx;
  g_key_wanted = 1;
}

/* av_mux sink: hand each FLV tag to every destination's queue (never blocks). */
static stream_out_t *g_sink_out[STREAMER_MAX_OUT];
static int g_sink_n;
static int fan_sink(void *ctx, int type, uint32_t ts_ms, const uint8_t *body, size_t len) {
  (void)ctx;
  for (int i = 0; i < g_sink_n; i++) stream_out_sink(g_sink_out[i], type, ts_ms, body, len);
  return 0;
}

/* ---------------- video ---------------- */

/* Placeholder frame n of the current pause is due at base + n * 1001/fps ms. */
static long ph_due(void) { return g_ph_base + (g_ph_count * 1001L) / (long)g_cfg.fps; }

static void enter_pause(const char *why) {
  if (g_paused) return;
  g_paused = 1;
  g_pauses++;
  g_ph_idx = 0; /* start on the clip's IDR */
  g_ph_slot = -1;
  g_ph_count = 0;
  g_ph_base = now_ms() - g_t0;
  slog("[video] paused at %ld s: %s\n", g_ph_base / 1000, why);
}

static void emit_placeholder(long t) {
  static long back_since; /* when the scene stopped being wanted (still paused) */
  int slot = slot_for(g_brb_reason);
  /* Back to the game: the scene stays up until the game's keyframe arrives
   * (usually the next frame) instead of flashing the "capture blocked" one.
   * Only if the game still hasn't come back after 1.5 s is it blocked. */
  if (g_brb_reason == 0 && (g_ph_slot == STREAMER_SLOT_MANUAL || g_ph_slot == STREAMER_SLOT_AWAY)) {
    if (!back_since) back_since = t ? t : 1;
    if (t - back_since < 1500) slot = g_ph_slot;
  } else {
    back_since = 0;
  }
  pthread_mutex_lock(&g_scene_mtx);
  const scene_clip_t *c = g_slot[slot].clip ? g_slot[slot].clip : &g_builtin;
  if (slot != g_ph_slot || g_slot[slot].gen != g_ph_gen) { /* another scene: start on its keyframe */
    if (g_ph_slot >= 0) slog("[video] scene %s\n", g_slot[slot].id[0] ? g_slot[slot].id : "built-in");
    g_ph_slot = slot;
    g_ph_gen = g_slot[slot].gen;
    g_ph_idx = 0;
  }
  if (g_ph_idx >= c->frames) g_ph_idx = 0;
  g_pause_audio = g_slot[slot].audio;
  snprintf(g_scene_on, sizeof g_scene_on, "%s", g_slot[slot].id);
  int i = g_ph_idx;
  av_mux_video(&g_mux, t, c->data + c->off[i], c->off[i + 1] - c->off[i]);
  int frames = c->frames;
  pthread_mutex_unlock(&g_scene_mtx);
  av_mux_audio_fill(&g_mux, t); /* silence only if no audio went out for 300 ms */
  g_ph_idx = (i + 1) % frames;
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
        enter_pause(w == 1 ? "scene switched on" : "game not in front (Home screen or another app)");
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

#ifdef MIX_DEBUG
/* Diagnostics (debug builds only): once a second, how long each audio read
 * waited, the counter step per read and the gap between the two feeds'
 * counters, counter jumps, time spent outside the reads, and the mixer state. */
static long mix_dbg_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000L + ts.tv_nsec / 1000L;
}
static void mix_dbg_read(int dual, int n, int n2, const uint8_t *i1, const uint8_t *i2, long w1, long w2, mic_mix_t *mx) {
  static long win_start, reads, w1sum, w1max, w2sum, w2max, jumps1, jumps2, other_sum, other_max, last_end;
  static uint64_t prev1, prev2;
  static int have1, have2;
  static long gapmin = 1L << 40, gapmax = -(1L << 40), n1min = 1 << 30, n1max, n2min = 1 << 30, n2max;
  long now = mix_dbg_us();
  if (!win_start) win_start = now;
  if (last_end) {
    long other = now - w1 - w2 - last_end; /* time between reads (mixing, encoding, muxing) */
    other_sum += other;
    if (other > other_max) other_max = other;
  }
  last_end = now;
  reads++;
  w1sum += w1; if (w1 > w1max) w1max = w1;
  w2sum += w2; if (w2 > w2max) w2max = w2;
  uint64_t c1 = info_counter(i1), c2 = dual && n2 > 0 ? info_counter(i2) : 0;
  if (n > 0) {
    if (have1 && c1 != prev1 + (uint64_t)n * 5) jumps1++;
    prev1 = c1; have1 = 1;
    if (n < n1min) n1min = n; if (n > n1max) n1max = n;
  }
  if (dual && n2 > 0) {
    if (have2 && c2 != prev2 + (uint64_t)n2 * 5) jumps2++;
    prev2 = c2; have2 = 1;
    long gap = (long)((int64_t)(c1 - c2) / 5);
    if (gap < gapmin) gapmin = gap; if (gap > gapmax) gapmax = gap;
    if (n2 < n2min) n2min = n2; if (n2 > n2max) n2max = n2;
  }
  if (now - win_start >= 1000000L) {
    mic_mix_stats_t ms = {0};
    if (mx) mic_mix_stats(mx, &ms);
    slog("[mixdbg] reads %ld | wait mix avg %.1f max %.1f ms, game avg %.1f max %.1f ms | other avg %.2f max %.2f ms | "
         "frames mix %ld-%ld game %ld-%ld | jumps %ld/%ld | gap(mix-game) %ld..%ld samples | lag %d off %d k %.3f cancel %.0f "
         "fb %d resyncs %ld relags %ld voice %d mic %.0f\n",
         reads, w1sum / 1000.0 / reads, w1max / 1000.0, w2sum / 1000.0 / reads, w2max / 1000.0, other_sum / 1000.0 / reads,
         other_max / 1000.0, n1min, n1max, n2min, n2max, jumps1, jumps2, gapmin, gapmax, ms.lag, ms.offset,
         ms.game_in_mix, ms.cancel_db, ms.fallback, ms.resyncs, ms.relags, ms.voice, ms.mic_db);
    win_start = now; reads = w1sum = w1max = w2sum = w2max = jumps1 = jumps2 = other_sum = other_max = 0;
    gapmin = 1L << 40; gapmax = -(1L << 40); n1min = n2min = 1 << 30; n1max = n2max = 0;
  }
}
#endif

#ifdef MIX_DEBUG
#ifndef MIX_DEBUG_DIR
#define MIX_DEBUG_DIR "/data/twitch-ng/mixdump"
#endif
/* The first 10 s of both raw feeds with their counters, to replay on a PC
 * (p0.f32 / p5.f32 interleaved stereo float, reads.csv like duck-probe's). */
static void mix_dbg_dump(int dual, int n, int n2, const uint8_t *i1, const uint8_t *i2, const float *a, const float *b) {
  static FILE *f0, *f5, *fc;
  static int state; /* 0 not started, 1 recording, 2 done */
  static long start;
  if (state == 2 || !dual) return;
  long now = mix_dbg_us();
  if (state == 0) {
    mkdir(MIX_DEBUG_DIR, 0755);
    f0 = fopen(MIX_DEBUG_DIR "/p0.f32", "wb");
    f5 = fopen(MIX_DEBUG_DIR "/p5.f32", "wb");
    fc = fopen(MIX_DEBUG_DIR "/reads.csv", "w");
    if (!f0 || !f5 || !fc) { state = 2; return; }
    fputs("profile,t_us,frames,info_hex\n", fc);
    start = now;
    state = 1;
  }
  char hex[33];
  if (n > 0) {
    fwrite(a, sizeof(float) * 2, (size_t)n, f0);
    for (int k = 0; k < 16; k++) snprintf(hex + 2 * k, 3, "%02x", i1[k]);
    fprintf(fc, "0,%ld,%d,%s\n", now - start, n, hex);
  }
  if (n2 > 0) {
    fwrite(b, sizeof(float) * 2, (size_t)n2, f5);
    for (int k = 0; k < 16; k++) snprintf(hex + 2 * k, 3, "%02x", i2[k]);
    fprintf(fc, "5,%ld,%d,%s\n", now - start, n2, hex);
  }
  if (now - start > 10000000L) {
    fclose(f0); fclose(f5); fclose(fc);
    slog("[mixdbg] 10 s of raw feeds saved in " MIX_DEBUG_DIR "\n");
    state = 2;
  }
}
#endif

static void *audio_thread(void *arg) {
  (void)arg;
  static float pcm[4096 * 2], pcm2[4096 * 2], mixed[4096 * 2];
  long next_open = 0, next_open2 = 0, mic_retry_at = 0, dual_retry_at = 0;
  int on = 0, dual = 0, consecutive = 0, consecutive2 = 0, mic_fails = 0, dual_fails = 0;
  stream_avcap_t *seen = NULL;
  mic_mix_t *mx = mic_mix_new(); /* NULL: no ducking, plain PS5 mix */
  pthread_mutex_lock(&g_mx_mtx);
  g_mx = mx;
  pthread_mutex_unlock(&g_mx_mtx);

  while (!g_stop) {
    long t = now_ms() - g_t0;
    pthread_mutex_lock(&g_cap_mtx);
    stream_avcap_t *c = g_cap;
    if (c != seen) { /* capture was reopened: audio must reopen too */
      seen = c;
      on = dual = 0;
      next_open = next_open2 = 0;
      if (mx) mic_mix_reset(mx);
    }
    if (!c) {
      pthread_mutex_unlock(&g_cap_mtx);
      usleep(50 * 1000);
      continue;
    }
    /* What to open: mic off -> game feed (5). Mic on -> the PS5's mic mix (0),
     * plus the game feed beside it for ducking; if that second feed won't
     * open, the plain mix, and mute then switches back to the game feed. */
    int mic = g_mic_on && !(g_mic_unavailable && t < mic_retry_at);
    int want_dual = mic && mx && !(g_dual_unavailable && t < dual_retry_at);
    int want = !mic ? 5 : (want_dual || !g_mic_muted) ? 0 : 5;
    if (on && stream_avcap_audio_profile(c) != want) { /* mic switched on/off, or muted without ducking */
      stream_avcap_reset_audio(c);
      if (dual) stream_avcap_reset_audio2(c);
      on = dual = 0;
      next_open = 0;
      g_audio_live_profile = -1;
      g_mic_dual = 0;
      pthread_mutex_unlock(&g_cap_mtx);
      if (mx) mic_mix_reset(mx);
      slog("[audio] switching to %s at %ld s\n", want == 0 ? "game + mic" : "game only", t / 1000);
      av_mux_audio_gap(&g_mux); /* known gap: fill with silence right away */
      continue;
    }
    if (dual && !want_dual) {
      stream_avcap_reset_audio2(c);
      dual = 0;
      g_mic_dual = 0;
      if (mx) mic_mix_reset(mx);
    }
    if (!on) {
      stream_avcap_set_audio_profile((uint32_t)want);
      if (t < next_open || !stream_avcap_ensure_audio(c)) {
        if (t >= next_open) {
          next_open = t + 2000;
          if (want == 0 && ++mic_fails >= 3) { /* don't stay silent: fall back to game audio */
            g_mic_unavailable = 1;
            mic_retry_at = t + 30000;
            mic_fails = 0;
            slog("[audio] mic feed won't open; game audio only, retrying in 30 s\n");
          }
        }
        pthread_mutex_unlock(&g_cap_mtx);
        usleep(50 * 1000);
        continue;
      }
      if (want == 0) {
        mic_fails = 0;
        g_mic_unavailable = 0;
      }
      on = 1;
      g_audio_live_profile = stream_avcap_audio_profile(c);
      slog("[audio] capture on at %ld s (%s)\n", t / 1000, g_audio_live_profile == 0 ? "game + mic" : "game only");
    }
    if (want_dual && !dual && t >= next_open2) {
      if (stream_avcap_ensure_audio2(c, 5)) {
        dual = 1;
        dual_fails = 0;
        g_dual_unavailable = 0;
        g_mic_dual = 1;
        if (mx) mic_mix_reset(mx);
        av_mux_audio_gap(&g_mux); /* the mixer needs a few blocks to line up */
        slog("[audio] game ducking on (game feed open beside the mic mix) at %ld s\n", t / 1000);
      } else {
        next_open2 = t + 2000;
        if (++dual_fails >= 3) {
          g_dual_unavailable = 1;
          dual_retry_at = t + 30000;
          dual_fails = 0;
          slog("[audio] game feed won't open beside the mic mix; plain PS5 mix, retrying in 30 s\n");
        }
      }
    }
    uint8_t info[16], info2[16];
#ifdef MIX_DEBUG
    long dbg_t0 = mix_dbg_us();
#endif
    int n = stream_avcap_read_audio_pcm(c, pcm, 4096, info);
#ifdef MIX_DEBUG
    long dbg_t1 = mix_dbg_us();
#endif
    int n2 = 0;
    if (dual && n >= 0) n2 = stream_avcap_read_audio2_pcm(c, pcm2, 4096, info2);
#ifdef MIX_DEBUG
    mix_dbg_read(dual, n, n2, info, info2, dbg_t1 - dbg_t0, mix_dbg_us() - dbg_t1, mx);
    mix_dbg_dump(dual, n, n2, info, info2, pcm, pcm2);
#endif
    if (n < 0 && ++consecutive >= 3) {
      stream_avcap_reset_audio(c);
      if (dual) stream_avcap_reset_audio2(c);
      g_audio_reopens++;
      on = dual = 0;
      g_mic_dual = 0;
      consecutive = 0;
      next_open = now_ms() - g_t0 + 500;
      if (mx) mic_mix_reset(mx);
    }
    if (dual && n2 < 0 && ++consecutive2 >= 3) {
      stream_avcap_reset_audio2(c);
      dual = 0;
      g_mic_dual = 0;
      consecutive2 = 0;
      next_open2 = now_ms() - g_t0 + 500;
      if (mx) mic_mix_reset(mx);
      slog("[audio] game feed beside the mic mix failed (%#x); reopening\n", n2);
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
    if (dual && mx) {
      if (n2 >= 0) consecutive2 = 0;
      mic_mix_set(mx, g_duck_db, g_mic_gain_db, g_mic_muted);
      mic_mix_set_timing(mx, g_attack_ms, g_hold_ms, g_release_ms, g_voice_min_db);
      mic_mix_push_mix(mx, info_counter(info), pcm, n);
      if (n2 > 0) mic_mix_push_game(mx, info_counter(info2), pcm2, n2);
      /* While a scene is up its audio setting decides: game (+ mic), mic
       * only, or nothing (the feeds stay lined up either way). */
      int pa = g_paused ? g_pause_audio : -1;
      mic_mix_set_game_off(mx, pa == SCENE_AUDIO_MIC);
      int k;
      while ((k = mic_mix_pull(mx, mixed, 4096)) > 0)
        if (pa != SCENE_AUDIO_SILENT) av_mux_audio(&g_mux, now_ms() - g_t0, mixed, k);
      continue;
    }
    /* Scene up: only "game audio" keeps sending (mic only needs the separated
     * feeds above); otherwise silence, filled by the video thread. */
    if (g_paused && g_pause_audio != SCENE_AUDIO_GAME) continue;
    av_mux_audio(&g_mux, now_ms() - g_t0, pcm, n);
  }
  pthread_mutex_lock(&g_mx_mtx);
  g_mx = NULL;
  pthread_mutex_unlock(&g_mx_mtx);
  mic_mix_free(mx);
  return NULL;
}

/* ---------------- main ---------------- */

static void stats(const char *label, long t) {
  double s = t / 1000.0;
  if (s <= 0) s = 0.001;
  char net[400] = "";
  size_t n = 0;
  for (int i = 0; i < g_sink_n; i++) {
    stream_out_stats_t st;
    stream_out_stats(g_sink_out[i], &st);
    n += (size_t)snprintf(net + n, n < sizeof net ? sizeof net - n : 0,
                          " | %s %s%s %.0f kbps, queue %ld ms, %ld video dropped, %ld reconnects", g_scfg.out[i].name,
                          st.connected ? "up" : "DOWN", st.tls ? " TLS" : "", st.bytes_sent * 8.0 / s / 1000.0,
                          st.queue_ms, st.video_dropped, st.reconnects);
  }
  slog("[%s %7.1f s] %s | video %ld frames (%.1f fps) %ld keys %ld re-syncs, %ld placeholder, "
       "%ld pauses, %ld reopens | audio %.1f s, %ld silence, %ld errors%s\n",
       label, s, g_paused ? "PAUSED" : "live", g_mux.v_frames, g_mux.v_frames / s, g_mux.v_keys,
       g_mux.v_rebases, g_placeholder_frames, g_pauses, g_cap_reopens,
       g_mux.aus_out * 1024 / 48000.0, g_mux.a_silence_chunks, g_audio_errors, net);
}

static void reset_counters(void) {
  g_stop = 0;
  g_key_wanted = 0;
  g_reason = "stopped";
  g_blocked_reads = g_audio_errors = g_audio_reopens = g_pauses = g_cap_reopens = 0;
  g_placeholder_frames = 0;
  g_paused = 0;
  g_mic_unavailable = 0;
  g_dual_unavailable = 0;
  g_mic_dual = 0;
  g_audio_live_profile = -1;
}

static void *controller(void *arg) {
  (void)arg;
  pthread_t vt, at;
  g_kbps = g_scfg.bitrate_kbps;
  g_cfg = (stream_avcap_cfg_t){1920, 1080, 60, (uint32_t)g_kbps * 1000u, 0};
  char dests[80] = "";
  for (int i = 0; i < g_scfg.n_out; i++)
    snprintf(dests + strlen(dests), sizeof dests - strlen(dests), "%s%s", i ? " + " : "", g_scfg.out[i].name);
  slog("[stream] starting: %ux%u@59.94 %ld kbps + AAC 160 kbps -> %s\n", g_cfg.width, g_cfg.height, g_kbps,
       dests);

  stream_out_t *so[STREAMER_MAX_OUT] = {0};
  int ok = 1;
  for (int i = 0; i < g_scfg.n_out; i++) {
    slog("[stream] %s: %s\n", g_scfg.out[i].name, g_scfg.out[i].url);
    so[i] = stream_out_start(g_scfg.out[i].name, g_scfg.out[i].url, g_scfg.out[i].key, want_key, NULL);
    memset(g_scfg.out[i].key, 0, sizeof g_scfg.out[i].key);
    if (!so[i]) ok = 0;
  }
  if (!ok) {
    slog("[stream] FAILED: sender thread\n");
    for (int i = 0; i < g_scfg.n_out; i++) stream_out_stop(so[i]);
    g_running = 0;
    return NULL;
  }
  g_sink_n = g_scfg.n_out;
  for (int i = 0; i < g_sink_n; i++) g_sink_out[i] = so[i];
  pthread_mutex_lock(&g_out_mtx);
  for (int i = 0; i < g_sink_n; i++) g_out[i] = so[i];
  g_nout = g_sink_n;
  pthread_mutex_unlock(&g_out_mtx);
  int rc = av_mux_init(&g_mux, fan_sink, NULL, g_cfg.width, g_cfg.height, g_cfg.fps, g_cfg.bitrate, 160000);
  if (rc) {
    slog("[stream] FAILED: av_mux_init %d\n", rc);
    pthread_mutex_lock(&g_out_mtx);
    g_nout = 0;
    pthread_mutex_unlock(&g_out_mtx);
    for (int i = 0; i < g_sink_n; i++) stream_out_stop(so[i]);
    g_sink_n = 0;
    g_running = 0;
    return NULL;
  }
  /* Start capture once the first destination is up (or after 15 s), so no
   * backlog builds up; the others join at the next keyframe. */
  for (int i = 0; i < 150 && !g_stop; i++) {
    int up = 0;
    for (int k = 0; k < g_sink_n; k++) {
      stream_out_stats_t st;
      stream_out_stats(so[k], &st);
      up |= st.connected;
    }
    if (up) break;
    usleep(100 * 1000);
  }
  /* open the right audio feed from the start (the mic mix when the mic is on) */
  stream_avcap_set_audio_profile(g_mic_on ? 0u : 5u);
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
  g_nout = 0;
  pthread_mutex_unlock(&g_out_mtx);
  for (int i = 0; i < g_sink_n; i++) stream_out_stop(so[i]);
  g_sink_n = 0;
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
  if (cfg->n_out < 1 || cfg->n_out > STREAMER_MAX_OUT) return -2;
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
  stream_out_stats_t st[STREAMER_MAX_OUT];
  pthread_mutex_lock(&g_out_mtx);
  int n = g_nout;
  for (int i = 0; i < n; i++) stream_out_stats(g_out[i], &st[i]);
  pthread_mutex_unlock(&g_out_mtx);
  if (!g_running || !n) return;
  long t = now_ms() - g_t0;
  s->uptime_s = t > 0 ? t / 1000 : 0;
  s->paused = g_paused;
  s->n_out = n;
  int all_tls = 1;
  for (int i = 0; i < n; i++) {
    streamer_out_status_t *o = &s->out[i];
    snprintf(o->name, sizeof o->name, "%s", g_scfg.out[i].name);
    o->connected = st[i].connected;
    o->tls = st[i].tls;
    o->reconnects = st[i].reconnects;
    o->video_dropped = st[i].video_dropped;
    o->queue_ms = st[i].queue_ms;
    o->kbps = t > 0 ? st[i].bytes_sent * 8.0 / t : 0;
    snprintf(o->last_error, sizeof o->last_error, "%s", st[i].last_error);
    s->connected |= o->connected;
    if (o->connected && !o->tls) all_tls = 0;
    s->reconnects += o->reconnects;
    s->video_dropped += o->video_dropped;
    if (o->queue_ms > s->queue_ms) s->queue_ms = o->queue_ms;
    s->kbps += o->kbps;
    if (!s->last_error[0] && o->last_error[0])
      snprintf(s->last_error, sizeof s->last_error, n > 1 ? "%s: %s" : "%.0s%s", o->name, o->last_error);
  }
  s->tls = s->connected && all_tls;
  s->frames = g_mux.v_frames;
  s->fps = t > 0 ? g_mux.v_frames * 1000.0 / t : 0;
  s->audio_s = g_mux.aus_out * 1024 / 48000.0;
  s->silence_chunks = g_mux.a_silence_chunks;
  s->audio_errors = g_audio_errors;
  s->pauses = g_pauses;
  s->brb_manual = g_brb_manual;
  s->mic_live = g_audio_live_profile == 0;
  s->mic_ducking = g_mic_dual;
  pthread_mutex_lock(&g_mx_mtx);
  if (g_mx && g_mic_dual) {
    mic_mix_stats_t ms;
    mic_mix_stats(g_mx, &ms);
    s->voice = ms.voice;
    s->mic_db = ms.mic_db;
    s->duck_now_db = ms.duck_db;
    s->mix_fallback = ms.fallback;
    s->mix_cancel_db = ms.cancel_db;
    s->mix_offset = ms.offset;
    s->mix_lag = ms.lag;
    s->mic_threshold_db = ms.threshold_db;
  }
  pthread_mutex_unlock(&g_mx_mtx);
  s->brb_reason = g_paused ? g_brb_reason : 0;
  if (g_paused) {
    pthread_mutex_lock(&g_scene_mtx);
    snprintf(s->scene, sizeof s->scene, "%s", g_scene_on);
    pthread_mutex_unlock(&g_scene_mtx);
  }
}

void streamer_set_brb(int on) { g_brb_manual = on ? 1 : 0; }
void streamer_set_mic(int on) { g_mic_on = on ? 1 : 0; }
void streamer_set_mic_mute(int mute) { g_mic_muted = mute ? 1 : 0; }
int streamer_mic_muted(void) { return g_mic_muted; }
int streamer_mic_unavailable(void) { return g_mic_unavailable; }
void streamer_set_duck_timing(int attack_ms, int hold_ms, int release_ms, float voice_min_db) {
  g_attack_ms = attack_ms;
  g_hold_ms = hold_ms;
  g_release_ms = release_ms;
  g_voice_min_db = voice_min_db;
}
void streamer_set_mic_levels(float duck_db, float mic_gain_db) {
  g_duck_db = duck_db;
  g_mic_gain_db = mic_gain_db;
}
void streamer_set_auto_brb(int on) { g_brb_auto = on ? 1 : 0; }

void streamer_set_scene(int slot, scene_clip_t *clip, int audio, const char *id) {
  if (slot < 0 || slot >= STREAMER_SLOTS) {
    if (clip) scene_clip_free(clip);
    free(clip);
    return;
  }
  if (audio < SCENE_AUDIO_SILENT || audio > SCENE_AUDIO_MIC) audio = SCENE_AUDIO_SILENT;
  pthread_mutex_lock(&g_scene_mtx);
  scene_clip_t *old = g_slot[slot].clip;
  g_slot[slot].clip = clip;
  g_slot[slot].audio = audio;
  snprintf(g_slot[slot].id, sizeof g_slot[slot].id, "%s", id ? id : "");
  g_slot[slot].gen++;
  pthread_mutex_unlock(&g_scene_mtx);
  if (old) scene_clip_free(old);
  free(old);
}
