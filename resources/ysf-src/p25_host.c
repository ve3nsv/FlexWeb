/* SPDX-License-Identifier: GPL-3.0-or-later */
/* FlexWeb's P25 Phase 1 receiver (p25_host.h). The data units and their codes
 * are RadioFoundry's (p25/p25_unit.c, fec/, MIT); the demodulator and the call
 * tracking are FlexWeb's.
 *
 * The demodulator works on whole data units, not symbol by symbol: every unit
 * starts with a sync of 24 known symbols, whose correlation gives its timing,
 * level, offset and polarity at once. Nothing has to settle, so the first
 * header of a call is read, and no call's level or offset disturbs the next.
 * The equalizer (T/2 spaced, +-3 symbols) is a least-squares fit over the
 * unit's known symbols (sync and network ID) and its own clear decisions, and
 * is kept for the next unit: a radio's FM audio is not flat in phase (the
 * FLEX-6400's DFM audio, see ysf_modem.h). */
#if defined(_MSC_VER) && !defined(__clang__)
#pragma optimize("", off)   /* FlexWeb: cl.exe /O2 hung in code generation on this tree (CI 193); README-vendoring.md */
#endif
#include "p25_host.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "p25/p25.h"
#include "air/air_syms.h"
#include "mbe/mbe.h"
#include "mbe/imbe.h"

#define OS 6                    /* 8 kHz -> 48 kHz */
#define SPS 10                  /* samples per symbol there */
#define IN_HALF 6               /* the interpolator reaches +-6 input samples */
#define FIR_LEN (2 * IN_HALF * OS + SPS)
#define SYNC 24
#define NID_SYMS P25_HEAD_SYMS
#define EQ_TAPS 13
#define EQ_N (EQ_TAPS + 1)      /* and an offset */
#define EQ_REACH (3 * SPS)
#define YCAP 24576              /* 0.5 s: two LDUs and what surrounds them */
#define PAD (EQ_REACH + 2)

#define CORR_HUNT 0.80f         /* normalized correlation of a sync, anywhere */
#define CORR_DUE 0.50f          /* ... where the next unit's is due */
#define DUE_SLACK 12            /* +- samples around it */
#define COAST_MAX 2             /* LDUs in a row placed without a readable head */
#define KNOWN_WEIGHT 1.0
#define DD_WEIGHT 0.3
#define DD_MARGIN 0.4f          /* a decision this close to its level joins the fit */
#define EQ_KEEP 0.5             /* of the units before, in the next one's fit */
#define EQ_RIDGE 0.02           /* pulls toward the taps held, per unit of input power */

struct p25_host {
	p25_host_cbs_t cbs;
	void *ctx;
	uint16_t rx_nac;

	float fir[FIR_LEN];
	float in[2 * IN_HALF + 2];      /* the last input samples */
	float y[YCAP];                  /* matched filter output at 48 kHz */
	size_t ny;
	size_t scan;                    /* hunting: the next position to look at */
	bool due;                       /* a unit is expected at `next` */
	size_t next;
	unsigned coasted;

	float w[EQ_N];
	double R[EQ_N][EQ_N], P[EQ_N];  /* the fit's past */
	int sign;                       /* of the last unit, 0 none yet */
	float gain, off;
	float evm;
	uint8_t last_duid;
	uint32_t units, coast_total;

	bool active, have_alg;          /* have_alg: encrypted or not is known */
	p25_host_call_t call;
	imbe_dec_state_t imbe_s;
	mbe_params_t imbe_p;
	mbe_state_t mbe_s;
	mbe_frame_t mbe_prev, mbe_cur;
	int32_t mbe_buf[MBE_BUF_WORDS];
	imbe_mem_t dec;
};

static const uint64_t kSync = 0x5575F5FF77FFull;
static const float kLevel[4] = { 1, 3, -1, -3 };   /* by dibit */

static float sync_lv(unsigned i) { return kLevel[(kSync >> (46 - 2 * i)) & 3]; }

/* ---- the matched filter: interpolate to 48 kHz, and average one symbol
 * (sin(x)/x: what TIA-102 gives the C4FM receiver) ---- */
static void make_fir(p25_host_t *h)
{
	double lp[2 * IN_HALF * OS + 1], sum = 0;
	const int half = IN_HALF * OS;
	for (int i = -half; i <= half; i++) {
		double x = 2 * 3700.0 / 48000.0 * i, a = 3.14159265358979 * x;
		double win = 0.5 + 0.5 * cos(3.14159265358979 * i / (half + 1));
		lp[i + half] = (i ? sin(a) / a : 1.0) * win;
	}
	for (int i = 0; i < FIR_LEN; i++) {
		double v = 0;
		for (int k = 0; k < SPS; k++)
			if (i - k >= 0 && i - k <= 2 * half) v += lp[i - k];
		h->fir[i] = (float)v;
		sum += v;
	}
	for (int i = 0; i < FIR_LEN; i++) h->fir[i] = (float)(h->fir[i] * OS / sum);
}

static void push_sample(p25_host_t *h, float x)
{
	const int cap = (int)(sizeof h->in / sizeof h->in[0]);
	memmove(h->in, h->in + 1, sizeof(float) * (size_t)(cap - 1));
	h->in[cap - 1] = x;
	for (int p = 0; p < OS; p++) {
		float v = 0;
		for (int k = p, i = cap - 1; k < FIR_LEN && i >= 0; k += OS, i--) v += h->fir[k] * h->in[i];
		h->y[h->ny++] = v;
	}
}

/* ---- sync ---- */
/* Normalized correlation of the 24 sync symbols at y[at], with the level and offset it implies */
static float sync_corr(const float *y, float *gain, float *off)
{
	float sy = 0, syy = 0, sx = 0, sxx = 0, sxy = 0;
	for (unsigned i = 0; i < SYNC; i++) {
		float v = y[i * SPS], l = sync_lv(i);
		sy += v; syy += v * v; sx += l; sxx += l * l; sxy += v * l;
	}
	float vx = sxx - sx * sx / SYNC, vy = syy - sy * sy / SYNC, c = sxy - sx * sy / SYNC;
	if (gain) *gain = c / vx;
	if (off) *off = (sy - c / vx * sx) / SYNC;
	return vy > 1.0f ? c / sqrtf(vx * vy) : 0;
}

/* The best sync in y[lo..hi]; returns its correlation (signed) */
static float best_sync(const p25_host_t *h, size_t lo, size_t hi, size_t *at)
{
	float best = 0;
	for (size_t i = lo; i <= hi; i++) {
		float c = sync_corr(h->y + i, NULL, NULL);
		if (fabsf(c) > fabsf(best)) { best = c; *at = i; }
	}
	return best;
}

/* ---- equalizer ---- */
static float eq_in(const p25_host_t *h, size_t at, unsigned sym, unsigned tap)
{
	return (h->y[at + sym * SPS + tap * (SPS / 2) - EQ_REACH] - h->off) / h->gain;
}

static void soft(const p25_host_t *h, const float *w, size_t at, unsigned n, float *z)
{
	for (unsigned s = 0; s < n; s++) {
		float v = w[EQ_TAPS];
		for (unsigned t = 0; t < EQ_TAPS; t++) v += w[t] * eq_in(h, at, s, t);
		z[s] = v;
	}
}

static uint8_t slice(float z) { return z > 2 ? 1 : z > 0 ? 0 : z > -2 ? 2 : 3; }

static void eq_add(double R[EQ_N][EQ_N], double *P, const p25_host_t *h, size_t at, unsigned s, float level, double weight)
{
	double x[EQ_N];
	for (unsigned t = 0; t < EQ_TAPS; t++) x[t] = eq_in(h, at, s, t);
	x[EQ_TAPS] = 1;
	for (unsigned r = 0; r < EQ_N; r++) {
		P[r] += weight * x[r] * level;
		for (unsigned c = 0; c <= r; c++) R[r][c] += weight * x[r] * x[c];
	}
}

/* Cholesky; the ridge pulls toward the taps in w, so a few symbols move them only as far as they say */
static bool eq_solve(double R[EQ_N][EQ_N], const double *P, float *w)
{
	double L[EQ_N][EQ_N], b[EQ_N], v[EQ_N], tr = 0;
	for (unsigned i = 0; i < EQ_N; i++) tr += R[i][i];
	double ridge = EQ_RIDGE * tr / EQ_N + 1e-9;
	for (unsigned r = 0; r < EQ_N; r++) {
		b[r] = P[r] + ridge * w[r];
		for (unsigned c = 0; c <= r; c++) {
			double a = R[r][c] + (r == c ? ridge : 0);
			for (unsigned k = 0; k < c; k++) a -= L[r][k] * L[c][k];
			if (r == c) {
				if (a <= 0) return false;
				L[r][r] = sqrt(a);
			} else
				L[r][c] = a / L[c][c];
		}
	}
	for (unsigned r = 0; r < EQ_N; r++) {
		double a = b[r];
		for (unsigned k = 0; k < r; k++) a -= L[r][k] * v[k];
		v[r] = a / L[r][r];
	}
	for (int r = EQ_N - 1; r >= 0; r--) {
		double a = v[r];
		for (unsigned k = (unsigned)r + 1; k < EQ_N; k++) a -= L[k][r] * v[k];
		v[r] = a / L[r][r];
	}
	for (unsigned i = 0; i < EQ_N; i++) w[i] = (float)v[i];
	return true;
}

static float evm_of(const float *z, unsigned n)
{
	float e = 0;
	for (unsigned s = 0; s < n; s++) {
		float d = z[s] - kLevel[slice(z[s])];
		e += d * d;
	}
	return sqrtf(e / (float)n);
}

static void eq_forget(p25_host_t *h)
{
	memset(h->R, 0, sizeof h->R);
	memset(h->P, 0, sizeof h->P);
	memset(h->w, 0, sizeof h->w);
	h->w[EQ_TAPS / 2] = 1;
}

/* The unit's head (sync and network ID) at y[at] through taps w */
static int read_head(const p25_host_t *h, const float *w, size_t at, uint16_t *nac, uint8_t *duid)
{
	float z[NID_SYMS];
	uint8_t air[(NID_SYMS + 3) / 4 + 1] = { 0 };
	soft(h, w, at, NID_SYMS, z);
	for (unsigned s = 0; s < NID_SYMS; s++) air_sym_put(air, (uint16_t)s, slice(z[s]));
	int e = p25_nid_get(air, nac, duid);
	return e >= 0 && p25_unit_syms(*duid) ? e : -1;
}

/* The whole unit: fit the equalizer to it, twice, and slice */
static void read_unit(p25_host_t *h, size_t at, unsigned n, bool head_ok, uint16_t nac, uint8_t duid, uint8_t *air)
{
	float z[P25_UNIT_SYMS_MAX], w[EQ_N], best[EQ_N];
	double R[EQ_N][EQ_N], P[EQ_N];
	uint8_t head[P25_UNIT_BYTES_MAX];
	soft(h, h->w, at, n, z);
	float e0 = evm_of(z, n);
	memcpy(best, h->w, sizeof best);
	memcpy(w, h->w, sizeof w);
	if (head_ok) p25_unit_begin(head, NID_SYMS, nac, duid, 0);
	for (unsigned pass = 0; pass < 3; pass++) {
		for (unsigned r = 0; r < EQ_N; r++) {
			P[r] = EQ_KEEP * h->P[r];
			for (unsigned c = 0; c < EQ_N; c++) R[r][c] = EQ_KEEP * h->R[r][c];
		}
		for (unsigned s = 0; s < n; s++) {
			/* the status symbol in the head (35) is not known */
			if (s < SYNC || (head_ok && s < NID_SYMS && s != 35))
				eq_add(R, P, h, at, s, s < SYNC ? sync_lv(s) : kLevel[air_sym_get(head, (uint16_t)s)], KNOWN_WEIGHT);
			else {
				float l = kLevel[slice(z[s])];
				if (fabsf(z[s] - l) < DD_MARGIN || (fabsf(l) == 3 && fabsf(z[s]) > 3)) eq_add(R, P, h, at, s, l, DD_WEIGHT);
			}
		}
		if (!eq_solve(R, P, w)) break;
		soft(h, w, at, n, z);
		float e = evm_of(z, n);
		if (e < e0) { e0 = e; memcpy(best, w, sizeof best); }
	}
	soft(h, best, at, n, z);
	h->evm = e0;
	memset(air, 0, P25_UNIT_BYTES_MAX);
	for (unsigned s = 0; s < n; s++) air_sym_put(air, (uint16_t)s, slice(z[s]));
	if (head_ok && e0 < 0.45f) {    /* noise must not teach it */
		memcpy(h->w, best, sizeof best);
		memcpy(h->R, R, sizeof R);
		memcpy(h->P, P, sizeof P);
	}
}

/* ---- the call ---- */
static void event(p25_host_t *h, int ev)
{
	if (h->cbs.call) h->cbs.call(h->ctx, &h->call, ev);
}

static void end_call(p25_host_t *h)
{
	if (!h->active) return;
	h->active = false;
	event(h, 2);
}

static void start_call(p25_host_t *h, uint16_t nac, bool late)
{
	memset(&h->call, 0, sizeof h->call);
	h->active = true;
	h->have_alg = false;
	h->call.nac = nac;
	h->call.late = late;
	h->call.played = !h->rx_nac || h->rx_nac == nac;
	imbe_dec_init(&h->dec);
}

static void link_control(p25_host_t *h, const uint8_t *raw)
{
	p25_lc_t lc;
	if (!p25_lc_parse(raw, &lc)) return;
	h->call.unit_call = lc.lcf == P25_LCF_UNIT;
	h->call.emergency = lc.emergency;
	h->call.tgid = lc.tgid;
	h->call.dst = lc.dst;
	h->call.src = lc.src;
}

static void on_unit(p25_host_t *h, const uint8_t *u, uint16_t nac, uint8_t duid)
{
	uint8_t raw[P25_HDR_BYTES];
	if (duid == P25_DUID_HDU) {
		if (p25_hdu_get(u, raw) < 0) return;    /* the LDU behind it opens the call */
		end_call(h);
		start_call(h, nac, false);
		h->call.units = 1;
		h->call.encrypted = raw[10] != P25_ALGID_CLEAR;
		h->have_alg = true;
		h->call.tgid = (uint16_t)(raw[13] << 8 | raw[14]);
		event(h, 0);
		return;
	}
	if (duid == P25_DUID_TDU || duid == P25_DUID_TDULC) {
		end_call(h);
		return;
	}
	if (duid != P25_DUID_LDU1 && duid != P25_DUID_LDU2) return;

	int r = duid == P25_DUID_LDU1 ? p25_ldu_lc_get(u, raw) : p25_ldu_es_get(u, raw);
	bool start = !h->active || h->call.nac != nac;
	if (start) {
		if (r < 0) return;                      /* noise that read as a head */
		end_call(h);
		start_call(h, nac, true);
	}
	p25_host_call_t was = h->call;
	h->call.units++;
	if (r >= 0 && duid == P25_DUID_LDU1) link_control(h, raw);
	if (r >= 0 && duid == P25_DUID_LDU2) {
		h->call.encrypted = raw[9] != P25_ALGID_CLEAR;
		h->have_alg = true;
	}
	if (start) event(h, 0);
	else if (was.tgid != h->call.tgid || was.src != h->call.src || was.dst != h->call.dst ||
		 was.encrypted != h->call.encrypted || was.emergency != h->call.emergency || was.unit_call != h->call.unit_call)
		event(h, 1);
	/* a call joined in the middle: silent until it is known not to be encrypted */
	if (!h->call.played || h->call.encrypted || !h->have_alg) return;
	for (uint8_t i = 0; i < P25_VOICE_FRAMES; i++) {
		uint8_t bits[P25_IMBE_BYTES];
		int16_t pcm[MBE_FRAME_LEN];
		int errs = p25_ldu_voice_get(u, i, bits);
		h->call.voice_frames++;
		if (imbe_dec_frame(&h->dec, bits, (uint8_t)errs, pcm)) h->call.bad_frames++;
		if (h->cbs.speech) h->cbs.speech(h->ctx, pcm, MBE_FRAME_LEN);
	}
}

/* ---- framing ---- */
static void consume(p25_host_t *h, size_t keep)
{
	if (keep > h->ny) keep = h->ny;
	memmove(h->y, h->y + keep, (h->ny - keep) * sizeof h->y[0]);
	h->ny -= keep;
	h->scan = h->scan > keep ? h->scan - keep : 0;
	h->next = h->next > keep ? h->next - keep : 0;
	if (h->scan < PAD) h->scan = PAD;
}

static void hunt(p25_host_t *h, size_t from)
{
	h->due = false;
	h->coasted = 0;
	h->scan = from;
	h->last_duid = 0xFF;
}

/* A signal smeared too much for the taps held: fit them to this one sync and
 * see whether the network ID reads. Its code says whether that was right. */
static int learn_head(p25_host_t *h, size_t at, uint16_t *nac, uint8_t *duid)
{
	double R[EQ_N][EQ_N] = { { 0 } }, P[EQ_N] = { 0 };
	float w[EQ_N] = { 0 };
	w[EQ_TAPS / 2] = 1;
	for (unsigned s = 0; s < SYNC; s++) eq_add(R, P, h, at, s, sync_lv(s), KNOWN_WEIGHT);
	if (!eq_solve(R, P, w)) return -1;
	int e = read_head(h, w, at, nac, duid);
	if (e < 0) return -1;
	eq_forget(h);
	memcpy(h->w, w, sizeof h->w);
	return e;
}

static void process(p25_host_t *h)
{
	uint8_t air[P25_UNIT_BYTES_MAX];
	for (;;) {
		size_t at = 0;
		float c;
		if (h->due) {
			if (h->ny < h->next + DUE_SLACK + (NID_SYMS * SPS) + PAD) return;
			c = best_sync(h, h->next - DUE_SLACK, h->next + DUE_SLACK, &at);
			if (h->sign * c < CORR_DUE) at = h->next, c = 0;
		} else {
			/* the first correlation over the threshold, then its peak */
			size_t end = h->ny > NID_SYMS * SPS + PAD + SPS ? h->ny - (NID_SYMS * SPS + PAD + SPS) : 0;
			while (h->scan < end && fabsf(sync_corr(h->y + h->scan, NULL, NULL)) < CORR_HUNT) h->scan++;
			if (h->scan >= end) {
				if (h->scan > 4 * PAD) consume(h, h->scan - 2 * PAD);
				return;
			}
			c = best_sync(h, h->scan, h->scan + SPS, &at);
		}
		int sign = c > 0 ? 1 : c < 0 ? -1 : 0;
		if (sign) sync_corr(h->y + at, &h->gain, &h->off);      /* the gain carries the sign: from here it is upright */

		uint16_t nac = 0;
		uint8_t duid = 0;
		int errs = -1;
		if (sign) {
			float flat[EQ_N] = { 0 };
			flat[EQ_TAPS / 2] = 1;
			errs = read_head(h, h->w, at, &nac, &duid);
			if (errs < 0) {
				errs = read_head(h, flat, at, &nac, &duid);
				if (errs >= 0) eq_forget(h);
				else if (!h->due) errs = learn_head(h, at, &nac, &duid);
			}
		}
		bool head_ok = errs >= 0;
		if (head_ok && h->active && h->due && nac != h->call.nac && errs > 4) head_ok = false;
		if (!head_ok) {
			if (h->due && h->active && h->coasted < COAST_MAX &&
			    (h->last_duid == P25_DUID_LDU1 || h->last_duid == P25_DUID_LDU2 || h->last_duid == P25_DUID_HDU)) {
				/* a fade over the head: LDU1 and LDU2 take turns */
				duid = h->last_duid == P25_DUID_LDU1 ? P25_DUID_LDU2 : P25_DUID_LDU1;
				nac = h->call.nac;
			} else {
				if (h->due) {
					end_call(h);
					hunt(h, h->next > 2 * DUE_SLACK + PAD ? h->next - 2 * DUE_SLACK : PAD);
				} else {
					h->scan = at + SPS;
				}
				continue;
			}
		}
		unsigned n = p25_unit_syms(duid);
		if (h->ny < at + (size_t)n * SPS + PAD) {       /* wait for all of it */
			if (at > 4 * PAD) {
				size_t drop = at - 2 * PAD;
				consume(h, drop);
			}
			return;
		}
		read_unit(h, at, n, head_ok, nac, duid, air);
		if (head_ok) {
			h->sign = sign;
			h->coasted = 0;
			h->units++;
		} else {
			h->coasted++;
			h->coast_total++;
		}
		h->last_duid = duid;
		on_unit(h, air, nac, duid);
		h->next = at + (size_t)n * SPS;
		h->due = true;
		if (duid == P25_DUID_TDU || duid == P25_DUID_TDULC) hunt(h, h->next - DUE_SLACK);
		if (at + (size_t)n * SPS > 4 * PAD) consume(h, at + (size_t)n * SPS - 2 * PAD);
	}
}

/* ---- */
p25_host_t *p25_host_create(const p25_host_cbs_t *cbs, void *ctx)
{
	p25_host_t *h = calloc(1, sizeof *h);
	if (!h) return NULL;
	if (cbs) h->cbs = *cbs;
	h->ctx = ctx;
	h->dec.s = &h->imbe_s;
	h->dec.p = &h->imbe_p;
	h->dec.mbe.s = &h->mbe_s;
	h->dec.mbe.prev = &h->mbe_prev;
	h->dec.mbe.cur = &h->mbe_cur;
	h->dec.mbe.buf = h->mbe_buf;
	imbe_dec_init(&h->dec);
	make_fir(h);
	eq_forget(h);
	h->gain = 1;
	h->ny = PAD;                    /* silence before the first sample */
	hunt(h, PAD);
	return h;
}

void p25_host_destroy(p25_host_t *h) { free(h); }
void p25_host_set_rx_nac(p25_host_t *h, uint16_t nac) { h->rx_nac = nac & 0xFFF; }

void p25_host_rx(p25_host_t *h, const int16_t *in, size_t n)
{
	while (n) {
		size_t take = n > 160 ? 160 : n;
		if (h->ny + take * OS > YCAP) {         /* cannot happen: process() keeps under two units */
			end_call(h);
			consume(h, h->ny - PAD);
			hunt(h, PAD);
		}
		for (size_t i = 0; i < take; i++) push_sample(h, in[i]);
		in += take;
		n -= take;
		process(h);
	}
}

void p25_host_rx_reset(p25_host_t *h)
{
	end_call(h);
	memset(h->y, 0, PAD * sizeof h->y[0]);
	h->ny = PAD;
	hunt(h, PAD);
}

bool p25_host_rx_synced(const p25_host_t *h) { return h->active; }
int p25_host_rx_quality(const p25_host_t *h)
{
	/* 0.5 is noise: half way to the next level, on average 0.58 */
	int q = (int)((0.55f - h->evm) * 200);
	return !h->active ? 0 : q < 0 ? 0 : q > 100 ? 100 : q;
}
int p25_host_rx_polarity(const p25_host_t *h) { return h->sign; }
void p25_host_rx_stats(const p25_host_t *h, uint32_t *units, uint32_t *coasted)
{
	if (units) *units = h->units;
	if (coasted) *coasted = h->coast_total;
}
