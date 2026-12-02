/* SPDX-License-Identifier: GPL-3.0-or-later */
/* FlexWeb's YSF (System Fusion compatible C4FM) voice link: the whole digital
 * side of one half-duplex station, in plain C, at 8 kHz.
 *
 *   RX  FM discriminator audio (8 kHz, flat: the rig's digital FM mode)
 *       -> C4FM demodulator (ysf/ysf_modem.c) -> frame sync -> FICH / DCH
 *       -> call tracking (callsigns, DG-ID) -> voice:
 *            VW (DT 3)      full-rate IMBE, decoded in open code (mbe/)
 *            V/D-1, DN      half-rate AMBE+2, decoded by mbelib
 *       -> 8 kHz speech
 *   TX  8 kHz speech -> IMBE encoder (mbe/) -> VW frames (ysf/ysf_tx.c)
 *       -> C4FM modulator -> 8 kHz FM modulation audio
 *
 * Transmit is VW (Voice Wide, full rate) only: half-rate AMBE+2 encoding has
 * no open implementation. Every Fusion radio receives VW.
 *
 * Not thread-safe: one owner (FlexWeb's YsfProcessor thread) calls
 * everything. No allocation after ysf_host_create. */
#ifndef YSF_HOST_H
#define YSF_HOST_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define YSF_HOST_RATE 8000
#define YSF_HOST_CALL_LEN 11 /* 10 characters + NUL */

typedef struct {
	uint8_t dt;      /* 0 V/D-1, 1 Data FR, 2 DN, 3 VW */
	uint8_t dgid;    /* FICH SC */
	uint8_t dev;     /* 0 wide, 1 narrow */
	uint8_t cm;      /* 0 group/CQ, 1 radio ID, 3 individual */
	uint8_t mr;      /* 0 direct, 1/2 downlink (through a repeater) */
	bool late;       /* no header heard: joined mid-call */
	bool played;     /* passes the DG-ID squelch (its voice is played) */
	char dest[YSF_HOST_CALL_LEN];
	char src[YSF_HOST_CALL_LEN];
	char down[YSF_HOST_CALL_LEN];
	char up[YSF_HOST_CALL_LEN];
	uint32_t frames;
	uint32_t voice_blocks;
	uint32_t bad_blocks;   /* voice blocks repeated or muted for errors */
} ysf_host_call_t;

typedef struct {
	/* 160 samples of 8 kHz speech per 20 ms voice block */
	void (*speech)(void *ctx, const int16_t *pcm, size_t n);
	/* event: 0 start, 1 update (a field came in), 2 end */
	void (*call)(void *ctx, const ysf_host_call_t *c, int event);
} ysf_host_cbs_t;

typedef struct ysf_host ysf_host_t;

ysf_host_t *ysf_host_create(const ysf_host_cbs_t *cbs, void *ctx);
void ysf_host_destroy(ysf_host_t *h);

/* --- receive --- */
/* rx_dgid: 0 = every call; else only calls with this DG-ID (and 0 / 127) are played */
void ysf_host_set_rx_dgid(ysf_host_t *h, uint8_t rx_dgid);
/* Discriminator samples in (8 kHz). Callbacks run from inside this call. */
void ysf_host_rx(ysf_host_t *h, const int16_t *in, size_t n);
/* A retune or the end of a transmission of our own: drop what was held */
void ysf_host_rx_reset(ysf_host_t *h);
/* Frame statistics since create: frames decoded, frames whose FICH failed */
void ysf_host_rx_stats(const ysf_host_t *h, uint32_t *frames, uint32_t *fich_fail);
/* 0..100: how well the symbols fit the four levels (signal quality while synced) */
int ysf_host_rx_quality(const ysf_host_t *h);
bool ysf_host_rx_synced(const ysf_host_t *h);
/* The radio's receive audio, as the frame syncs found it: +1 upright, -1
 * inverted (some radios' FM discriminators, or a transverter whose LO is
 * above the band), 0 not known yet (no sync trained on). */
int ysf_host_rx_polarity(const ysf_host_t *h);
/* Start receiving with a polarity found before (+1 / -1); the syncs still correct it */
void ysf_host_set_rx_polarity(ysf_host_t *h, int pol);

/* --- transmit (VW) --- */
typedef struct {
	char src[YSF_HOST_CALL_LEN];   /* our callsign */
	char dest[YSF_HOST_CALL_LEN];  /* empty: Group/CQ ("**********") */
	uint8_t dgid;                  /* 0..126 */
	bool narrow;                   /* Narrow deviation (half) */
	int32_t gain_q8;               /* output LSB per Hz of deviation x 256, wide */
	bool invert;                   /* the radio's modulation is inverted: send the audio upside down */
} ysf_host_txcfg_t;

/* Start a transmission: the header goes first. Speech queued before this is dropped. */
void ysf_host_tx_begin(ysf_host_t *h, const ysf_host_txcfg_t *cfg);
/* 8 kHz speech in, any length: encoded 160 samples at a time into a short queue
 * (it keeps the newest 300 ms when the modem falls behind). */
void ysf_host_tx_speech(ysf_host_t *h, const int16_t *pcm, size_t n);
/* The operator let go: the voice queued is still sent, then the terminator. */
void ysf_host_tx_end(ysf_host_t *h);
/* Modulation samples out, paced by the caller in real time: always fills
 * `cap` while a transmission is on (a voice block not encoded yet goes as
 * silence). Returns fewer, then 0, once the terminator is out. */
size_t ysf_host_tx_pull(ysf_host_t *h, int16_t *out, size_t cap);
bool ysf_host_tx_active(const ysf_host_t *h);
/* Samples still to come out after ysf_host_tx_end (an estimate: the frames
 * still to build plus the modulator tail). */
size_t ysf_host_tx_remaining(const ysf_host_t *h);
/* Silence blocks sent because the encoder had nothing ready, this transmission */
uint32_t ysf_host_tx_filler(const ysf_host_t *h);

#ifdef __cplusplus
}
#endif
#endif
