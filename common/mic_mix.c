#include "mic_mix.h"

#include <math.h>
#ifdef MIC_MIX_DEBUG
#include <stdio.h>
#endif
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define SR 48000
#define UNITS 5           /* counter units per sample */
#define MIX_LAG 256       /* the mix usually runs this many samples behind the game */
#define LAG_MAX 1024      /* ...but measured when it won't line up: 0..LAG_MAX */
#define LAG_WIN 4096      /* samples compared per measurement (85 ms) */
#define CAP SR            /* ring capacity, frames (1 s) */
#define BLOCK 480         /* 10 ms analysis blocks */
#define VOICE_ABOVE_FLOOR_DB 12.0f /* talking = this far above the mic's own background */
/* defaults (adjustable with mic_mix_set_timing) */
#define DEF_ATTACK_MS 20
#define DEF_HOLD_MS 300
#define DEF_RELEASE_MS 500
#define DEF_VOICE_MIN_DB -60.0f
#define SEARCH 4          /* the counters are good to about a sample: try +-4 around them */
#define NCAND (2 * SEARCH + 1)
#define SEARCH_FRAMES SR  /* re-pick the best offset every second */

typedef struct {
  float *buf; /* stereo frames */
  int head, len;
  uint64_t base;  /* counter of the oldest frame held */
  uint64_t next;  /* counter the next pushed block should have */
  int have;
} ring_t;

struct mic_mix {
  ring_t game, mix;
  uint64_t out_t; /* next output position, on the mix's timeline */
  int out_set;

  /* settings */
  float duck_lin, mic_gain;
  int muted;
  int game_off;  /* only the mic (a scene is up) */
  float game_g;  /* smoothed game gain for game_off: 1 -> 0 */
  float gfade;   /* per-sample smoothing factor for game_g (about 50 ms) */

  /* analysis */
  float k;              /* game level inside the mix */
  double blk_mic, blk_m, blk_g, blk_mg, blk_res;
  int blk_n;
  float floor_db, mic_db;
  int voice_raw, hold;
  float duck, att, rel;
  int hold_blocks;      /* keep ducking this many 10 ms blocks after speech */
  float voice_min_db;   /* never call it talking below this level */
  float cancel_db;
  int fallback;
  long resyncs, frames_out;

  /* sample offset relative to the counters, re-picked from residual energy */
  int off;
  double cand_e[NCAND];   /* residual energy per candidate offset, this window */
  double blk_cand[NCAND]; /* ...in the current 10 ms block */
  double cand_w[NCAND];   /* per-block ratios to the block's best, summed: what the search decides on */
  int blk_cand_n;
  double win_mix, win_game; /* mix energy and game-in-mix energy over the window */
  int cand_n;
  int bad_wins, good_wins;  /* windows where the subtraction removed little / most of the game */
  int searched; /* a first pick has been made since the last reset */
  int lag;          /* samples the mix runs behind the game (MIX_LAG, or measured) */
  int relag_pending;/* not lining up: measure the lag on the next pull */
  float *lagbuf;    /* LAG_WIN mono mix samples for the measurement */
  long relags;      /* times the measured lag replaced the previous one */

  pthread_mutex_t st_mtx;
  mic_mix_stats_t st;
};

static void ring_clear(ring_t *r) {
  r->head = r->len = 0;
  r->have = 0;
}

static float *ring_at(ring_t *r, int i) { return r->buf + 2 * ((r->head + i) % CAP); }

static void ring_drop(ring_t *r, int n) {
  if (n > r->len) n = r->len;
  r->head = (r->head + n) % CAP;
  r->len -= n;
  r->base += (uint64_t)n * UNITS;
}

static void ring_push(mic_mix_t *m, ring_t *r, uint64_t counter, const float *pcm, int frames) {
  if (r->have && counter != r->next) { /* a jump: start the alignment over */
    m->resyncs++;
    ring_clear(&m->game);
    ring_clear(&m->mix);
    m->out_set = 0;
  }
  if (!r->have) {
    r->base = counter;
    r->have = 1;
  }
  if (r->len + frames > CAP) ring_drop(r, r->len + frames - CAP);
  for (int i = 0; i < frames; i++) {
    float *d = ring_at(r, r->len + i);
    d[0] = pcm[2 * i];
    d[1] = pcm[2 * i + 1];
  }
  r->len += frames;
  r->next = counter + (uint64_t)frames * UNITS;
}

mic_mix_t *mic_mix_new(void) {
  mic_mix_t *m = calloc(1, sizeof *m);
  if (!m) return NULL;
  m->game.buf = calloc((size_t)CAP * 2, sizeof(float));
  m->mix.buf = calloc((size_t)CAP * 2, sizeof(float));
  if (!m->game.buf || !m->mix.buf) {
    mic_mix_free(m);
    return NULL;
  }
  m->lag = MIX_LAG;
  m->lagbuf = calloc(LAG_WIN, sizeof(float));
  if (!m->lagbuf) {
    mic_mix_free(m);
    return NULL;
  }
  pthread_mutex_init(&m->st_mtx, NULL);
  mic_mix_set_timing(m, DEF_ATTACK_MS, DEF_HOLD_MS, DEF_RELEASE_MS, DEF_VOICE_MIN_DB);
  mic_mix_set(m, -12.0f, 8.0f, 0);
  mic_mix_reset(m);
  return m;
}

void mic_mix_free(mic_mix_t *m) {
  if (!m) return;
  free(m->game.buf);
  free(m->mix.buf);
  free(m->lagbuf);
  pthread_mutex_destroy(&m->st_mtx);
  free(m);
}

void mic_mix_reset(mic_mix_t *m) {
  ring_clear(&m->game);
  ring_clear(&m->mix);
  m->out_set = 0;
  m->k = 0.4f;
  m->blk_mic = m->blk_m = m->blk_g = m->blk_mg = m->blk_res = 0;
  m->blk_n = 0;
  m->floor_db = -90.0f;
  m->mic_db = -120.0f;
  m->voice_raw = m->hold = 0;
  m->duck = 1.0f;
  m->game_g = m->game_off ? 0.0f : 1.0f;
  m->gfade = expf(-1000.0f / (50.0f * SR));
  m->cancel_db = 40.0f;
  m->fallback = 0;
  m->off = 0;
  memset(m->cand_e, 0, sizeof m->cand_e);
  memset(m->blk_cand, 0, sizeof m->blk_cand);
  memset(m->cand_w, 0, sizeof m->cand_w);
  m->blk_cand_n = 0;
  m->win_mix = m->win_game = 0;
  m->cand_n = 0;
  m->bad_wins = m->good_wins = 0;
  m->searched = 0;
}

void mic_mix_set(mic_mix_t *m, float duck_db, float mic_gain_db, int muted) {
  if (duck_db > 0) duck_db = 0;
  if (duck_db < -40) duck_db = -40;
  if (mic_gain_db < -30) mic_gain_db = -30;
  if (mic_gain_db > 30) mic_gain_db = 30;
  m->duck_lin = powf(10.0f, duck_db / 20.0f);
  m->mic_gain = powf(10.0f, mic_gain_db / 20.0f);
  m->muted = muted ? 1 : 0;
}

void mic_mix_set_game_off(mic_mix_t *m, int off) { m->game_off = off ? 1 : 0; }

void mic_mix_set_timing(mic_mix_t *m, int attack_ms, int hold_ms, int release_ms, float voice_min_db) {
  if (attack_ms < 1) attack_ms = 1;
  if (attack_ms > 1000) attack_ms = 1000;
  if (hold_ms < 0) hold_ms = 0;
  if (hold_ms > 5000) hold_ms = 5000;
  if (release_ms < 10) release_ms = 10;
  if (release_ms > 5000) release_ms = 5000;
  if (voice_min_db < -90) voice_min_db = -90;
  if (voice_min_db > -10) voice_min_db = -10;
  m->att = expf(-1000.0f / ((float)attack_ms * SR));
  m->rel = expf(-1000.0f / ((float)release_ms * SR));
  m->hold_blocks = (hold_ms + 5) / 10;
  m->voice_min_db = voice_min_db;
}

void mic_mix_push_game(mic_mix_t *m, uint64_t counter, const float *pcm, int frames) {
  ring_push(m, &m->game, counter, pcm, frames);
}

void mic_mix_push_mix(mic_mix_t *m, uint64_t counter, const float *pcm, int frames) {
  ring_push(m, &m->mix, counter, pcm, frames);
}

/* Soft limiter: untouched below 0.7, eases into about -1 dBFS above. */
static float limit(float x) {
  float a = fabsf(x);
  if (a <= 0.7f) return x;
  float y = 0.7f + 0.19f * tanhf((a - 0.7f) / 0.19f);
  return x < 0 ? -y : y;
}

static float thresh_now(const mic_mix_t *m) {
  float t = m->floor_db + VOICE_ABOVE_FLOOR_DB;
  return t < m->voice_min_db ? m->voice_min_db : t;
}

static float to_db(double energy, int n) { return n ? 10.0f * log10f((float)(energy / n) + 1e-12f) : -120.0f; }

/* End of a 10 ms block: voice decision, game-level estimate, cancellation check. */
static void end_block(mic_mix_t *m) {
  int n = m->blk_n;
  float mic_db = to_db(m->blk_mic, n);
  float game_db = to_db(m->blk_g, n);
  /* noise floor: follows quiet levels down at once, creeps up 0.5 dB/s */
  if (mic_db < m->floor_db) m->floor_db = mic_db;
  else m->floor_db += 0.005f;
  float thresh = m->floor_db + VOICE_ABOVE_FLOOR_DB;
  if (thresh < m->voice_min_db) thresh = m->voice_min_db;
  m->voice_raw = mic_db > thresh;
  if (m->voice_raw) m->hold = m->hold_blocks;
  else if (m->hold > 0) m->hold--;
  m->mic_db = m->voice_raw ? mic_db : m->mic_db * 0.98f + mic_db * 0.02f;

  /* while quiet and the game is audible: refine k and check the cancellation */
  /* (only with the game clearly audible, so ordinary mic hiss can't look like
   * a failed cancellation) */
  if (!m->voice_raw && m->hold == 0 && game_db > -50.0f && m->blk_g > 0) {
    float kb = (float)(m->blk_mg / m->blk_g);
    if (kb > 0.02f && kb < 1.5f) m->k = 0.95f * m->k + 0.05f * kb;
    float c = to_db(m->blk_m, n) - to_db(m->blk_res, n); /* mix vs what's left after subtracting */
    m->cancel_db = 0.9f * m->cancel_db + 0.1f * c;
  }
  m->blk_mic = m->blk_m = m->blk_g = m->blk_mg = m->blk_res = 0;
  m->blk_n = 0;
}

/* End of a 10 ms block for the offset search. Each block adds, per candidate,
 * its residual relative to the block's best: a block where you talk (all
 * candidates about equal) adds about 1 to each and so can't pull the search
 * anywhere; a quiet block with the game audible shows clearly which offset
 * cancels it. Capped so one block can't decide alone. */
static void fold_block_search(mic_mix_t *m) {
  const double eps = 1e-10 * BLOCK;
  double mn = m->blk_cand[0];
  for (int d = 1; d < NCAND; d++)
    if (m->blk_cand[d] < mn) mn = m->blk_cand[d];
  for (int d = 0; d < NCAND; d++) {
    double w = (m->blk_cand[d] + eps) / (mn + eps);
    m->cand_w[d] += w > 100.0 ? 100.0 : w;
    m->blk_cand[d] = 0;
  }
  m->blk_cand_n = 0;
}

/* How far behind the game does the mix run? Correlates the latest LAG_WIN
 * mix samples with the game at every lag 0..LAG_MAX (counters line the two
 * feeds up). The PS5 mix is 256 samples behind with a mic in it, but 0 when
 * no mic reaches it. Returns the lag, or -1 if no lag clearly matches. */
static int find_lag(mic_mix_t *m) {
  ring_t *g = &m->game, *x = &m->mix;
  if (x->len < LAG_WIN) return -1;
  int x0 = x->len - LAG_WIN;
  int64_t c0 = (int64_t)(x->base + (uint64_t)x0 * UNITS);
  double ex = 0;
  for (int j = 0; j < LAG_WIN; j++) {
    const float *p = ring_at(x, x0 + j);
    m->lagbuf[j] = 0.5f * (p[0] + p[1]);
    ex += (double)m->lagbuf[j] * m->lagbuf[j];
  }
  if (ex < 1e-9 * LAG_WIN) return -1; /* (near) silence: nothing to measure */
  double best = 0;
  int best_l = -1;
  for (int l = 0; l <= LAG_MAX; l++) {
    int64_t gs = (c0 - (int64_t)l * UNITS - (int64_t)g->base + UNITS / 2) / UNITS;
    if (c0 - (int64_t)l * UNITS < (int64_t)g->base || gs + LAG_WIN > g->len) continue;
    double dot = 0, eg = 0;
    for (int j = 0; j < LAG_WIN; j++) {
      const float *q = ring_at(g, (int)gs + j);
      float gv = 0.5f * (q[0] + q[1]);
      dot += (double)m->lagbuf[j] * gv;
      eg += (double)gv * gv;
    }
    if (eg <= 0) continue;
    double c = dot / sqrt(ex * eg);
    if (c > best) {
      best = c;
      best_l = l;
    }
  }
  return best > 0.6 ? best_l : -1;
}

int mic_mix_pull(mic_mix_t *m, float *out, int max_frames) {
  ring_t *g = &m->game, *x = &m->mix;
  if (!g->have || !x->have || !g->len || !x->len) return 0;
  if (m->relag_pending) {
    m->relag_pending = 0;
    int l = find_lag(m);
    if (l >= 0 && l != m->lag) { /* start the alignment over at the measured lag */
      m->lag = l;
      m->relags++;
      m->off = 0; /* output carries on from where it is; only the game side moves */
      m->searched = 0;
      memset(m->cand_e, 0, sizeof m->cand_e);
      memset(m->cand_w, 0, sizeof m->cand_w);
      memset(m->blk_cand, 0, sizeof m->blk_cand);
      m->blk_cand_n = 0;
      m->win_mix = m->win_game = 0;
      m->cand_n = 0;
      m->bad_wins = m->good_wins = 0;
      m->fallback = 0;
    }
  }
  const uint64_t lag_u = (uint64_t)m->lag * UNITS;
  if (!m->out_set) {
    /* first output position: mix sample whose game sample (256 earlier) is held */
    uint64_t t = x->base;
    if (t < g->base + lag_u) t = g->base + lag_u;
    if ((t - x->base) % UNITS) t += UNITS - (t - x->base) % UNITS;
    m->out_t = t;
    m->out_set = 1;
  }
  uint64_t mix_end = x->base + (uint64_t)x->len * UNITS;
  uint64_t game_end = g->base + (uint64_t)g->len * UNITS + lag_u;
  uint64_t end = mix_end < game_end ? mix_end : game_end;
  if (m->out_t < x->base || m->out_t < g->base + lag_u) { /* fell out of the rings: restart */
    m->out_set = 0;
    return 0;
  }
  if (end <= m->out_t) return 0;
#ifdef MIC_MIX_DEBUG
  {
    static int shown;
    if (shown++ < 3)
      fprintf(stderr, "pull: out_t %llu mix base %llu len %d | game base %llu len %d | xi %lld gi %lld\n",
              (unsigned long long)m->out_t, (unsigned long long)x->base, x->len, (unsigned long long)g->base, g->len,
              (long long)((m->out_t - x->base) / UNITS), (long long)((m->out_t - lag_u - g->base + UNITS / 2) / UNITS));
  }
#endif
  int n = (int)((end - m->out_t) / UNITS);
  if (n > max_frames) n = max_frames;
  int xi = (int)((m->out_t - x->base) / UNITS);
  /* the feeds' counters can sit a fraction of a sample apart: round to nearest,
   * then the offset search (+-SEARCH samples) fixes the last sample or so */
  int gi = (int)((m->out_t - lag_u - g->base + UNITS / 2) / UNITS);
  if (gi - SEARCH < 0) { /* not enough game history yet for the search window */
    m->out_t += (uint64_t)(SEARCH - gi) * UNITS;
    return 0;
  }
  if (gi + n + SEARCH > g->len) n = g->len - gi - SEARCH;
  if (n <= 0) return 0;

  for (int i = 0; i < n; i++) {
    const float *mx = ring_at(x, xi + i), *gm = ring_at(g, gi + i + m->off);
    float k = m->k;
    { /* residual energy at every candidate offset (mono), for the search */
      float xmm = 0.5f * (mx[0] + mx[1]);
      const float *gb = ring_at(g, gi + i + m->off);
      float gq = k * 0.5f * (gb[0] + gb[1]);
      m->win_mix += (double)xmm * xmm;
      m->win_game += (double)gq * gq;
      for (int d = 0; d < NCAND; d++) {
        const float *gc = ring_at(g, gi + i + d - SEARCH);
        float rr = xmm - k * 0.5f * (gc[0] + gc[1]);
        m->cand_e[d] += (double)rr * rr;
        m->blk_cand[d] += (double)rr * rr;
      }
      if (++m->blk_cand_n == BLOCK) fold_block_search(m);
      if (++m->cand_n >= (m->searched ? SEARCH_FRAMES : SR / 4)) {
        int best = 0, worst = 0;
        for (int d = 1; d < NCAND; d++) {
          if (m->cand_w[d] < m->cand_w[best]) best = d;
          if (m->cand_w[d] > m->cand_w[worst]) worst = d;
        }
        int nb = best - SEARCH;
        /* Did subtracting remove the game? (mix - best residual) / game energy is
         * about 1 when lined up and about 0 when not, talking or not. Judge only
         * when the game is a real part of the mix. */
        if (m->win_game > 0.1 * m->win_mix && m->win_game > 1e-7 * m->cand_n) {
          double removed = (m->win_mix - m->cand_e[best]) / m->win_game;
          if (removed < 0.5) {
            m->bad_wins++;
            m->good_wins = 0;
          } else if (removed > 0.8) {
            m->good_wins++;
            m->bad_wins = 0;
          }
          if (!m->fallback && m->bad_wins >= 3) m->fallback = 1;  /* about 3 s */
          /* measure the lag right away, then every 3 bad windows */
          if (m->bad_wins == 1 || (m->bad_wins && m->bad_wins % 3 == 0)) m->relag_pending = 1;
          if (m->fallback && m->good_wins >= 3) m->fallback = 0;
        }
        /* move only for a clear win, so noise can't make it wander; the first
         * pick needs a window that tells the offsets apart at all (not all
         * talking or silence) */
        int cur = m->off + SEARCH;
        int telling = m->cand_w[worst] >= 1.5 * m->cand_w[best];
        if (nb != m->off && telling && (!m->searched || m->cand_w[best] < 0.7 * m->cand_w[cur])) m->off = nb;
        if (telling) m->searched = 1;
        memset(m->cand_e, 0, sizeof m->cand_e);
        memset(m->cand_w, 0, sizeof m->cand_w);
        m->win_mix = m->win_game = 0;
        m->cand_n = 0;
      }
    }
    float ml = mx[0] - k * gm[0], mr = mx[1] - k * gm[1];
    float mm = 0.5f * (ml + mr), xm = 0.5f * (mx[0] + mx[1]), gmm = 0.5f * (gm[0] + gm[1]);
    m->blk_mic += (double)mm * mm;
    m->blk_m += (double)xm * xm;
    m->blk_g += (double)gmm * gmm;
    m->blk_mg += (double)xm * gmm;
    m->blk_res += (double)mm * mm;
    if (++m->blk_n == BLOCK) end_block(m);

    float l, r;
    float gt = m->game_off ? 0.0f : 1.0f;
    m->game_g = gt + (m->game_g - gt) * m->gfade;
    if (m->fallback) { /* can't separate: send the PS5 mix as is (game quieter, no ducking) */
      l = mx[0] * m->game_g; /* game off: no way to keep just the mic, so silence */
      r = mx[1] * m->game_g;
    } else if (m->muted) {
      m->duck = 1.0f;
      l = gm[0] * m->game_g;
      r = gm[1] * m->game_g;
    } else {
      float target = (m->voice_raw || m->hold > 0) ? m->duck_lin : 1.0f;
      float c = target < m->duck ? m->att : m->rel;
      m->duck = target + (m->duck - target) * c;
      l = gm[0] * m->duck * m->game_g + ml * m->mic_gain;
      r = gm[1] * m->duck * m->game_g + mr * m->mic_gain;
    }
    out[2 * i] = limit(l);
    out[2 * i + 1] = limit(r);
  }
  m->out_t += (uint64_t)n * UNITS;
  m->frames_out += n;
  /* keep what later output still needs, plus history for find_lag():
   * LAG_WIN mix samples, and the game that far back plus LAG_MAX more */
  {
    long mix_from = (long)((m->out_t - x->base) / UNITS) - LAG_WIN;
    if (mix_from > 0) ring_drop(x, (int)mix_from);
  }
  { /* and SEARCH+1 samples of game history for the offset search */
    long keep_from = (long)((m->out_t - lag_u - g->base) / UNITS) - (SEARCH + 1) - LAG_WIN - LAG_MAX;
    if (keep_from > 0) ring_drop(g, (int)keep_from);
  }

  pthread_mutex_lock(&m->st_mtx);
  m->st.voice = m->voice_raw || m->hold > 0;
  m->st.mic_db = m->mic_db;
  m->st.duck_db = 20.0f * log10f(m->duck + 1e-9f);
  m->st.game_in_mix = m->k;
  m->st.cancel_db = m->cancel_db;
  m->st.fallback = m->fallback;
  m->st.resyncs = m->resyncs;
  m->st.offset = m->off;
  m->st.lag = m->lag;
  m->st.relags = m->relags;
  m->st.threshold_db = thresh_now(m);
  m->st.frames_out = m->frames_out;
  pthread_mutex_unlock(&m->st_mtx);
  return n;
}

void mic_mix_stats(mic_mix_t *m, mic_mix_stats_t *st) {
  pthread_mutex_lock(&m->st_mtx);
  *st = m->st;
  pthread_mutex_unlock(&m->st_mtx);
}
