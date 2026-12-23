/* SPDX-License-Identifier: GPL-3.0-or-later */
/* FlexWeb's P25 Phase 1 station (TIA-102.BAAA, C4FM, conventional voice), in
 * plain C at 8 kHz:
 *
 *   FM discriminator audio (8 kHz, flat: the rig's digital FM mode)
 *     -> matched filter -> frame sync -> equalizer -> data units (p25/)
 *     -> call tracking (NAC, talk group, radio IDs) -> IMBE (mbe/) -> speech
 *
 *   speech -> IMBE -> header, LDU1 / LDU2 in turn, terminator -> modulation
 *
 * A unit is demodulated once all of it is in, so its voice comes out in 180 ms
 * pieces. Sending, each voice frame goes into the unit on the air as its turn
 * comes. Not thread-safe; no allocation after
 * p25_host_create. */
#ifndef P25_HOST_H
#define P25_HOST_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define P25_HOST_RATE 8000

typedef struct {
	uint16_t nac;          /* the network access code heard */
	uint16_t tgid;         /* talk group (group calls) */
	uint32_t src, dst;     /* radio IDs; dst: unit to unit calls. 0 = not known */
	bool unit_call;        /* to one radio, not a talk group */
	bool emergency;
	bool encrypted;        /* its voice is not played */
	bool late;             /* no header heard: joined mid-call */
	bool played;           /* passes the NAC squelch */
	uint32_t units;
	uint32_t voice_frames;
	uint32_t bad_frames;   /* voice frames repeated or muted for errors */
} p25_host_call_t;

typedef struct {
	/* 160 samples of 8 kHz speech per 20 ms voice frame, nine together */
	void (*speech)(void *ctx, const int16_t *pcm, size_t n);
	/* event: 0 start, 1 update (a field came in), 2 end */
	void (*call)(void *ctx, const p25_host_call_t *c, int event);
} p25_host_cbs_t;

typedef struct p25_host p25_host_t;

p25_host_t *p25_host_create(const p25_host_cbs_t *cbs, void *ctx);
void p25_host_destroy(p25_host_t *h);
/* 0 = every NAC is played; else only this one */
void p25_host_set_rx_nac(p25_host_t *h, uint16_t nac);
/* Discriminator samples in (8 kHz). Callbacks run from inside this call. */
void p25_host_rx(p25_host_t *h, const int16_t *in, size_t n);
/* A retune: drop the call and what was held (what was learned of the radio's audio stays) */
void p25_host_rx_reset(p25_host_t *h);
bool p25_host_rx_synced(const p25_host_t *h);
/* 0..100: how well the symbols fit the four levels, while synced */
int p25_host_rx_quality(const p25_host_t *h);
/* The radio's receive audio as the frame syncs found it: +1 upright, -1 inverted, 0 not known */
int p25_host_rx_polarity(const p25_host_t *h);
/* Units decoded, and units placed by the call's order because their own head was lost */
void p25_host_rx_stats(const p25_host_t *h, uint32_t *units, uint32_t *coasted);

typedef struct {
	uint16_t nac;
	uint16_t tgid;                 /* talk group called */
	uint32_t src;                  /* this station's radio ID, 24 bits */
	int32_t gain_q8;               /* output LSB per Hz of deviation x 256; <= 0: 1536, as ysf_host */
	bool invert;                   /* the radio turns its transmit audio upside down */
} p25_host_txcfg_t;

/* The header goes first; speech from before this is not sent */
void p25_host_tx_begin(p25_host_t *h, const p25_host_txcfg_t *cfg);
void p25_host_tx_speech(p25_host_t *h, const int16_t *pcm, size_t n);
/* No more speech: what is queued goes out, the LDU on the air is filled with silence, then the terminator */
void p25_host_tx_end(p25_host_t *h);
/* Up to cap samples of modulation (8 kHz); fewer: the terminator is out */
size_t p25_host_tx_pull(p25_host_t *h, int16_t *out, size_t cap);
/* Silence frames sent because no speech was ready */
uint32_t p25_host_tx_filler(const p25_host_t *h);

#ifdef __cplusplus
}
#endif
#endif
