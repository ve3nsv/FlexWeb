/* P25 receiver check: builds the data units of voice calls (p25_unit.c), turns
   them into C4FM (TIA-102's transmit filter), runs them through a simulated FM
   channel at 8 kHz and back through p25_host. No radio, no recording.
   p25_loop key=value ...
     noise=RMS  offset=DC  gain=G (negative: inverted)  smear=1 (the receive path of
     ysf_loop.c's smear)  calls=N  ldus=N  nac=HEX  rxnac=HEX  alg=HEX  unit=1
     cut=SAMPLES (joined that late)  fade=SAMPLE:LEN (loud noise over the signal)
     ppm=N (the far clock's error)  only=1 (noise and tones, no signal)
     again=G (every second call at that level)
     tx=1 (sent by p25_host itself)  late=N (every N-th 20 ms of its speech comes late)
     txinvert=1  out=FILE (the received audio, raw int16 at 8 kHz)  in=FILE (decode such audio) */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p25_host.h"
#include "p25/p25.h"
#include "air/air_syms.h"
#include "mbe/mbe.h"
#include "mbe/imbe.h"
#include "mbe/mbe_est.h"

#define PI 3.14159265358979323846
#define SPS (8000.0 / 4800.0)
#define SPAN 8
static int events[3];
static size_t spk, first_speech;
static double e_out;
static size_t fed;
static p25_host_call_t last;

static void speech(void *c, const int16_t *p, size_t n)
{
	(void)c;
	if (!spk) first_speech = fed;
	for (size_t i = 0; i < n; i++) e_out += (double)p[i] * p[i];
	spk += n;
}
static void call(void *c, const p25_host_call_t *k, int ev)
{
	(void)c;
	events[ev]++;
	last = *k;
	if (ev == 2)
		printf("end: nac=%03X tg=%u src=%u dst=%u unit=%d enc=%d late=%d played=%d units=%u voice=%u bad=%u\n", k->nac, k->tgid,
		       k->src, k->dst, k->unit_call, k->encrypted, k->late, k->played, k->units, k->voice_frames, k->bad_frames);
}

static double arg(int c, char **v, const char *k, double d)
{
	size_t n = strlen(k);
	for (int i = 1; i < c; i++)
		if (!strncmp(v[i], k, n) && v[i][n] == '=') return atof(v[i] + n + 1);
	return d;
}
static unsigned hexarg(int c, char **v, const char *k, unsigned d)
{
	size_t n = strlen(k);
	for (int i = 1; i < c; i++)
		if (!strncmp(v[i], k, n) && v[i][n] == '=') return (unsigned)strtoul(v[i] + n + 1, NULL, 16);
	return d;
}

/* The transmit pulse at t symbols: raised cosine (0.2) over the receiver's sin(x)/x */
static double pulse(double t)
{
	double s = 0, df = 0.6 / 400;
	for (int i = 0; i < 400; i++) {
		double f = (i + 0.5) * df;
		double h = f < 0.4 ? 1 : 0.5 + 0.5 * cos(PI * (f - 0.4) / 0.2);
		s += 2 * df * h * (PI * f / sin(PI * f)) * cos(2 * PI * f * t);
	}
	return s;
}
#define PRES 256
static double tab[2 * SPAN * PRES + 1];

static float *syms;
static size_t nsym, capsym;
static void put_sym(float l)
{
	if (nsym == capsym) syms = realloc(syms, (capsym = capsym ? 2 * capsym : 8192) * sizeof *syms);
	syms[nsym++] = l;
}
static void put_unit(const uint8_t *u, unsigned n)
{
	static const float lv[4] = { 1, 3, -1, -3 };
	for (unsigned i = 0; i < n; i++) put_sym(lv[air_sym_get(u, (uint16_t)i)]);
}

static double gauss(void)
{
	double a = (rand() + 1.0) / (RAND_MAX + 2.0), b = (rand() + 1.0) / (RAND_MAX + 2.0);
	return sqrt(-2 * log(a)) * cos(2 * PI * b);
}

int main(int argc, char **argv)
{
	double noise = arg(argc, argv, "noise", 0), off = arg(argc, argv, "offset", 0), gain = arg(argc, argv, "gain", 1);
	double again = arg(argc, argv, "again", 1), ppm = arg(argc, argv, "ppm", 0);
	int calls = (int)arg(argc, argv, "calls", 1), ldus = (int)arg(argc, argv, "ldus", 10);
	unsigned nac = hexarg(argc, argv, "nac", 0x293), alg = hexarg(argc, argv, "alg", 0x80);
	size_t cut = (size_t)arg(argc, argv, "cut", 0), fade = (size_t)arg(argc, argv, "fade", 0), flen = 0;
	for (int i = 1; i < argc; i++)
		if (!strncmp(argv[i], "fade=", 5) && strchr(argv[i], ':')) flen = (size_t)atoi(strchr(argv[i], ':') + 1);

	p25_host_cbs_t cb = { speech, call };
	p25_host_t *h = p25_host_create(&cb, NULL);
	p25_host_set_rx_nac(h, (uint16_t)hexarg(argc, argv, "rxnac", 0));

	static imbe_state_t es; static mbe_est_state_t ee; static mbe_params_t ep; static int32_t eb[MBE_BUF_WORDS];
	imbe_enc_mem_t enc = { .s = &es, .est = &ee, .p = &ep, .buf = eb };
	imbe_enc_init(&enc);

	for (int i = 0; i <= 2 * SPAN * PRES; i++) tab[i] = pulse((double)i / PRES - SPAN);
	double e_in = 0;
	size_t n_in = 0, start_sym[64] = { 0 };
	static uint8_t u[P25_UNIT_BYTES_MAX];
	for (int c = 0; c < calls; c++) {
		for (int i = 0; i < 1200; i++) put_sym(0);      /* 250 ms */
		start_sym[c] = nsym;
		uint8_t hdr[P25_HDR_BYTES] = { 0 }, lcw[P25_LC_BYTES], esw[P25_ES_BYTES] = { 0 };
		p25_lc_t lc = { .lcf = arg(argc, argv, "unit", 0) ? P25_LCF_UNIT : P25_LCF_GROUP, .tgid = 4711, .dst = 302123, .src = 3021234 };
		p25_lc_build(&lc, lcw);
		hdr[10] = esw[9] = (uint8_t)alg;
		hdr[13] = 4711 >> 8;
		hdr[14] = 4711 & 255;
		p25_unit_begin(u, P25_HDU_SYMS, (uint16_t)nac, P25_DUID_HDU, P25_SS_UNKNOWN);
		p25_hdu_put(u, hdr);
		put_unit(u, P25_HDU_SYMS);
		for (int l = 0; l < ldus; l++) {
			p25_unit_begin(u, P25_LDU_SYMS, (uint16_t)nac, l & 1 ? P25_DUID_LDU2 : P25_DUID_LDU1, P25_SS_UNKNOWN);
			if (l & 1) p25_ldu_es_put(u, esw); else p25_ldu_lc_put(u, lcw);
			for (uint8_t f = 0; f < P25_VOICE_FRAMES; f++) {
				int16_t pcm[MBE_FRAME_LEN];
				uint8_t bits[P25_IMBE_BYTES];
				for (int i = 0; i < MBE_FRAME_LEN; i++, n_in++) {       /* a vowel */
					double t = n_in / 8000.0, v = 0;
					for (int k = 1; k < 20; k++) v += sin(2 * PI * 120 * k * t) / (1 + fabs(k - 5.0));
					pcm[i] = (int16_t)(2500 * v);
					e_in += (double)pcm[i] * pcm[i];
				}
				imbe_enc_frame(&enc, pcm, bits);
				p25_ldu_voice_put(u, f, bits);
			}
			put_unit(u, P25_LDU_SYMS);
		}
		p25_unit_begin(u, P25_TDU_SYMS, (uint16_t)nac, P25_DUID_TDU, P25_SS_UNKNOWN);
		put_unit(u, P25_TDU_SYMS);
	}
	for (int i = 0; i < 2400; i++) put_sym(0);

	size_t na = (size_t)(nsym * SPS);
	double *air = calloc(na + 8000, sizeof *air);
	int tx = (int)arg(argc, argv, "tx", 0), late = (int)arg(argc, argv, "late", 0);
	if (tx) {       /* the server's pacing: 20 ms at a time, 40 ms ahead of the speech */
		p25_host_t *t = p25_host_create(NULL, NULL);
		p25_host_txcfg_t cfg = { .nac = (uint16_t)nac, .tgid = 4711, .src = 3021234, .invert = arg(argc, argv, "txinvert", 0) != 0 };
		size_t w = 0, sn = 0;
		int blocks = ldus * 9, held = 0, peak = 0;
		p25_host_tx_begin(t, &cfg);
		e_in = 0;
		for (int b = -1; ; b++) {
			int16_t m[320], o[160];
			size_t got = p25_host_tx_pull(t, o, 160);
			for (size_t i = 0; i < got; i++) {
				if (abs(o[i]) > peak) peak = abs(o[i]);
				if (2400 + w < na + 8000) air[2400 + w++] = o[i];
			}
			if (got < 160) break;
			if (b < 0) continue;
			if (b == blocks) p25_host_tx_end(t);
			if (b >= blocks) continue;
			held++;
			if (late && b % late == late - 1) continue;     /* comes with the next */
			for (int i = 0; i < held * 160; i++, sn++) {
				double tt = sn / 8000.0, v = 0;
				for (int k = 1; k < 20; k++) v += sin(2 * PI * 120 * k * tt) / (1 + fabs(k - 5.0));
				m[i] = (int16_t)(2500 * v);
				e_in += (double)m[i] * m[i];
			}
			p25_host_tx_speech(t, m, (size_t)held * 160);
			held = 0;
		}
		n_in = sn;
		na = 2400 + w + 4000;
		start_sym[0] = 1440;
		printf("tx %zu samples, filler %u, peak %d\n", w, p25_host_tx_filler(t), peak);
		p25_host_destroy(t);
	}
	int only = (int)arg(argc, argv, "only", 0);
	for (size_t i = 0; i < na && !tx; i++) {
		double t = i / SPS * (1 + ppm * 1e-6), v = 0;
		long s0 = (long)floor(t);
		int c = 0;
		while (c + 1 < calls && s0 >= (long)start_sym[c + 1] - 600) c++;
		for (long s = s0 - SPAN + 1; s <= s0 + SPAN - 1; s++)
			if (s >= 0 && s < (long)nsym && syms[s] != 0) v += syms[s] * tab[(int)lrint((t - s + SPAN) * PRES)];
		if (only) v = (i / 8000) % 2 ? 3 * sin(2 * PI * (300 + (i / 8000) * 137) * i / 8000.0) : 0;
		air[i] = 2000 * v * (c & 1 ? again : 1);
	}
	for (int i = 1; i < argc; i++)
		if (!strncmp(argv[i], "in=", 3)) {
			FILE *f = fopen(argv[i] + 3, "rb");
			int16_t v;
			if (!f) return 1;
			fseek(f, 0, SEEK_END);
			na = (size_t)ftell(f) / 2;
			rewind(f);
			air = realloc(air, na * sizeof *air + 1);
			for (size_t k = 0; k < na && fread(&v, 2, 1, f) == 1; k++) air[k] = v;
			fclose(f);
		}
	if (arg(argc, argv, "smear", 0)) {      /* as ysf_loop.c: a low shelf, then an all-pass near the band edge */
		double fs = 8000, ap = exp(-2 * PI * 150 / fs), az = exp(-2 * PI * 700 / fs), g = (1 + ap) / (1 + az);
		double w0 = 2 * PI * 2300 / fs, al = sin(w0) / 1.4, b0 = 1 - al, b1 = -2 * cos(w0), b2 = 1 + al;
		double x1 = 0, y1 = 0, ax1 = 0, ax2 = 0, ay1 = 0, ay2 = 0;
		for (size_t i = 0; i < na; i++) {
			double x = air[i], y = g * (x - az * x1) + ap * y1;
			x1 = x; y1 = y;
			double o = (b0 * y + b1 * ax1 + b2 * ax2 - b1 * ay1 - b0 * ay2) / b2;
			ax2 = ax1; ax1 = y; ay2 = ay1; ay1 = o;
			air[i] = o;
		}
	}
	srand(1);
	FILE *out = NULL;
	for (int i = 1; i < argc; i++)
		if (!strncmp(argv[i], "out=", 4)) out = fopen(argv[i] + 4, "wb");
	for (size_t i = cut; i < na; i++) {
		double v = i >= fade && i < fade + flen ? 6000 * gauss() : air[i] * gain + off + noise * gauss();
		int16_t s = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
		fed = i;
		if (out) fwrite(&s, 2, 1, out);
		p25_host_rx(h, &s, 1);
	}
	if (out) fclose(out);
	uint32_t units, coast;
	p25_host_rx_stats(h, &units, &coast);
	printf("starts %d updates %d ends %d units %u coasted %u voice %zu of %d polarity %d quality %d\n", events[0], events[1], events[2],
	       units, coast, spk / 160, calls * ldus * 9, p25_host_rx_polarity(h), p25_host_rx_quality(h));
	printf("speech rms in %.0f out %.0f first at %.0f ms after the call's start\n", n_in ? sqrt(e_in / (double)n_in) : 0, spk ? sqrt(e_out / (double)spk) : 0,
	       spk ? (first_speech - start_sym[0] * SPS) / 8.0 : 0);
	p25_host_destroy(h);
	free(air);
	free(syms);
	return 0;
}
