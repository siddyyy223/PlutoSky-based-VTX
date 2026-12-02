/*
 * phy_bench_opt.c - optimised version of phy_bench.c (same PHY, same test, same check).
 *
 *   TX: bits -> Gray QPSK -> polyphase RRC interpolation (sps=2; only non-zero taps)
 *       -> int16 I/Q.  Symbol history in a double-length circular buffer (no memmove).
 *   RX: int16 I/Q -> RRC matched filter (double-length circular buffers, contiguous
 *       windows so GCC vectorises with NEON) -> Gardner timing (linear interp) ->
 *       2nd-order Costas loop with a phasor NCO (no sin/cos per symbol) -> decisions.
 *
 * Build (board):  arm-linux-gnueabihf-gcc -O3 -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard \
 *                   -ffast-math -o phy_bench_opt phy_bench_opt.c -lm
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SPS    2
#define NTAPS  33
#define NPH    ((NTAPS + SPS - 1) / SPS)   /* taps per polyphase branch: 17 */
#define ALPHA  0.35f
#define PI_F   3.14159265f

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

static void rrc_taps(float *h, int n, int sps, float a) {
    int mid = n / 2; double e = 0;
    for (int i = 0; i < n; i++) {
        double t = (double)(i - mid) / sps, v;
        if (fabs(t) < 1e-9) v = 1.0 - a + 4 * a / M_PI;
        else if (fabs(fabs(4 * a * t) - 1.0) < 1e-9)
            v = a / sqrt(2) * ((1 + 2 / M_PI) * sin(M_PI / (4 * a)) + (1 - 2 / M_PI) * cos(M_PI / (4 * a)));
        else
            v = (sin(M_PI * t * (1 - a)) + 4 * a * t * cos(M_PI * t * (1 + a))) / (M_PI * t * (1 - 16 * a * a * t * t));
        h[i] = (float)v; e += v * v;
    }
    for (int i = 0; i < n; i++) h[i] /= (float)sqrt(e);
}

/* ---------------- TX: polyphase ---------------- */
static void tx(const uint8_t *bits, int nsym, const float *h, int16_t *iq) {
    /* branch k uses taps h[k], h[k+2], h[k+4] ... applied to the symbol history (newest first) */
    float ph[SPS][NPH];
    for (int k = 0; k < SPS; k++) for (int m = 0; m < NPH; m++) { int j = k + SPS * m; ph[k][m] = j < NTAPS ? h[j] : 0.f; }
    static const float mi[4] = {0.7071f, -0.7071f, 0.7071f, -0.7071f}, mq[4] = {0.7071f, 0.7071f, -0.7071f, -0.7071f};
    float si[2 * NPH] = {0}, sq[2 * NPH] = {0};   /* double-length circular symbol history */
    int pos = 0;
    const float scale = 2047.f * 2.f;
    for (int s = 0; s < nsym; s++) {
        int b = (bits[2 * s] << 1) | bits[2 * s + 1];
        pos = pos == 0 ? NPH - 1 : pos - 1;          /* newest at si[pos] */
        si[pos] = si[pos + NPH] = mi[b]; sq[pos] = sq[pos + NPH] = mq[b];
        const float *wi = si + pos, *wq = sq + pos;    /* contiguous window: newest..oldest */
        for (int k = 0; k < SPS; k++) {
            const float *c = ph[k];
            float yi = 0, yq = 0;
            for (int m = 0; m < NPH; m++) { yi += c[m] * wi[m]; yq += c[m] * wq[m]; }
            iq[2 * (s * SPS + k)] = (int16_t)(yi * scale);
            iq[2 * (s * SPS + k) + 1] = (int16_t)(yq * scale);
        }
    }
}

/* ---------------- channel (test only, not timed) - identical to phy_bench.c ---------------- */
static void channel(const int16_t *in, int16_t *out, int n, float cfo, float frac_delay, float snr_db) {
    float ph = 0, nsd = powf(10.f, -snr_db / 20.f) * 1500.f;
    for (int i = 0; i < n; i++) {
        int i0 = i > 0 ? i - 1 : 0;
        float xi = (1 - frac_delay) * in[2 * i] + frac_delay * in[2 * i0];
        float xq = (1 - frac_delay) * in[2 * i + 1] + frac_delay * in[2 * i0 + 1];
        float c = cosf(ph), s = sinf(ph);
        float yi = xi * c - xq * s, yq = xi * s + xq * c;
        float u1 = (rand() + 1.f) / (RAND_MAX + 2.f), u2 = (rand() + 1.f) / (RAND_MAX + 2.f);
        float r = sqrtf(-2 * logf(u1)) * nsd;
        out[2 * i] = (int16_t)(yi + r * cosf(2 * PI_F * u2));
        out[2 * i + 1] = (int16_t)(yq + r * sinf(2 * PI_F * u2));
        ph += 2 * PI_F * cfo; if (ph > PI_F) ph -= 2 * PI_F;
    }
}

/* ---------------- RX ---------------- */
typedef struct { float i, q; } cf;
static int rx(const int16_t *iq, int nsamp, const float *h, uint8_t *bits_out, int max_sym) {
    float hr[NTAPS];                                   /* taps reversed so the window runs oldest..newest */
    for (int j = 0; j < NTAPS; j++) hr[j] = h[NTAPS - 1 - j];
    float bi[2 * NTAPS] = {0}, bq[2 * NTAPS] = {0};    /* double-length circular sample history */
    int pos = 0;
    cf mf_prev2 = {0}, mf_prev = {0}, prev_sym = {0};
    float mu = 0.5f; const float t_gain = 0.01f; float pwr = 1e6f;
    float nco_c = 1.f, nco_s = 0.f, fr = 0.f;           /* Costas: phasor and frequency (rad/symbol) */
    const float a1 = 0.02f, a2 = 0.0002f;
    int nsym = 0, cnt = 0;
    for (int n = 0; n < nsamp && nsym < max_sym; n++) {
        float xi = iq[2 * n], xq = iq[2 * n + 1];
        bi[pos] = bi[pos + NTAPS] = xi; bq[pos] = bq[pos + NTAPS] = xq;
        pos = pos + 1 == NTAPS ? 0 : pos + 1;
        const float *wi = bi + pos, *wq = bq + pos;    /* oldest..newest, contiguous */
        float yi = 0, yq = 0;
        for (int j = 0; j < NTAPS; j++) { yi += hr[j] * wi[j]; yq += hr[j] * wq[j]; }
        cf y = {yi, yq};
        if (++cnt >= SPS) {
            cnt -= SPS;
            cf s   = { mf_prev.i  + mu * (y.i - mf_prev.i),        mf_prev.q  + mu * (y.q - mf_prev.q) };
            cf mid = { mf_prev2.i + mu * (mf_prev.i - mf_prev2.i), mf_prev2.q + mu * (mf_prev.q - mf_prev2.q) };
            pwr = 0.999f * pwr + 0.001f * (s.i * s.i + s.q * s.q);
            float e = ((prev_sym.i - s.i) * mid.i + (prev_sym.q - s.q) * mid.q) / (pwr + 1.f);
            mu += t_gain * e;
            if (mu >= 1.f) { mu -= 1.f; cnt -= 1; } else if (mu < 0.f) { mu += 1.f; cnt += 1; }
            prev_sym = s;
            /* derotate by the NCO phasor */
            float zi = s.i * nco_c + s.q * nco_s, zq = -s.i * nco_s + s.q * nco_c;
            float di_ = zi > 0 ? 1.f : -1.f, dq_ = zq > 0 ? 1.f : -1.f;
            float pe = (di_ * zq - dq_ * zi) / (fabsf(zi) + fabsf(zq) + 1e-3f);
            fr += a2 * pe;
            float d = fr + a1 * pe;                    /* phase step, small: sin~d, cos~1-d^2/2 */
            float dc = 1.f - 0.5f * d * d, ds = d;
            float nc = nco_c * dc - nco_s * ds, ns = nco_s * dc + nco_c * ds;
            float g = 1.5f - 0.5f * (nc * nc + ns * ns); /* renormalise (one Newton step) */
            nco_c = nc * g; nco_s = ns * g;
            bits_out[2 * nsym] = zq < 0;
            bits_out[2 * nsym + 1] = zi < 0;
            nsym++;
        }
        mf_prev2 = mf_prev; mf_prev = y;
    }
    return nsym;
}

static int rot_bits(int b, int k) {
    int i = (b & 1) ? -1 : 1, q = (b & 2) ? -1 : 1;
    for (int r = 0; r < k; r++) { int t = i; i = -q; q = t; }
    return ((q < 0) << 1) | (i < 0);
}
static void count_errors(const uint8_t *ref, const uint8_t *got, int nsym, int skip, long *best_err, long *nbits) {
    *best_err = -1; *nbits = 0;
    for (int off = -20; off < 20; off++) for (int r = 0; r < 4; r++) {
        long e = 0, nb = 0;
        for (int s = skip; s < nsym - 40; s++) {
            int g = (got[2 * (s + off)] << 1) | got[2 * (s + off) + 1];
            int x = rot_bits((ref[2 * s] << 1) | ref[2 * s + 1], r);
            e += ((g ^ x) & 1) + (((g ^ x) >> 1) & 1); nb += 2;
        }
        if (*best_err < 0 || e < *best_err) { *best_err = e; *nbits = nb; }
    }
}

int main(int argc, char **argv) {
    int nsym = argc > 1 ? atoi(argv[1]) : 1000000;
    float h[NTAPS]; rrc_taps(h, NTAPS, SPS, ALPHA);
    uint8_t *bits = malloc(2 * nsym), *rbits = malloc(2 * nsym);
    int16_t *txiq = malloc(4 * SPS * nsym), *rxiq = malloc(4 * SPS * nsym);
    srand(1);
    for (int i = 0; i < 2 * nsym; i++) bits[i] = rand() & 1;
    double t0 = now(); tx(bits, nsym, h, txiq); double t_tx = now() - t0;
    channel(txiq, rxiq, SPS * nsym, 2e-4f, 0.3f, 25.f);
    t0 = now(); int got = rx(rxiq, SPS * nsym, h, rbits, nsym); double t_rx = now() - t0;
    long err, nb; count_errors(bits, rbits, got, 5000, &err, &nb);
    printf("symbols            : %d (%d samples, sps=%d, %d-tap RRC) [optimised]\n", nsym, SPS * nsym, SPS, NTAPS);
    printf("TX  time %.3f s -> %.2f Msym/s  = %.2f MS/s  (one core)\n", t_tx, nsym / t_tx / 1e6, SPS * nsym / t_tx / 1e6);
    printf("RX  time %.3f s -> %.2f Msym/s  = %.2f MS/s  (one core)\n", t_rx, got / t_rx / 1e6, SPS * got / t_rx / 1e6);
    printf("RX  check: %ld bit errors in %ld bits after lock (BER %.2e) %s\n", err, nb, nb ? (double)err / nb : 1.0,
           (nb && err * 1000 < nb) ? "OK" : "LOOPS DID NOT LOCK");
    return 0;
}
