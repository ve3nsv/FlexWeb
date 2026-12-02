/* SPDX-License-Identifier: GPL-3.0-or-later */
/* YSF C4FM modem: mirror of src/nxdn/nxdn_modem.c at 4800 symbols/s.
 * 8000/4800 = 5/3 samples per symbol: the transmit polyphase table has 5
 * phases, the receive filter spans YSF_RX_HALF = 8 samples each side. */
#if defined(_MSC_VER) && !defined(__clang__)
#pragma optimize("", off)   /* FlexWeb: cl.exe /O2 hung in code generation on this tree (CI 193); README-vendoring.md */
#endif
#include "ysf_modem.h"
#include <string.h>
#include <math.h>
#include "ysf_modem_tables.inc"

enum { SPAN = (YSF_TX_TAPS - 1) / 2 };

void ysf_hpf_inverse_init(ysf_hpf_inverse *h, uint16_t corner_hz, uint8_t leak_shift)
{
    memset(h, 0, sizeof *h);
    h->leak_shift = leak_shift;
    if (!corner_hz) return;
    /* 1/a = 1 + 2 pi fc / fs, Q15: 2 pi / 8000 = 0.000785398 = 25.736 / 32768 */
    h->inv_a_q15 = 32768 + (int32_t)((uint32_t)corner_hz * 25736u / 1000u);
}

int16_t ysf_hpf_inverse_step(ysf_hpf_inverse *h, int16_t y)
{
    if (!h->inv_a_q15) return y;
    int32_t gain = (int32_t)(((int64_t)y * h->inv_a_q15) >> 15);
    /* state in Q4 */
    h->x_q4 = h->x_q4 - (h->x_q4 >> h->leak_shift) + ((gain - h->y_prev) * 16);
    h->y_prev = y;
    int32_t x = h->x_q4 >> 4;
    return (int16_t)(x > 32767 ? 32767 : x < -32768 ? -32768 : x);
}

void ysf_deemph_inverse_init(ysf_deemph_inverse *e, uint16_t tau_us)
{
    memset(e, 0, sizeof *e);
    if (!tau_us) return;
    /* 2 tau fs = 16 tau_us / 1000: a = (16 tau - 1000) / (16 tau + 1000), 1 / (1 - a) = (16 tau + 1000) / 2000 */
    int32_t k = 16 * (int32_t)tau_us;
    if (k <= 1000) return;          /* a corner above 2.5 kHz: nothing to undo in the symbol band */
    e->a_q15 = (int32_t)(((int64_t)(k - 1000) << 15) / (k + 1000));
    e->inv_q12 = (int32_t)(((int64_t)(k + 1000) << 12) / 2000);
}

int16_t ysf_deemph_inverse_step(ysf_deemph_inverse *e, int16_t y)
{
    if (!e->a_q15) return y;
    int32_t d = (int32_t)y - (int32_t)(((int64_t)e->prev * e->a_q15) >> 15);
    e->prev = y;
    int32_t x = (int32_t)(((int64_t)d * e->inv_q12) >> 12);
    return (int16_t)(x > 32767 ? 32767 : x < -32768 ? -32768 : x);
}

static const int8_t level[4] = { 1, 3, -1, -3 };   /* dibit 00 +1, 01 +3, 10 -1, 11 -3 */

void ysf_mod_init(ysf_mod *m, int32_t gain_q8)
{
    memset(m, 0, sizeof *m);
    m->gain_q8 = gain_q8;
}

static size_t emit(ysf_mod *m, int16_t *out)
{
    /* Symbol k = symbols - 1 just arrived: sample n is complete when floor(0.6 n) + SPAN <= k */
    size_t w = 0;
    int32_t k = (int32_t)m->symbols - 1;
    for (;;) {
        uint32_t n = m->samples;
        int32_t base = (int32_t)(n * 3u / 5u);
        if (base + SPAN > k) break;
        const int16_t *tab = ysf_tx_pulse[n % 5u];
        int32_t acc = 0;
        for (int j = -SPAN; j <= SPAN; j++) {
            int32_t idx = base - j;
            if (idx < 0) continue;
            acc += (int32_t)m->sym[idx & 15] * tab[j + SPAN];
        }
        /* acc: levels (units of 900 Hz) x Q14; out = acc * 900 Hz * gain / 2^14 / 2^8 */
        int64_t v = (int64_t)acc * YSF_INNER_HZ * m->gain_q8 >> 22;
        out[w++] = ysf_hpf_inverse_step(&m->pre, (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v));
        m->samples++;
    }
    return w;
}

size_t ysf_mod_dibit(ysf_mod *m, uint8_t dibit, int16_t out[4])
{
    m->sym[m->symbols & 15u] = level[dibit & 3u];
    m->symbols++;
    return emit(m, out);
}

size_t ysf_mod_flush(ysf_mod *m, int16_t out[16])
{
    size_t w = 0;
    for (unsigned i = 0; i < SPAN; i++) {
        m->sym[m->symbols & 15u] = 0;
        m->symbols++;
        w += emit(m, out + w);
    }
    return w;
}

/* --- Receive --- */
#define SPS_Q16 ((int64_t)YSF_FS * 65536 / YSF_RS)   /* 5/3 samples */
/* Acquisition: the first symbols after ysf_demod_init / ysf_demod_reacquire
 * set the offset and the outer level and pull the timing in with a fast loop;
 * after them the loops slow down, since on data Gardner's self-noise
 * jitters a fast loop. YSF has no preamble: acquisition runs on the frame
 * sync itself (D471C9634D: -3 +3 +3 +1 +3 -3 +1 +3 ...), so the acquisition
 * differs from NXDN's in three places:
 * - the offset seeds at zero, not at the mean of the first four symbols:
 *   the sync's first symbols are unbalanced data, and their mean is data,
 *   not offset (seeding at the mean puts the +1 symbols on the decision
 *   boundary). The offset is then tracked decision-directed, fast, while
 *   acquiring. The outer level seeds from the mean magnitude around zero.
 * - Gardner stays off until the levels are seeded (four symbols): before
 *   that its terms are meaningless and only kick the timing grid around.
 * - the timing loop is gentler than NXDN's (acquisition shift 5, tracking
 *   shift 10, error clamped to 1<<16): at 1.67 samples per symbol the
 *   saturated NXDN gains bang-bang the phase by up to 0.25 samples a
 *   symbol, which the matched filter cannot absorb. */
enum { AMP_MIN = 64, ACQ_SYMBOLS = 32, TIMING_ACQ_SHIFT = 5, TIMING_TRACK_SHIFT = 10, ONSET_GUARD = ACQ_SYMBOLS };

/* --- Equalizer (see ysf_eq in ysf_modem.h) --- */
static const int8_t sync_lv[20] = { -3, 3, 3, 1, 3, -3, 1, 3, -3, 1, -1, 3, 3, -1, 1, -3, 3, 1, -3, 3 };
enum { SYNC_LV_SQ = 124, FRAME_SYMBOLS = 480, EQ_N = YSF_EQ_TAPS + 1 };
#define EQ_SYNC_CORR 0.8f      /* normalized correlation of a sync candidate */
#define EQ_SYNC_DUE 0.5f       /* ... where a frame's sync is due after one trained on */
#define EQ_FORGET 0.95         /* per sync: the fit spans the last ~20 frames (2 s) */
#define EQ_MIN_SYNCS 3         /* syncs in the fit before its taps are used (fewer overfit) */
#define EQ_RIDGE 1e-3          /* regularization, relative to the mean input power */
#define EQ_DD_WEIGHT 0.1      /* a data symbol decided with margin, against a sync symbol's 1 */
#define EQ_DD_MARGIN 0.4f      /* ... its distance from the level, at most (units) */
#define EQ_RELEVEL_LO 0.7f      /* a sync this far below the fit's level ... */
#define EQ_RELEVEL_HI 1.4f      /* ... or above it rescales the taps */
#define EQ_RELEVEL_KEEP 0.05    /* ... and keeps this much of the fit's past */
#define EQ_OUTER_SHIFT 9       /* the outer level's tracking once solved (a transmitter's own deviation) */

static void eq_reset(ysf_eq *e)
{
    memset(e, 0, sizeof *e);
    e->w[YSF_EQ_TAPS / 2] = 1.0f;
    e->pol = 1;
}

/* the window whose output is the symbol `back` symbols before the newest output */
static uint32_t eq_first(const ysf_eq *e, unsigned back) { return e->n - YSF_EQ_TAPS - 2u * back; }

/* taps, then the offset (a constant input of YSF_EQ_UNIT) */
static float eq_dot(const ysf_eq *e, uint32_t first)
{
    float s = e->w[YSF_EQ_TAPS] * YSF_EQ_UNIT;
    for (unsigned i = 0; i < YSF_EQ_TAPS; i++) s += e->w[i] * e->u[(first + i) & (YSF_EQ_RING - 1u)];
    return s;
}

/* One equation into the fit: the window at `first` should give `level` units */
static void eq_add(ysf_eq *e, uint32_t first, int level, double weight)
{
    double x[EQ_N], t = (double)level * YSF_EQ_UNIT * weight;
    for (unsigned i = 0; i < YSF_EQ_TAPS; i++) x[i] = e->u[(first + i) & (YSF_EQ_RING - 1u)];
    x[YSF_EQ_TAPS] = YSF_EQ_UNIT;
    for (unsigned r = 0; r < EQ_N; r++) {
        e->P[r] += x[r] * t;
        double xr = x[r] * weight;
        for (unsigned c = 0; c <= r; c++) e->R[r * EQ_N + c] += xr * x[c];
    }
}

/* Least squares over the syncs (each 20 known symbols, the older ones
 * forgotten geometrically): the taps that put the sync symbols on levels of
 * +-YSF_EQ_UNIT and +-3 YSF_EQ_UNIT. One frame's 20 symbols alone overfit
 * the 14 unknowns (10 % symbol errors on the FLEX recording, 0.2 % from
 * many). Normal equations, solved by Cholesky with a small ridge. */
static void eq_fit(ysf_eq *e)
{
    for (unsigned i = 0; i < EQ_N * EQ_N; i++) e->R[i] *= EQ_FORGET;
    for (unsigned i = 0; i < EQ_N; i++) e->P[i] *= EQ_FORGET;
    for (unsigned j = 0; j < 20; j++)   /* the output upright, whatever the radio's polarity */
        eq_add(e, eq_first(e, 19 - j), sync_lv[j], 1.0);
    if (++e->fitted < EQ_MIN_SYNCS) return;
    double L[EQ_N * EQ_N], tr = 0;
    for (unsigned i = 0; i < EQ_N; i++) tr += e->R[i * EQ_N + i];
    double ridge = EQ_RIDGE * tr / EQ_N;
    for (unsigned r = 0; r < EQ_N; r++)
        for (unsigned c = 0; c <= r; c++) {
            double v = e->R[r * EQ_N + c] + (r == c ? ridge : 0);
            for (unsigned k = 0; k < c; k++) v -= L[r * EQ_N + k] * L[c * EQ_N + k];
            if (r == c) {
                if (v <= 0) return;   /* not positive definite: keep the taps */
                L[r * EQ_N + r] = sqrt(v);
            } else
                L[r * EQ_N + c] = v / L[c * EQ_N + c];
        }
    double y[EQ_N], w[EQ_N];
    for (unsigned r = 0; r < EQ_N; r++) {
        double v = e->P[r];
        for (unsigned k = 0; k < r; k++) v -= L[r * EQ_N + k] * y[k];
        y[r] = v / L[r * EQ_N + r];
    }
    for (int r = EQ_N - 1; r >= 0; r--) {
        double v = y[r];
        for (unsigned k = (unsigned)r + 1; k < EQ_N; k++) v -= L[k * EQ_N + r] * w[k];
        w[r] = v / L[r * EQ_N + r];
    }
    for (unsigned i = 0; i < EQ_N; i++) e->w[i] = (float)w[i];
    e->solved = true;
}

/* The newest output ends a sync? A sync that recurs a frame after the last
 * candidate with the same sign, or a sync where one is due after the last
 * trained on, goes into the fit. Returns -1 when the polarity flipped, 2
 * when the taps were solved anew (the output is now in YSF_EQ_UNIT levels
 * around zero), 1 when only added to the fit, else 0. */
static int eq_sync(ysf_eq *e, float dc)
{
    if (e->nz < 20) return 0;
    float m = 0, p = 0;
    for (unsigned j = 0; j < 20; j++) {
        float v = e->z[(e->nz - 20 + j) & 31u] - dc;
        m += v * sync_lv[j];
        p += v * v;
    }
    uint32_t at = e->nz;
    /* a whole number of frames (up to eight, a sync or two missed) after the
     * last sync trained on: where the next sync is due, a weaker match is
     * enough */
    uint32_t since = at - e->conf_at, off = since % FRAME_SYMBOLS;
    bool due = e->conf && since >= FRAME_SYMBOLS - 1 && since < 8u * FRAME_SYMBOLS && (off <= 1 || off >= FRAME_SYMBOLS - 1);
    bool strong = p > 0 && m * m >= EQ_SYNC_CORR * EQ_SYNC_CORR * p * SYNC_LV_SQ;
    if (!strong && !(due && m > 0 && m * m >= EQ_SYNC_DUE * EQ_SYNC_DUE * p * SYNC_LV_SQ)) return 0;
    int8_t sign = m > 0 ? 1 : -1;
    bool after_cand = strong && e->sync_sign == sign && at - e->sync_at >= FRAME_SYMBOLS - 2 && at - e->sync_at <= FRAME_SYMBOLS + 2;
    bool after_conf = due && sign > 0;
    if (strong) {
        e->sync_at = at;
        e->sync_sign = sign;
    }
    if (!after_cand && !after_conf) return 0;
    /* A weak sync (accepted only because one was due there) far off the fit's level is
     * as likely noise matching the pattern after the carrier went: it may neither
     * rescale the taps nor join the fit (one, 1 s after a DM32 over ended, threw the fit
     * away and the FLEX over after it never locked). */
    if (!strong && e->solved) {
        float lvl = m / (SYNC_LV_SQ * (float)YSF_EQ_UNIT);
        if (lvl < EQ_RELEVEL_LO || lvl > EQ_RELEVEL_HI) return 0;
    }
    int r = 1;
    if (sign < 0) {
        /* the radio's audio is inverted: the fit so far was the other way up */
        for (unsigned i = 0; i < EQ_N; i++) e->w[i] = -e->w[i];
        for (unsigned i = 0; i < 32; i++) e->z[i] = -e->z[i];
        memset(e->R, 0, sizeof e->R);
        memset(e->P, 0, sizeof e->P);
        e->fitted = 0;
        e->dd_ok = false;
        e->pol = (int8_t)-e->pol;
        e->sync_sign = 1;
        r = -1;
    }
    if (e->solved && r > 0) {
        /* A sync well off the fit's level (a narrow over after a wide one, another
         * transmitter): rescale the taps at once and let the fit's past go, instead of
         * waiting the ~20 frames its forgetting takes (half a narrow over was lost). */
        float lvl = m / (SYNC_LV_SQ * (float)YSF_EQ_UNIT);
        if (lvl < EQ_RELEVEL_LO || lvl > EQ_RELEVEL_HI) {
            for (unsigned i = 0; i < EQ_N; i++) e->w[i] /= lvl;
            for (unsigned i = 0; i < EQ_N * EQ_N; i++) e->R[i] *= EQ_RELEVEL_KEEP;
            for (unsigned i = 0; i < EQ_N; i++) e->P[i] *= EQ_RELEVEL_KEEP;
        }
    }
    bool was = e->solved;
    eq_fit(e);
    /* The data near this sync may go into the fit only if the taps now put the sync
     * itself on its levels: decisions on levels that are off (a quieter transmission
     * than the last, before the fit has followed) would teach the fit those wrong
     * decisions and hold it there (a narrow over after a wide one, 2026-12-02). */
    e->dd_ok = e->solved;
    for (unsigned j = 0; j < 20 && e->dd_ok; j++) {
        float d = eq_dot(e, eq_first(e, 19 - j)) - (float)(sync_lv[j] * YSF_EQ_UNIT);
        if (d > EQ_DD_MARGIN * YSF_EQ_UNIT || d < -EQ_DD_MARGIN * YSF_EQ_UNIT) e->dd_ok = false;
    }
    e->conf = true;
    e->conf_at = at;
    e->trained++;
    return r < 0 ? r : (e->solved && !was) ? 2 : r;
}

void ysf_demod_copy_eq(ysf_demod *d, const ysf_demod *from)
{
    eq_reset(&d->eq);
    memcpy(d->eq.w, from->eq.w, sizeof d->eq.w);
    d->eq.pol = from->eq.pol;
    d->eq.solved = from->eq.solved;
}

int ysf_demod_polarity(const ysf_demod *d) { return d->eq.pol < 0 ? -1 : 1; }

void ysf_demod_set_polarity(ysf_demod *d, int pol)
{
    if ((pol < 0) == (d->eq.pol < 0) || pol == 0) return;
    for (unsigned i = 0; i < EQ_N; i++) d->eq.w[i] = -d->eq.w[i];
    memset(d->eq.R, 0, sizeof d->eq.R);
    memset(d->eq.P, 0, sizeof d->eq.P);
    d->eq.fitted = 0;
    d->eq.solved = false;
    d->eq.dd_ok = false;
    d->eq.pol = (int8_t)(pol < 0 ? -1 : 1);
}

void ysf_demod_init(ysf_demod *d)
{
    memset(d, 0, sizeof *d);
    eq_reset(&d->eq);
    /* Unlike NXDN (whose preamble absorbs it), YSF has no preamble: the first
     * symbols are the frame sync, so the first symbol instant is sample 0 and
     * no symbol is skipped. The first few matched-filter outputs use
     * zero-padded history (silence before the carrier), which the fast
     * acquisition absorbs. */
    d->t_on = 0;
    d->amp = 0;
}

void ysf_demod_reacquire(ysf_demod *d)
{
    /* A new transmission starts now: fast acquisition again, and the symbol
     * grid restarts at the current sample -- no symbol is skipped. That
     * restart is what makes YSF acquisition possible at all: YSF has no
     * preamble, the first symbols are the frame sync, and a grid left running
     * through the preceding noise would first evaluate an instant ~20 symbols
     * into the carrier, past the whole sync. */
    d->symbols = 0;
    d->t_on = (int64_t)d->count << 16;
    d->prev_on = 0;
    d->prev_z = 0;
    d->fit = 0;
    d->lag = YSF_EQ_DELAY;
}

/* Matched filter at instant t (samples, Q16) */
static int32_t mf(const ysf_demod *d, int64_t t)
{
    int32_t i = (int32_t)(t >> 16);
    unsigned ph = (unsigned)((t & 0xFFFF) * YSF_RX_PHASES >> 16);
    const int16_t *h = ysf_rx_filter[ph];
    int32_t acc = 0;
    for (int m = -YSF_RX_HALF; m <= YSF_RX_HALF; m++) acc += (int32_t)d->ring[(uint32_t)(i + m) & 63u] * h[m + YSF_RX_HALF];
    return acc >> 14;
}

static uint8_t slice(const ysf_demod *d, int32_t y)
{
    int32_t v = y - d->dc, a = d->amp;
    if (v > a) return 1;          /* +3 */
    if (v > 0) return 0;          /* +1 */
    if (v > -a) return 2;         /* -1 */
    return 3;                     /* -3 */
}

int32_t ysf_demod_soft(const ysf_demod *d)
{
    int32_t a = d->amp > AMP_MIN ? d->amp : AMP_MIN;
    return (int32_t)(((int64_t)(d->prev_z - d->dc) << 9) / a);   /* the outer level (2 x amp / ... ) lands near 3 x 256 */
}

size_t ysf_demod_samples(ysf_demod *d, const int16_t *in, size_t n, uint8_t *dibits, size_t cap)
{
    size_t w = 0;
    for (size_t s = 0; s < n; s++) {
        d->ring[d->count & 63u] = ysf_hpf_inverse_step(&d->post, ysf_deemph_inverse_step(&d->deemph, in[s]));
        d->count++;
        /* every instant whose filter span is now in the ring */
        while (w < cap && (d->t_on >> 16) + YSF_RX_HALF <= (int64_t)d->count - 1) {
            int32_t on = mf(d, d->t_on);
            int32_t mid = mf(d, d->t_on - SPS_Q16 / 2);
            /* the equalizer: its output (YSF_EQ_DELAY symbols back) is what is sliced */
            ysf_eq *q = &d->eq;
            q->u[q->n++ & (YSF_EQ_RING - 1u)] = (float)mid;
            q->u[q->n++ & (YSF_EQ_RING - 1u)] = (float)on;
            if (q->n < 2u * (YSF_EQ_DELAY + 1u)) {
                /* a new demodulator: the output's window still centres before the first
                 * symbol (silence); the first dibit is the first symbol's */
                d->t_on += SPS_Q16;
                d->prev_on = on;
                continue;
            }
            float zf = eq_dot(q, eq_first(q, 0));
            int32_t z = zf > 2e9f ? 2000000000 : zf < -2e9f ? -2000000000 : (int32_t)zf;
            if (d->lag) {
                /* an acquisition starts at the current instant, but the equalizer's output is
                 * still the YSF_EQ_DELAY symbols before it: sliced on the levels held, they
                 * take no part in the acquisition (a noise burst before a carrier seeded
                 * the levels from three noise symbols) */
                d->lag--;
                dibits[w++] = slice(d, z);
                q->z[q->nz++ & 31u] = zf;
                d->t_on += SPS_Q16;
                d->prev_on = on;
                d->prev_z = z;
                continue;
            }
            /* Levels. The fourth symbol seeds the offset (zero: the sync's
             * first symbols are unbalanced data, and their mean is data, not
             * offset) and the outer level (+-3 units) from the mean magnitude
             * of the first four symbols around zero. While acquiring, the
             * offset is decision directed, fast; then both are decision
             * directed, slow: the offset moves by the symbol's distance from
             * its ideal level, the outer level follows the outer symbols'
             * magnitude. The threshold between the inner and outer levels
             * sits at 2/3 of it. Once the equalizer is solved its fit sets the
             * levels (offset zero, +-3 YSF_EQ_UNIT); only the outer level still
             * follows, very slowly (one transmitter deviates a little more than
             * another). */
            static const int8_t lv[4] = { 1, 3, -1, -3 };
            unsigned shift = d->symbols < ACQ_SYMBOLS ? 3 : d->symbols < 400 ? 5 : 6;
            d->last4[d->symbols & 3u] = z;
            if (q->solved) {
                /* the equalizer's fit puts the levels at +-1 / +-3 YSF_EQ_UNIT around zero;
                 * each acquisition starts from there (open-squelch noise drags the slow
                 * tracking far up, and a quieter carrier after it never pulls it back) */
                d->dc = 0;
                if (d->symbols == 3 || d->outer <= 0) d->outer = 3 * YSF_EQ_UNIT;
            } else if (d->symbols == 3) {
                d->dc = 0;
                int32_t m = 0;
                for (unsigned k = 0; k < 4; k++) m += d->last4[k] > 0 ? d->last4[k] : -d->last4[k];
                d->outer = m / 4;
            }
            int32_t dev = z - d->dc, mag = dev < 0 ? -dev : dev;
            d->amp = d->outer * 2 / 3;
            uint8_t sym = slice(d, z);
            dibits[w++] = sym;
            int32_t miss = z - (d->dc + lv[sym] * d->outer / 3);
            if (q->solved) {
                if (sym == 1 || sym == 3) d->outer += (mag - d->outer) >> EQ_OUTER_SHIFT;
            } else if (d->symbols >= 4) {
                if (d->symbols < ACQ_SYMBOLS) {
                    d->dc += miss >> shift;
                    if (mag * 2 > d->outer) d->outer += (mag - d->outer) >> shift;
                } else {
                    d->dc += miss >> shift;
                    if (sym == 1 || sym == 3) d->outer += (mag - d->outer) >> shift;
                }
            }
            /* How well the symbols sit on their levels: the mean distance from the decided level.
             * A signal sits close (a few percent of the outer level at a usable C/N); noise
             * spreads evenly between the levels, a sixth of the outer level on average */
            d->fit += ((miss < 0 ? -miss : miss) - d->fit) >> 3;
            /* The radio's receive audio has no squelch edge. While the caller hunts for sync (on
             * noise, or before a carrier) and, after an acquisition, the symbols still don't sit
             * on their levels (the mean distance over 1/7 of the outer level: noise 1/6, a signal
             * at 6 dB C/N 1/9), the levels and timing are acquired again. A transmission that
             * starts is met by an acquisition within 32 symbols, inside its first frame
             * (docs/ysf-c4fm.md, joining a call) */
            /* The swing between successive symbols (offset-free): four equiprobable levels
             * swing ~0.8 of the outer level. A transmission much quieter than the levels held
             * (a narrow over after loud open-squelch noise) sits inside one decision band:
             * every symbol decides the same, the offset parks on that level and the fit looks
             * perfect - the swing is what still shows it (an SDR recording, 2026-12-02). */
            {
                int32_t dz = z - d->prev_z;
                d->swing += ((dz < 0 ? -dz : dz) - d->swing) >> 4;
            }
            if (d->onset_reacquire && d->symbols >= ONSET_GUARD && (d->fit * 7 > d->outer || d->swing * 4 < d->outer)) {
                d->symbols = 0;
                d->fit = 0;
                d->lag = YSF_EQ_DELAY;
                d->onsets++;
            }
            /* Gardner, (y_k - y_k-1) * y_k-1/2 normalized by the level squared, on the symbol
             * pairs that cross the offset only. Between two symbols of the same sign the
             * mid-sample sits near a peak and its term cancels the crossings' on average.
             * Gated until the levels are seeded: before that the terms are meaningless and
             * only kick the timing grid around. Once the equalizer is solved, on its output
             * (open eye, fixed levels); before, on the matched filter's. */
            int32_t a = d->amp > AMP_MIN ? d->amp : AMP_MIN;
            int64_t e;
            if (q->solved) {
                /* equalized: on the equalized symbols (YSF_EQ_DELAY back), whose eye is open */
                float zm = eq_dot(q, eq_first(q, 0) - 1u);
                int32_t zmid = zm > 2e9f ? 2000000000 : zm < -2e9f ? -2000000000 : (int32_t)zm;
                e = d->symbols >= 4 && (z > d->dc) != (d->prev_z > d->dc) ? (int64_t)(z - d->prev_z) * (zmid - d->dc) : 0;
            } else {
                /* not solved: the equalizer is the identity (times the polarity), so the
                 * levels' offset is the matched filter's, times the polarity */
                int32_t dcr = q->pol < 0 ? -d->dc : d->dc;
                e = d->symbols >= 4 && (on > dcr) != (d->prev_on > dcr) ? (int64_t)(on - d->prev_on) * (mid - dcr) : 0;
            }
            int64_t norm = e * 65536 / ((int64_t)a * a);
            if (norm > (1 << 16)) norm = 1 << 16;
            if (norm < -(1 << 16)) norm = -(1 << 16);
            d->last_error = (int32_t)norm;
            d->t_on += SPS_Q16 - (norm >> (d->symbols < ACQ_SYMBOLS ? TIMING_ACQ_SHIFT : TIMING_TRACK_SHIFT));
            d->prev_on = on;
            d->prev_z = z;
            /* the equalizer learns on the frame syncs, and (once solved) a little on the
             * data decided with margin within two frames of one: the sync alone is one
             * pattern, and taps fitted to it leave the response to long runs of a level
             * (low frequencies) to chance - one frame in five of the FLEX recording failed */
            if (q->dd_ok && q->nz - q->conf_at < 2u * FRAME_SYMBOLS) {   /* near a sync on its levels: a signal, and in step */
                float dz = zf - (float)(lv[sym] * YSF_EQ_UNIT);
                if (dz < EQ_DD_MARGIN * YSF_EQ_UNIT && dz > -EQ_DD_MARGIN * YSF_EQ_UNIT)
                    eq_add(q, eq_first(q, 0), lv[sym], EQ_DD_WEIGHT);
            }
            q->z[q->nz++ & 31u] = zf;
            if (q->n >= YSF_EQ_TAPS + 40u) {
                int r = eq_sync(q, (float)d->dc);
                if (r < 0) {
                    d->dc = -d->dc;
                    d->prev_z = -d->prev_z;
                } else if (r == 2) {
                    /* first solve: the output's scale and offset are the equalizer's own now */
                    d->dc = 0;
                    d->outer = 3 * YSF_EQ_UNIT;
                    d->amp = 2 * YSF_EQ_UNIT;
                }
            }
            d->symbols++;
        }
    }
    return w;
}
