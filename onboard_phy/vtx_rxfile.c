/*
 * vtx_rxfile.c - offline receiver for testing vtx_tx without a second radio.
 *
 * Reads int16 I/Q (a vtx_tx --file output, or a capture from the RX board), optionally
 * adds channel impairments, demodulates and deframes it with the same phy.c the board
 * will use, and checks every recovered datagram against the vtx_test.h pattern.
 *
 *   vtx_rxfile IN.iq [--cfo cyc/sample] [--delay 0..1] [--snr dB] [--gain g] [--test]
 *
 *   --test   expect vtx_test.h datagrams; report exact matches / mismatches / gaps
 *   --gain   scale samples (e.g. 0.0625 to mimic the 12-bit ADC levels of a capture)
 */
#include "phy.h"
#include "vtx_test.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { int test, list; long ok, bad, gaps, first, last; int have_last; } stats_t;
static long g_samp_pos = 0;   /* input sample count when the current chunk ends (for --list) */

static void on_frame(void *u, int type, uint16_t seq, const uint8_t *p, uint16_t len) {
    stats_t *s = u;
    if (type != PHY_FT_DATA || !s->test) return;
    if (len < 2) { s->bad++; return; }
    uint32_t tseq = ((uint32_t)p[0] << 8) | p[1];           /* low 16 bits of the generator's seq */
    /* the generator's seq can exceed 16 bits; the low 16 are enough to rebuild length/content
       only if seq < 65536 - tests stay below that */
    uint8_t ref[PHY_MAX_PAYLOAD];
    uint16_t rl = vtx_test_len(tseq);
    vtx_test_fill(tseq, ref, rl);
    if (rl == len && !memcmp(ref, p, len)) s->ok++; else s->bad++;
    if (s->have_last && (uint16_t)(seq - (uint16_t)s->last) != 1) {
        int miss = (uint16_t)(seq - (uint16_t)s->last) - 1;
        s->gaps += miss;
        if (s->list) printf("  gap: %d frame(s) missing before seq %u (near input sample %ld)\n", miss, seq, g_samp_pos);
    }
    if (!s->have_last) s->first = seq;
    s->last = seq; s->have_last = 1;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: vtx_rxfile IN.iq [--cfo c] [--delay d] [--snr dB] [--gain g] [--test]\n"); return 2; }
    double cfo = 0, delay = 0, snr = 200, gain = 1; stats_t st = {0};
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--cfo")) cfo = atof(argv[++i]);
        else if (!strcmp(argv[i], "--delay")) delay = atof(argv[++i]);
        else if (!strcmp(argv[i], "--snr")) snr = atof(argv[++i]);
        else if (!strcmp(argv[i], "--gain")) gain = atof(argv[++i]);
        else if (!strcmp(argv[i], "--test")) st.test = 1;
        else if (!strcmp(argv[i], "--list")) st.list = 1;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    phy_demod d; phy_demod_init(&d);
    phy_deframer fr; phy_deframer_init(&fr);
    enum { CH = 65536 };
    int16_t *in = malloc(4 * CH), *x = malloc(4 * CH); uint8_t *sym = malloc(CH);
    double ph = 0, pi = 0, pq = 0, sig_rms = 0; long nsamp = 0; size_t n;
    srand(7);
    while ((n = fread(in, 4, CH, f)) > 0) {
        for (size_t k = 0; k < n; k++) {
            double si = in[2 * k] * gain, sq = in[2 * k + 1] * gain;
            double yi = (1 - delay) * si + delay * pi, yq = (1 - delay) * sq + delay * pq;   /* fractional delay */
            pi = si; pq = sq;
            double c = cos(ph), s = sin(ph), zi = yi * c - yq * s, zq = yi * s + yq * c;
            ph += 2 * M_PI * cfo; if (ph > M_PI) ph -= 2 * M_PI;
            if (nsamp < 100000) sig_rms += zi * zi + zq * zq;
            double nsd = 0;
            if (snr < 199 && nsamp >= 100000) nsd = sqrt(sig_rms / 100000 / 2) * pow(10, -snr / 20);
            if (nsd > 0) {
                double u1 = (rand() + 1.0) / (RAND_MAX + 2.0), u2 = (rand() + 1.0) / (RAND_MAX + 2.0), r = sqrt(-2 * log(u1)) * nsd;
                zi += r * cos(2 * M_PI * u2); zq += r * sin(2 * M_PI * u2);
            }
            x[2 * k] = (int16_t)lrint(zi); x[2 * k + 1] = (int16_t)lrint(zq);
            nsamp++;
        }
        g_samp_pos = nsamp;
        int ns = phy_demod_process(&d, x, (int)n, sym, CH);
        phy_deframer_feed(&fr, sym, ns, on_frame, &st);
    }
    fclose(f);
    printf("samples %ld | syncs %ld | data frames OK %ld | idle frames OK %ld | header CRC bad %ld | payload CRC bad %ld\n",
           nsamp, fr.syncs, fr.frames_ok, fr.idle_ok, fr.hdr_bad, fr.pay_bad);
    if (st.test) printf("test datagrams: %ld exact, %ld wrong content, %ld missing (seq %ld..%ld)\n", st.ok, st.bad, st.gaps, st.first, st.last);
    return st.test ? !(st.ok > 0 && st.bad == 0) : 0;
}
