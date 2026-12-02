/*
 * phy_bench.c - can the board's ARM run a QPSK modem in software?
 *
 * Times the per-sample DSP of a plain QPSK PHY at 2 samples/symbol and checks
 * that it actually works (bit errors after the loops lock):
 *   TX: bits -> Gray QPSK -> RRC interpolation (sps=2) -> int16 I/Q (AD936x format)
 *   RX: int16 I/Q -> RRC matched filter -> Gardner timing recovery (linear interp)
 *       -> 2nd-order Costas loop -> hard decisions
 * The test channel adds a carrier frequency offset and a fractional timing offset.
 * Phase ambiguity (4-fold) is resolved by trying all four rotations when counting errors.
 *
 * Build (board):  arm-linux-gnueabihf-gcc -O3 -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard \
 *                   -ffast-math -o phy_bench phy_bench.c -lm
 * Build (PC):     gcc -O3 -march=native -ffast-math -o phy_bench_x86 phy_bench.c -lm
 * Run:            ./phy_bench [symbols]
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SPS    2
#define NTAPS  33            /* RRC span 16 symbols at sps=2, +1 */
#define ALPHA  0.35f
#define PI_F   3.14159265f

static double now(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void rrc_taps(float *h, int n, int sps, float a) {
    int mid = n / 2; double e = 0;
    for (int i = 0; i < n; i++) {
        double t = (double)(i - mid) / sps, v;
        if (fabs(t) < 1e-9) v = 1.0 - a + 4 * a / M_PI;
        else if (fabs(fabs(4 * a * t) - 1.0) < 1e-9)
            v = a / sqrt(2) * ((1 + 2 / M_PI) * sin(M_PI / (4 * a)) + (1 - 2 / M_PI) * cos(M_PI / (4 * a)));
        else
            v = (sin(M_PI * t * (1 - a)) + 4 * a * t * cos(M_PI * t * (1 + a))) /
                (M_PI * t * (1 - 16 * a * a * t * t));
        h[i] = (float)v; e += v * v;
    }
    for (int i = 0; i < n; i++) h[i] /= (float)sqrt(e);
}

/* ---------------- TX ---------------- */
static void tx(const uint8_t *bits, int nsym, const float *h, int16_t *iq /* 2*SPS*nsym */) {
    static const float m[4][2] = {{0.7071f, 0.7071f}, {-0.7071f, 0.7071f}, {0.7071f, -0.7071f}, {-0.7071f, -0.7071f}};
    float hi[NTAPS] = {0}, hq[NTAPS] = {0};        /* upsampled history (zero-stuffed) */
    for (int s = 0; s < nsym; s++) {
        int b = (bits[2 * s] << 1) | bits[2 * s + 1];
        for (int k = 0; k < SPS; k++) {
            memmove(hi + 1, hi, (NTAPS - 1) * sizeof(float));
            memmove(hq + 1, hq, (NTAPS - 1) * sizeof(float));
            hi[0] = k == 0 ? m[b][0] : 0.f; hq[0] = k == 0 ? m[b][1] : 0.f;
            float yi = 0, yq = 0;
            for (int j = 0; j < NTAPS; j++) { yi += h[j] * hi[j]; yq += h[j] * hq[j]; }
            iq[2 * (s * SPS + k)]     = (int16_t)(yi * 1.0f * 2047.f * 2.f);  /* ~12-bit DAC range */
            iq[2 * (s * SPS + k) + 1] = (int16_t)(yq * 1.0f * 2047.f * 2.f);
        }
    }
}

/* ---------------- channel (test only, not timed) ---------------- */
static void channel(const int16_t *in, int16_t *out, int n, float cfo_cyc_per_sample, float frac_delay, float snr_db) {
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
        ph += 2 * PI_F * cfo_cyc_per_sample; if (ph > PI_F) ph -= 2 * PI_F;
    }
}

/* ---------------- RX ---------------- */
typedef struct { float i, q; } cf;
static float g_tsign = 1.f;                 /* Gardner loop sign (set from argv for testing) */
static int rx(const int16_t *iq, int nsamp, const float *h, uint8_t *bits_out, int max_sym) {
    float di[NTAPS] = {0}, dq[NTAPS] = {0};
    cf mf_prev2 = {0}, mf_prev = {0};       /* last matched-filter outputs */
    float mu = 0.5f;                        /* timing fractional phase, sample = (n-1) + mu */
    const float t_gain = 0.01f;             /* Gardner loop gain (error is power-normalised) */
    float ph = 0, fr = 0;                   /* Costas phase / frequency */
    const float a1 = 0.02f, a2 = 0.0002f;   /* Costas loop gains */
    float pwr = 1e6f;                       /* running symbol power, for normalisation */
    cf prev_sym = {0};
    int nsym = 0, cnt = 0;
    for (int n = 0; n < nsamp && nsym < max_sym; n++) {
        memmove(di + 1, di, (NTAPS - 1) * sizeof(float));
        memmove(dq + 1, dq, (NTAPS - 1) * sizeof(float));
        di[0] = iq[2 * n]; dq[0] = iq[2 * n + 1];
        cf y = {0, 0};
        for (int j = 0; j < NTAPS; j++) { y.i += h[j] * di[j]; y.q += h[j] * dq[j]; }
        cnt++;
        if (cnt >= SPS) {                       /* symbol strobe */
            cnt -= SPS;
            /* on-time sample at t = (n-1)+mu, mid-symbol sample half a symbol (= 1 sample) earlier */
            cf s   = { mf_prev.i  + mu * (y.i - mf_prev.i),        mf_prev.q  + mu * (y.q - mf_prev.q) };
            cf mid = { mf_prev2.i + mu * (mf_prev.i - mf_prev2.i), mf_prev2.q + mu * (mf_prev.q - mf_prev2.q) };
            pwr = 0.999f * pwr + 0.001f * (s.i * s.i + s.q * s.q);
            /* Gardner TED, normalised by symbol power */
            float e = ((prev_sym.i - s.i) * mid.i + (prev_sym.q - s.q) * mid.q) / (pwr + 1.f);
            mu += g_tsign * t_gain * e;
            /* interpolator control: moving past a sample boundary shifts the strobe */
            if (mu >= 1.f) { mu -= 1.f; cnt -= 1; }   /* sample later: wait one extra input sample */
            else if (mu < 0.f) { mu += 1.f; cnt += 1; } /* sample earlier: strobe one sample sooner */
            prev_sym = s;
            /* Costas: derotate, decide, phase error */
            float c = cosf(ph), sn = sinf(ph);
            float zi = s.i * c + s.q * sn, zq = -s.i * sn + s.q * c;
            float di_ = zi > 0 ? 1.f : -1.f, dq_ = zq > 0 ? 1.f : -1.f;
            float pe = (di_ * zq - dq_ * zi) / (fabsf(zi) + fabsf(zq) + 1e-3f);
            fr += a2 * pe; ph += fr + a1 * pe;
            if (ph > PI_F) ph -= 2 * PI_F; else if (ph < -PI_F) ph += 2 * PI_F;
            /* TX map: bit0 -> sign of Q, bit1 -> sign of I */
            bits_out[2 * nsym]     = zq < 0;
            bits_out[2 * nsym + 1] = zi < 0;
            nsym++;
        }
        mf_prev2 = mf_prev; mf_prev = y;
    }
    return nsym;
}

/* errors after lock: try all 4 QPSK rotations and a few symbol offsets */
/* bits (bit0 -> Q sign, bit1 -> I sign) -> constellation point, rotated k*90deg, -> bits */
static int rot_bits(int b, int k) {
    int i = (b & 1) ? -1 : 1, q = (b & 2) ? -1 : 1;
    for (int r = 0; r < k; r++) { int t = i; i = -q; q = t; }   /* multiply by j */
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
    if (argc > 2) g_tsign = (float)atof(argv[2]);
    float h[NTAPS]; rrc_taps(h, NTAPS, SPS, ALPHA);
    uint8_t *bits = malloc(2 * nsym), *rbits = malloc(2 * nsym);
    int16_t *txiq = malloc(4 * SPS * nsym), *rxiq = malloc(4 * SPS * nsym);
    srand(1);
    for (int i = 0; i < 2 * nsym; i++) bits[i] = rand() & 1;

    double t0 = now(); tx(bits, nsym, h, txiq); double t_tx = now() - t0;
    channel(txiq, rxiq, SPS * nsym, 2e-4f /* CFO: 2e-4 cyc/sample */, 0.3f, 25.f);
    t0 = now(); int got = rx(rxiq, SPS * nsym, h, rbits, nsym); double t_rx = now() - t0;

    long err, nb; count_errors(bits, rbits, got, 5000, &err, &nb);
    printf("symbols            : %d (%d samples, sps=%d, %d-tap RRC)\n", nsym, SPS * nsym, SPS, NTAPS);
    printf("TX  time %.3f s -> %.2f Msym/s  = %.2f MS/s  (one core)\n", t_tx, nsym / t_tx / 1e6, SPS * nsym / t_tx / 1e6);
    printf("RX  time %.3f s -> %.2f Msym/s  = %.2f MS/s  (one core)\n", t_rx, got / t_rx / 1e6, SPS * got / t_rx / 1e6);
    printf("RX  check: %ld bit errors in %ld bits after lock (BER %.2e) %s\n", err, nb, nb ? (double)err / nb : 1.0,
           (nb && err * 1000 < nb) ? "OK" : "LOOPS DID NOT LOCK - DSP numbers still valid, decoder needs tuning");
    return 0;
}
