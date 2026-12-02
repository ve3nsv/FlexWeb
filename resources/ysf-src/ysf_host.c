/* SPDX-License-Identifier: GPL-3.0-or-later */
/* FlexWeb's YSF voice link (ysf_host.h). The call tracking (merge_dch, the
 * DG-ID squelch, start / end rules) and the transmit sequencing follow
 * core/ysf/ysf_engine.c of DM32-nxdn-p25 (lyra XE1POC, GPL-3.0-or-later),
 * reworked for a host that has the whole C4FM signal as 8 kHz samples: the
 * frame sync search here replaces RadioFoundry's air framer. */
#if defined(_MSC_VER) && !defined(__clang__)
#pragma optimize("", off)   /* FlexWeb: cl.exe /O2 hung in code generation on this tree (CI 193); README-vendoring.md */
#endif
#include "ysf_host.h"

#include <stdlib.h>
#include <string.h>

#include "ysf/ysf_frame.h"
#include "ysf/ysf_modem.h"
#include "ysf/ysf_tx.h"
#include "ysf/ysf_voice.h"
#include "fec/imbe88.h"
#include "dmr/ambe/ambeFec.h"
#include "mbe/mbe.h"
#include "mbe/imbe.h"
#include "mbe/mbe_est.h"
#include "mbelib/mbelib.h"

#define DIB_CAP 4096            /* receive dibit buffer (8.5 frames) */
#define HIST 4096               /* receive samples kept for the look back (0.5 s) */
#define LOST_FRAMES 4           /* missed syncs before the call is over (Yaesu N2) */
#define TXQ 16                  /* encoded voice blocks held, 320 ms */
#define TXQ_KEEP 15             /* ... at most this many after a top-up (newest kept) */
#define STOP_MAX_FRAMES 4       /* communication frames after the key, at most (the queue drains in 4) */

struct ysf_host {
	ysf_host_cbs_t cbs;
	void *ctx;
	uint8_t rx_dgid;

	/* ---- receive ---- */
	ysf_demod dem;
	uint8_t dib[DIB_CAP];
	uint32_t dsamp[DIB_CAP];  /* the sample count when each dibit came out */
	size_t ndib;            /* dibits held */
	int16_t hist[HIST];     /* the last samples, indexed by count % HIST */
	uint32_t hcount;        /* samples in */
	size_t scan;            /* hunting: next position to look for a sync from */
	bool locked;
	size_t next;            /* locked: where the next frame's sync is expected */
	unsigned missed;
	uint32_t frames, fich_fail;
	int quality;

	bool active, played;
	ysf_host_call_t call;

	/* full rate (IMBE) decoder */
	imbe_dec_state_t imbe_s;
	mbe_params_t imbe_p;
	mbe_state_t mbe_s;
	mbe_frame_t mbe_prev, mbe_cur;
	int32_t mbe_buf[MBE_BUF_WORDS];
	imbe_mem_t imbe_dec;
	bool imbe_fresh;

	/* half rate (AMBE+2) decoder: mbelib */
	mbe_parms amb_cur, amb_prev, amb_prev_enh;
	float amb_gain;
	bool amb_fresh;

	/* ---- transmit ---- */
	bool tx_on, tx_stop, tx_ended, tx_done;
	ysf_tx_config txcfg;
	ysf_mod mod;
	unsigned frame_no;      /* next sequence frame: 0 header, 1..last_cc, terminator */
	unsigned stop_frames;
	uint8_t frame[YSF_FRAME_BYTES];
	uint8_t tx_dib[YSF_FRAME_DIBITS];
	unsigned tx_dib_pos, tx_dib_n;
	int16_t pend[32];
	unsigned pend_n, pend_pos;
	bool flushed;
	uint8_t stage[YSF_BLOCKS][FEC_IMBE88_BYTES];
	uint8_t q[TXQ][FEC_IMBE88_BYTES];
	unsigned q_head, q_n;
	int16_t spk[MBE_FRAME_LEN];       /* speech waiting for a whole block */
	unsigned spk_n;
	uint32_t filler;

	/* full rate (IMBE) encoder */
	imbe_state_t enc_s;
	mbe_est_state_t enc_est;
	mbe_params_t enc_p;
	int32_t enc_buf[MBE_BUF_WORDS];
	imbe_enc_mem_t imbe_enc;
};

/* ------------------------------------------------------------------ */
/* receive                                                            */
/* ------------------------------------------------------------------ */

static void copy_call(char dst[YSF_HOST_CALL_LEN], const uint8_t *data, unsigned n)
{
	unsigned len = n;
	while (len && (data[len - 1] == ' ' || data[len - 1] == 0))
		len--;
	for (unsigned i = 0; i < len; i++) {
		uint8_t c = data[i];
		dst[i] = (c >= 32 && c < 127) ? (char)c : '?';
	}
	dst[len] = '\0';
}

/* The DG-ID squelch (ysf_engine.c wanted()): every call, or ours, 0 and Break Out */
static bool wanted(const ysf_host_t *h, const ysf_fich *f)
{
	if (!h->rx_dgid)
		return true;
	return f->sc == h->rx_dgid || f->sc == 0 || f->sc == 127;
}

static void merge_dch(ysf_host_t *h, const ysf_fich *f, const uint8_t *dch, unsigned dch_len,
		      const uint8_t *dch2, bool dch2_valid)
{
	ysf_host_call_t *c = &h->call;
	if (!dch_len)
		return;
	if (f->fi == YSF_FI_HEADER || f->fi == YSF_FI_TERMINATOR) {
		copy_call(c->dest, dch, 10);
		copy_call(c->src, dch + 10, 10);
		if (dch2_valid) {
			copy_call(c->down, dch2, 10);
			copy_call(c->up, dch2 + 10, 10);
		}
		return;
	}
	switch (f->dt) {
	case YSF_DT_VD_MODE1:
		if (f->fn == 0) {
			copy_call(c->dest, dch, 10);
			copy_call(c->src, dch + 10, 10);
		} else if (f->fn == 1) {
			copy_call(c->down, dch, 10);
			copy_call(c->up, dch + 10, 10);
		}
		break;
	case YSF_DT_VD_MODE2:
		if (f->fn == 0)
			copy_call(c->dest, dch, 10);
		else if (f->fn == 1)
			copy_call(c->src, dch, 10);
		else if (f->fn == 2)
			copy_call(c->down, dch, 10);
		else if (f->fn == 3)
			copy_call(c->up, dch, 10);
		break;
	case YSF_DT_DATA_FR:
		if (f->fn == 0) {
			copy_call(c->dest, dch, 10);
			copy_call(c->src, dch + 10, 10);
			if (dch2) {
				copy_call(c->down, dch2, 10);
				copy_call(c->up, dch2 + 10, 10);
			}
		}
		break;
	default:
		break;
	}
}

static void call_event(ysf_host_t *h, int ev)
{
	h->call.played = h->played;
	if (h->cbs.call)
		h->cbs.call(h->ctx, &h->call, ev);
}

static void end_call(ysf_host_t *h)
{
	if (!h->active)
		return;
	h->active = false;
	call_event(h, 2);
	h->played = false;
}

static void start_call(ysf_host_t *h, const ysf_fich *f, bool late)
{
	memset(&h->call, 0, sizeof h->call);
	h->active = true;
	h->played = wanted(h, f);
	h->call.late = late;
	h->imbe_fresh = h->amb_fresh = true;
}

static void set_fields(ysf_host_t *h, const ysf_fich *f)
{
	h->call.dt = f->dt;
	h->call.dgid = f->sc;
	h->call.dev = f->dev;
	h->call.cm = f->cm;
	h->call.mr = f->mr;
}

static void play_pcm(ysf_host_t *h, const int16_t *pcm)
{
	if (h->cbs.speech)
		h->cbs.speech(h->ctx, pcm, MBE_FRAME_LEN);
}

static void play_vw(ysf_host_t *h, const uint8_t field[18])
{
	uint8_t imbe[FEC_IMBE88_BYTES];
	int16_t pcm[MBE_FRAME_LEN];
	uint8_t errs = ysf_voice_vw_decode(field, imbe);

	if (h->imbe_fresh) {
		imbe_dec_init(&h->imbe_dec);
		h->imbe_fresh = false;
	}
	if (imbe_dec_frame(&h->imbe_dec, imbe, errs, pcm))
		h->call.bad_blocks++;
	h->call.voice_blocks++;
	play_pcm(h, pcm);
}

/* 49 AMBE+2 parameter bits (one per byte) -> speech through mbelib, with an
 * automatic gain like DSD's: mbelib's synthesis is quiet and level-dependent. */
static void play_ambe_bits(ysf_host_t *h, const uint8_t bits[AMBE_PARAM_BITS], int fec_errs)
{
	char ambe_d[AMBE_PARAM_BITS];
	float f[MBE_FRAME_LEN];
	int16_t pcm[MBE_FRAME_LEN];
	char err_str[64];
	int errs = fec_errs, errs2 = fec_errs;

	if (h->amb_fresh) {
		mbe_initMbeParms(&h->amb_cur, &h->amb_prev, &h->amb_prev_enh);
		h->amb_fresh = false;
	}
	for (int i = 0; i < AMBE_PARAM_BITS; i++)
		ambe_d[i] = (char)(bits[i] & 1);
	err_str[0] = 0;
	mbe_processAmbe2450Dataf(f, &errs, &errs2, err_str, ambe_d, &h->amb_cur, &h->amb_prev, &h->amb_prev_enh, 3);
	if (fec_errs > 3)
		h->call.bad_blocks++;

	float peak = 0.0f;
	for (int i = 0; i < MBE_FRAME_LEN; i++) {
		float a = f[i] < 0 ? -f[i] : f[i];
		if (a > peak)
			peak = a;
	}
	/* aim the peaks at about -6 dBFS; up fast enough to follow speech, down at once */
	float want = peak > 1.0f ? 16000.0f / peak : 50.0f;
	if (want > 50.0f)
		want = 50.0f;
	if (want < h->amb_gain)
		h->amb_gain = want;
	else
		h->amb_gain += (want - h->amb_gain) * 0.05f;
	for (int i = 0; i < MBE_FRAME_LEN; i++) {
		float v = f[i] * h->amb_gain;
		pcm[i] = (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : v);
	}
	h->call.voice_blocks++;
	play_pcm(h, pcm);
}

static void play_vd1(ysf_host_t *h, const uint8_t vch[9])
{
	uint8_t bits[AMBE_PARAM_BITS];
	ambe_fec_result_t r;
	ambeFecDecode(vch, bits, &r);
	play_ambe_bits(h, bits, r.c0_failed ? 7 : r.errors);
}

static void play_dn(ysf_host_t *h, const uint8_t field[13])
{
	uint8_t frame9[AMBE_FRAME_BYTES], bits[AMBE_PARAM_BITS];
	unsigned bad = 0;
	/* de-interleave, de-whiten, majority vote on the triplets, then the 49
	 * bits through the DMR FEC frame and back: ambeFecDecode is the one place
	 * that knows the parameter order mbelib expects */
	ysf_voice_dn_to_frame(field, frame9, &bad);
	ambeFecDecode(frame9, bits, NULL);
	play_ambe_bits(h, bits, bad > 4 ? 7 : (int)bad / 2);
}

static void on_frame(ysf_host_t *h, const uint8_t frame[YSF_FRAME_BYTES])
{
	ysf_fich f;
	uint8_t dch[20] = {0}, dch2[20] = {0};
	unsigned dch_len = 0;
	bool dch2_valid = false;

	if (!ysf_frame_decode_fich(frame, &f)) {
		h->fich_fail++;
		h->missed++;
		return;
	}
	h->missed = 0;
	h->frames++;
	bool boundary = f.fi == YSF_FI_HEADER || f.fi == YSF_FI_TERMINATOR;
	if (ysf_frame_decode_dch(frame, &f, dch, dch2, &dch_len)) {
		dch2_valid = boundary;
	} else if (!boundary || !ysf_frame_decode_dch(frame, &f, dch, NULL, &dch_len)) {
		dch_len = 0;
	}

	if (f.fi == YSF_FI_TEST)
		return;
	/* a different DG-ID or voice format is another transmission */
	if (h->active && (f.sc != h->call.dgid || f.dt != h->call.dt))
		end_call(h);

	switch (f.fi) {
	case YSF_FI_HEADER:
		end_call(h);
		start_call(h, &f, false);
		set_fields(h, &f);
		h->call.frames = 1;
		merge_dch(h, &f, dch, dch_len, dch2, dch2_valid);
		call_event(h, 0);
		return;
	case YSF_FI_TERMINATOR:
		if (h->active) {
			set_fields(h, &f);
			h->call.frames++;
			merge_dch(h, &f, dch, dch_len, dch2, dch2_valid);
			end_call(h);
		}
		return;
	case YSF_FI_COMMUNICATION:
		break;
	default:
		return;
	}

	bool start = !h->active;
	if (start)
		start_call(h, &f, true);
	set_fields(h, &f);
	h->call.frames++;
	char before[4][YSF_HOST_CALL_LEN];
	memcpy(before[0], h->call.dest, YSF_HOST_CALL_LEN);
	memcpy(before[1], h->call.src, YSF_HOST_CALL_LEN);
	memcpy(before[2], h->call.down, YSF_HOST_CALL_LEN);
	memcpy(before[3], h->call.up, YSF_HOST_CALL_LEN);
	merge_dch(h, &f, dch, dch_len, f.dt == YSF_DT_DATA_FR ? dch2 : NULL, false);
	if (start)
		call_event(h, 0);
	else if (memcmp(before[0], h->call.dest, YSF_HOST_CALL_LEN) || memcmp(before[1], h->call.src, YSF_HOST_CALL_LEN) ||
		 memcmp(before[2], h->call.down, YSF_HOST_CALL_LEN) || memcmp(before[3], h->call.up, YSF_HOST_CALL_LEN))
		call_event(h, 1);

	if (!h->played)
		return;
	unsigned first = ysf_vw_subheader(&f) ? YSF_VW_SUBHEADER_FIRST_VOICE : 0;
	for (unsigned b = first; b < YSF_BLOCKS; b++) {
		uint8_t v[18];
		unsigned len = ysf_voice_get(frame, f.dt, b, v);
		if (f.dt == YSF_DT_VOICE_FR && len == 18)
			play_vw(h, v);
		else if (f.dt == YSF_DT_VD_MODE2 && len == 13)
			play_dn(h, v);
		else if (f.dt == YSF_DT_VD_MODE1 && len == 9)
			play_vd1(h, v);
	}
}

static void hunt(ysf_host_t *h)
{
	h->locked = false;
	h->missed = 0;
	h->dem.onset_reacquire = true;
}

static void lost(ysf_host_t *h)
{
	end_call(h);
	hunt(h);
}

/* Drop dibits before `keep` (everything before it has been looked at) */
static void consume(ysf_host_t *h, size_t keep)
{
	if (keep == 0)
		return;
	if (keep > h->ndib)
		keep = h->ndib;
	memmove(h->dib, h->dib + keep, h->ndib - keep);
	memmove(h->dsamp, h->dsamp + keep, (h->ndib - keep) * sizeof h->dsamp[0]);
	h->ndib -= keep;
	h->scan = h->scan > keep ? h->scan - keep : 0;
	h->next = h->next > keep ? h->next - keep : 0;
}

static void decode_at(ysf_host_t *h, size_t pos)
{
	uint8_t frame[YSF_FRAME_BYTES];
	ysf_dibits_to_bytes(h->dib + pos, YSF_FRAME_DIBITS, frame);
	on_frame(h, frame);
}

/* The first frame of a transmission is where the demodulator acquires:
 * YSF has no preamble, so the header's own sync is what it locks on and the
 * header usually comes out garbled. Once a later frame has locked, the
 * transmission's start is known (one frame before it): demodulate those
 * samples again with a demodulator that starts right there, and hand the
 * header (or whatever frame it was) over first. */
static void look_back(ysf_host_t *h, size_t pos)
{
	const uint32_t frame_samples = YSF_FRAME_DIBITS * 5u / 3u;   /* 800 */
	uint32_t s_pos = h->dsamp[pos];
	static const int lead[] = { 24, 8, 40, 0, 56 };
	for (unsigned t = 0; t < sizeof lead / sizeof lead[0]; t++) {
		uint32_t back = frame_samples + (uint32_t)lead[t] + 16;
		if (s_pos < back || h->hcount - (s_pos - back) > HIST - 64)
			return;
		uint32_t s0 = s_pos - back, s1 = s_pos + 48;
		if (s1 > h->hcount)
			s1 = h->hcount;
		ysf_demod d;
		uint8_t dib[640];
		size_t nd = 0;
		ysf_demod_init(&d);
		ysf_demod_copy_eq(&d, &h->dem);
		d.onset_reacquire = true;
		for (uint32_t s = s0; s < s1 && nd < sizeof dib - 8;) {
			int16_t chunk[64];
			uint32_t n = s1 - s > 64 ? 64 : s1 - s;
			for (uint32_t i = 0; i < n; i++)
				chunk[i] = h->hist[(s + i) % HIST];
			nd += ysf_demod_samples(&d, chunk, n, dib + nd, sizeof dib - nd);
			s += n;
		}
		if (nd < YSF_FRAME_DIBITS + 20)
			continue;
		size_t at = ysf_find_sync(dib, nd - YSF_FRAME_DIBITS + 20, YSF_SYNC_MAX_ERRORS);
		if (at == (size_t)-1 || at + YSF_FRAME_DIBITS > nd)
			continue;
		uint8_t frame[YSF_FRAME_BYTES];
		ysf_fich f;
		ysf_dibits_to_bytes(dib + at, YSF_FRAME_DIBITS, frame);
		if (!ysf_frame_decode_fich(frame, &f))
			continue;
		on_frame(h, frame);
		return;
	}
}

static void process_dibits(ysf_host_t *h)
{
	for (;;) {
		if (!h->locked) {
			if (h->ndib < h->scan + YSF_FRAME_DIBITS)
				break;
			/* look for a sync whose whole frame is in hand */
			size_t span = h->ndib - YSF_FRAME_DIBITS - h->scan + 20;
			size_t at = ysf_find_sync(h->dib + h->scan, span, YSF_SYNC_MAX_ERRORS);
			if (at == (size_t)-1 || h->scan + at + YSF_FRAME_DIBITS > h->ndib) {
				h->scan = h->ndib - YSF_FRAME_DIBITS + 1;
				consume(h, h->scan > 64 ? h->scan - 64 : 0);
				break;
			}
			size_t pos = h->scan + at;
			ysf_fich f;
			uint8_t frame[YSF_FRAME_BYTES];
			ysf_dibits_to_bytes(h->dib + pos, YSF_FRAME_DIBITS, frame);
			if (!ysf_frame_decode_fich(frame, &f)) {
				h->scan = pos + 1;      /* a false sync: keep looking */
				continue;
			}
			h->locked = true;
			h->dem.onset_reacquire = false;
			h->missed = 0;
			if (f.fi != YSF_FI_HEADER && !h->active)
				look_back(h, pos);
			decode_at(h, pos);
			h->next = pos + YSF_FRAME_DIBITS;
			consume(h, pos);
			continue;
		}
		/* locked: the next sync is expected one frame on, give or take a dibit or four */
		if (h->ndib < h->next + YSF_FRAME_DIBITS + 4)
			break;
		size_t lo = h->next >= 4 ? h->next - 4 : 0;
		size_t at = ysf_find_sync(h->dib + lo, h->next + 24 - lo, YSF_SYNC_MAX_ERRORS);
		size_t pos = at == (size_t)-1 ? h->next : lo + at;
		uint32_t failed = h->fich_fail;
		decode_at(h, pos);
		bool was_terminator = !h->active && h->fich_fail == failed;
		h->next = pos + YSF_FRAME_DIBITS;
		consume(h, pos);
		if (h->missed >= LOST_FRAMES) {
			lost(h);
			continue;
		}
		if (was_terminator && h->fich_fail == failed) {
			/* the call ended cleanly: hunt for the next one */
			hunt(h);
			h->scan = h->next;
		}
	}
}

void ysf_host_rx(ysf_host_t *h, const int16_t *in, size_t n)
{
	while (n) {
		size_t take = n > 256 ? 256 : n;
		if (h->ndib + take > DIB_CAP)
			consume(h, h->ndib + take - DIB_CAP);
		for (size_t i = 0; i < take; i++)
			h->hist[(h->hcount + i) % HIST] = in[i];
		size_t got = ysf_demod_samples(&h->dem, in, take, h->dib + h->ndib, DIB_CAP - h->ndib);
		/* the symbol instants within the chunk, spread evenly: close enough
		 * for the look back, which searches around them */
		for (size_t i = 0; i < got; i++)
			h->dsamp[h->ndib + i] = h->hcount + (uint32_t)((i + 1) * take / got);
		h->hcount += (uint32_t)take;
		h->ndib += got;
		in += take;
		n -= take;
		process_dibits(h);
	}
	/* quality: the mean distance of the symbols from their levels, as 0..100 */
	if (h->dem.outer > 0) {
		int q = 100 - (int)((int64_t)h->dem.fit * 100 / h->dem.outer);
		h->quality = q < 0 ? 0 : q > 100 ? 100 : q;
	}
}

void ysf_host_rx_reset(ysf_host_t *h)
{
	end_call(h);
	h->ndib = h->scan = h->next = 0;
	ysf_demod_reacquire(&h->dem);
	hunt(h);
}

void ysf_host_set_rx_dgid(ysf_host_t *h, uint8_t rx_dgid)
{
	h->rx_dgid = rx_dgid > 127 ? 0 : rx_dgid;
}

void ysf_host_rx_stats(const ysf_host_t *h, uint32_t *frames, uint32_t *fich_fail)
{
	if (frames)
		*frames = h->frames;
	if (fich_fail)
		*fich_fail = h->fich_fail;
}

int ysf_host_rx_quality(const ysf_host_t *h) { return h->locked ? h->quality : 0; }
bool ysf_host_rx_synced(const ysf_host_t *h) { return h->locked; }
int ysf_host_rx_polarity(const ysf_host_t *h) { return h->dem.eq.trained ? ysf_demod_polarity(&h->dem) : 0; }
void ysf_host_set_rx_polarity(ysf_host_t *h, int pol) { ysf_demod_set_polarity(&h->dem, pol); }

/* ------------------------------------------------------------------ */
/* transmit                                                           */
/* ------------------------------------------------------------------ */

static void pad_call(char dst[YSF_CALLSIGN_LEN], const char *src, char fill)
{
	size_t n = src ? strlen(src) : 0;
	for (unsigned i = 0; i < YSF_CALLSIGN_LEN; i++) {
		char c = i < n ? src[i] : fill;
		dst[i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
	}
}

static void tx_voice_cb(void *ctx, unsigned frame_no, unsigned block, uint8_t *vch, unsigned vch_len)
{
	ysf_host_t *h = ctx;
	(void)frame_no;
	if (vch_len != 18) {
		if (vch_len)
			memset(vch, 0, vch_len);
		return;
	}
	unsigned i = h->txcfg.vw_subheader ? block - YSF_VW_SUBHEADER_FIRST_VOICE : block;
	ysf_voice_vw_encode(h->stage[i < YSF_BLOCKS ? i : 0], vch);
}

/* the five (or, after the sub-header, two) voice blocks of the next frame:
 * from the encoder's queue, silence where it has nothing yet */
static void stage_voice(ysf_host_t *h)
{
	unsigned blocks = h->txcfg.vw_subheader ? YSF_BLOCKS - YSF_VW_SUBHEADER_FIRST_VOICE : YSF_BLOCKS;
	for (unsigned b = 0; b < blocks; b++) {
		if (h->q_n) {
			memcpy(h->stage[b], h->q[h->q_head], FEC_IMBE88_BYTES);
			h->q_head = (h->q_head + 1) % TXQ;
			h->q_n--;
		} else {
			memcpy(h->stage[b], imbe_silence, FEC_IMBE88_BYTES);
			h->filler++;
		}
	}
}

static bool build_next(ysf_host_t *h)
{
	unsigned total = ysf_tx_total_frames(&h->txcfg);
	unsigned terminator = total - 1, last_cc = total - 2;
	unsigned seq;

	if (h->tx_ended)
		return false;
	if (h->frame_no == 0)
		seq = 0;
	else if (h->tx_stop && (h->q_n == 0 || h->stop_frames >= STOP_MAX_FRAMES))
		seq = terminator;
	else
		seq = h->frame_no;
	if (seq >= 1 && seq <= last_cc)
		stage_voice(h);
	if (!ysf_tx_frame_build(&h->txcfg, seq, h->frame))
		return false;
	ysf_bytes_to_dibits(h->frame, YSF_FRAME_BYTES, h->tx_dib);
	h->tx_dib_n = YSF_FRAME_DIBITS;
	h->tx_dib_pos = 0;
	if (seq == 0) {
		h->frame_no = 1;
	} else if (seq == terminator) {
		h->tx_ended = true;
	} else {
		h->txcfg.vw_subheader = false;
		h->frame_no = h->frame_no >= last_cc ? 1 : h->frame_no + 1;
		if (h->tx_stop)
			h->stop_frames++;
	}
	return true;
}

void ysf_host_tx_begin(ysf_host_t *h, const ysf_host_txcfg_t *cfg)
{
	memset(&h->txcfg, 0, sizeof h->txcfg);
	h->txcfg.dt = YSF_DT_VOICE_FR;
	h->txcfg.dev = cfg->narrow ? 1 : 0;
	h->txcfg.cm = YSF_CM_GROUP;
	h->txcfg.mr = YSF_MR_DIRECT;
	h->txcfg.cs = YSF_CS_CSD;
	h->txcfg.dgid = cfg->dgid > 126 ? 0 : cfg->dgid;
	pad_call(h->txcfg.src, cfg->src, ' ');
	if (cfg->dest[0])
		pad_call(h->txcfg.dest, cfg->dest, ' ');
	else
		pad_call(h->txcfg.dest, "", '*');      /* Group/CQ: ten asterisks */
	pad_call(h->txcfg.down, "", ' ');
	pad_call(h->txcfg.up, "", ' ');
	pad_call(h->txcfg.rem1, "", ' ');
	pad_call(h->txcfg.rem2, "", ' ');
	pad_call(h->txcfg.rem3, "", ' ');
	pad_call(h->txcfg.rem4, "", ' ');
	h->txcfg.cycles = 1;
	h->txcfg.vw_subheader = true;
	h->txcfg.voice = tx_voice_cb;
	h->txcfg.ctx = h;

	int32_t gain = cfg->gain_q8 > 0 ? cfg->gain_q8 : 1536;
	if (cfg->narrow)
		gain /= 2;
	ysf_mod_init(&h->mod, cfg->invert ? -gain : gain);
	h->tx_on = true;
	h->tx_stop = h->tx_ended = h->tx_done = h->flushed = false;
	h->frame_no = 0;
	h->stop_frames = 0;
	h->tx_dib_n = h->tx_dib_pos = 0;
	h->pend_n = h->pend_pos = 0;
	h->filler = 0;
	/* speech from before the key is not sent, the encoder starts fresh */
	h->q_head = h->q_n = 0;
	h->spk_n = 0;
	imbe_enc_init(&h->imbe_enc);
}

void ysf_host_tx_speech(ysf_host_t *h, const int16_t *pcm, size_t n)
{
	if (!h->tx_on || h->tx_stop)
		return;
	while (n) {
		size_t take = MBE_FRAME_LEN - h->spk_n;
		if (take > n)
			take = n;
		memcpy(h->spk + h->spk_n, pcm, take * sizeof(int16_t));
		h->spk_n += (unsigned)take;
		pcm += take;
		n -= take;
		if (h->spk_n < MBE_FRAME_LEN)
			break;
		h->spk_n = 0;
		if (h->q_n >= TXQ_KEEP) {          /* the modem fell behind: drop the oldest */
			h->q_head = (h->q_head + 1) % TXQ;
			h->q_n--;
		}
		imbe_enc_frame(&h->imbe_enc, h->spk, h->q[(h->q_head + h->q_n) % TXQ]);
		h->q_n++;
	}
}

void ysf_host_tx_end(ysf_host_t *h)
{
	if (h->tx_on)
		h->tx_stop = true;
}

size_t ysf_host_tx_pull(ysf_host_t *h, int16_t *out, size_t cap)
{
	size_t n = 0;
	if (!h->tx_on)
		return 0;
	while (n < cap) {
		if (h->pend_pos < h->pend_n) {
			out[n++] = h->pend[h->pend_pos++];
			continue;
		}
		h->pend_n = h->pend_pos = 0;
		if (h->tx_dib_pos < h->tx_dib_n) {
			h->pend_n = (unsigned)ysf_mod_dibit(&h->mod, h->tx_dib[h->tx_dib_pos++], h->pend);
			continue;
		}
		if (build_next(h))
			continue;
		if (!h->flushed) {
			h->pend_n = (unsigned)ysf_mod_flush(&h->mod, h->pend);
			h->flushed = true;
			continue;
		}
		h->tx_on = false;
		h->tx_done = true;
		break;
	}
	return n;
}

bool ysf_host_tx_active(const ysf_host_t *h) { return h->tx_on; }
uint32_t ysf_host_tx_filler(const ysf_host_t *h) { return h->filler; }

size_t ysf_host_tx_remaining(const ysf_host_t *h)
{
	if (!h->tx_on)
		return 0;
	/* 5/3 samples per dibit; frames still to build: the queue's voice (5 blocks a frame) + the terminator */
	size_t dib = h->tx_dib_n - h->tx_dib_pos;
	if (!h->tx_ended) {
		size_t frames = (h->q_n + YSF_BLOCKS - 1) / YSF_BLOCKS;
		if (frames > STOP_MAX_FRAMES)
			frames = STOP_MAX_FRAMES;
		dib += (frames + 1) * YSF_FRAME_DIBITS;
	}
	return dib * 5 / 3 + 16 + (h->pend_n - h->pend_pos);
}

/* ------------------------------------------------------------------ */

ysf_host_t *ysf_host_create(const ysf_host_cbs_t *cbs, void *ctx)
{
	ysf_host_t *h = calloc(1, sizeof *h);
	if (!h)
		return NULL;
	if (cbs)
		h->cbs = *cbs;
	h->ctx = ctx;
	ysf_demod_init(&h->dem);
	hunt(h);

	h->imbe_dec.s = &h->imbe_s;
	h->imbe_dec.p = &h->imbe_p;
	h->imbe_dec.mbe.s = &h->mbe_s;
	h->imbe_dec.mbe.prev = &h->mbe_prev;
	h->imbe_dec.mbe.cur = &h->mbe_cur;
	h->imbe_dec.mbe.buf = h->mbe_buf;
	imbe_dec_init(&h->imbe_dec);
	h->imbe_fresh = h->amb_fresh = true;
	h->amb_gain = 10.0f;

	h->imbe_enc.s = &h->enc_s;
	h->imbe_enc.est = &h->enc_est;
	h->imbe_enc.p = &h->enc_p;
	h->imbe_enc.buf = h->enc_buf;
	imbe_enc_init(&h->imbe_enc);
	return h;
}

void ysf_host_destroy(ysf_host_t *h)
{
	free(h);
}
