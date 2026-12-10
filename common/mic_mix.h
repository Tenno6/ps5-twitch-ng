#ifndef MIC_MIX_H
#define MIC_MIX_H

#include <stdint.h>

/* Mic commentary with game ducking, from two PS5 capture feeds:
 *   "mix"  (libSceAvcap2 audio profile 0) = game * k + mic   (k is about 0.4)
 *   "game" (profile 5)                    = game
 * Both are 48 kHz stereo float. Each block read comes with a counter on one
 * shared timeline (+5 per sample; ReadAudio info bytes 8..15), and the mix
 * runs 256 samples behind the game. Lined up by those counters, mix - k*game
 * leaves the mic alone (measured: game cancelled by 44 dB or more), so the
 * output can be the game at full level, ducked while you talk, plus the mic.
 *
 * Feed blocks in with mic_mix_push_*, take mixed audio out with mic_mix_pull.
 * Not thread-safe except mic_mix_stats (use one thread for push/pull). */

typedef struct mic_mix mic_mix_t;

typedef struct {
  int voice;          /* talking right now (after hold) */
  float mic_db;       /* recent mic level, dBFS (separated voice, before mic gain) */
  float duck_db;      /* current game gain, dB (0 = not ducked) */
  float game_in_mix;  /* estimated k */
  float cancel_db;    /* how well the game cancels when quiet (higher is better) */
  int fallback;       /* 1: not lining up, output is the PS5 mix as is */
  long resyncs;       /* counter jumps that restarted the alignment */
  int offset;         /* samples the search moved off the counters' alignment */
  int lag;            /* samples the mix runs behind the game (256 with a mic in it, 0 without) */
  long relags;        /* times the lag was measured and changed */
  float threshold_db; /* level the mic must pass to count as talking right now */
  long frames_out;
} mic_mix_stats_t;

mic_mix_t *mic_mix_new(void);
void mic_mix_free(mic_mix_t *m);
void mic_mix_reset(mic_mix_t *m); /* after a reopen or a gap */

/* duck_db <= 0 (0 = no ducking), mic_gain_db, muted: game only, no ducking. */
void mic_mix_set(mic_mix_t *m, float duck_db, float mic_gain_db, int muted);

/* Game off: only the mic is heard (for a scene that hides the game). Fades
 * over about 50 ms. With the mic muted or the feeds not separated, silence. */
void mic_mix_set_game_off(mic_mix_t *m, int off);

/* Ducking timing and sensitivity (defaults 20 ms, 300 ms, 500 ms, -60 dBFS):
 * attack = how fast the game dips, hold = how long it stays down after you
 * stop, release = how fast it comes back; voice_min_db = the quietest level
 * that counts as talking (the mic must also be 12 dB above its own noise). */
void mic_mix_set_timing(mic_mix_t *m, int attack_ms, int hold_ms, int release_ms, float voice_min_db);

void mic_mix_push_game(mic_mix_t *m, uint64_t counter, const float *pcm, int frames);
void mic_mix_push_mix(mic_mix_t *m, uint64_t counter, const float *pcm, int frames);

/* Up to max_frames of mixed stereo audio that both feeds cover; returns frames. */
int mic_mix_pull(mic_mix_t *m, float *out, int max_frames);

void mic_mix_stats(mic_mix_t *m, mic_mix_stats_t *st);

#endif
