/* phy.c - see phy.h. DSP identical to bench/phy_bench_opt.c. */
#include "phy.h"
#include <math.h>
#include <string.h>

/* ---------------- checksums ---------------- */
static uint32_t crc32_tab[256];
static int crc32_ready = 0;
uint32_t phy_crc32(const uint8_t *p, size_t n) {          /* CRC-32/IEEE, table-driven */
    if (!crc32_ready) {
        for (uint32_t v = 0; v < 256; v++) {
            uint32_t c = v;
            for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
            crc32_tab[v] = c;
        }
        crc32_ready = 1;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = (c >> 8) ^ crc32_tab[(c ^ p[i]) & 0xFF];
    return ~c;
}
uint16_t phy_crc16(const uint8_t *p, size_t n) {            /* CRC-16/CCITT-FALSE */
    uint16_t c = 0xFFFF;
    for (size_t i = 0; i < n; i++) {
        c ^= (uint16_t)p[i] << 8;
        for (int k = 0; k < 8; k++) c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021) : (uint16_t)(c << 1);
    }
    return c;
}

/* ---------------- PN15 additive scrambler (x^15 + x^14 + 1) ---------------- */
static uint8_t pn15_byte(uint16_t *s) {
    uint8_t out = 0;
    for (int k = 0; k < 8; k++) {
        int bit = ((*s >> 14) ^ (*s >> 13)) & 1;
        *s = (uint16_t)(((*s << 1) | bit) & 0x7FFF);
        out = (uint8_t)((out << 1) | bit);
    }
    return out;
}
#define PN15_SEED 0x4A80

size_t phy_build_frame(uint8_t *out, int type, uint16_t seq, const uint8_t *payload, uint16_t len) {
    if (len > PHY_MAX_PAYLOAD) len = PHY_MAX_PAYLOAD;
    for (int i = 0; i < PHY_SYNC_BYTES; i++) out[i] = (uint8_t)(PHY_SYNC >> (56 - 8 * i));
    uint8_t *h = out + PHY_SYNC_BYTES;
    h[0] = PHY_VERSION; h[1] = (uint8_t)type;
    h[2] = (uint8_t)(len >> 8); h[3] = (uint8_t)len;
    h[4] = (uint8_t)(seq >> 8); h[5] = (uint8_t)seq;
    uint16_t hc = phy_crc16(h, 6);
    h[6] = (uint8_t)(hc >> 8); h[7] = (uint8_t)hc;
    uint8_t *p = h + PHY_HDR_BYTES;
    if (len) memcpy(p, payload, len);
    uint32_t pc = phy_crc32(p, len);
    p[len] = (uint8_t)(pc >> 24); p[len + 1] = (uint8_t)(pc >> 16); p[len + 2] = (uint8_t)(pc >> 8); p[len + 3] = (uint8_t)pc;
    size_t nscr = PHY_HDR_BYTES + len + 4;
    /* the PN15 sequence restarts every frame: precompute it once */
    static uint8_t pn[PHY_HDR_BYTES + PHY_MAX_PAYLOAD + 4];
    static int pn_ready = 0;
    if (!pn_ready) { uint16_t s = PN15_SEED; for (size_t i = 0; i < sizeof pn; i++) pn[i] = pn15_byte(&s); pn_ready = 1; }
    for (size_t i = 0; i < nscr; i++) h[i] ^= pn[i];
    return PHY_SYNC_BYTES + nscr;
}

/* ---------------- RRC ---------------- */
void phy_rrc_taps(float *h) {
    const int n = PHY_NTAPS, mid = n / 2; const double a = PHY_ALPHA; double e = 0;
    for (int i = 0; i < n; i++) {
        double t = (double)(i - mid) / PHY_SPS, v;
        if (fabs(t) < 1e-9) v = 1.0 - a + 4 * a / M_PI;
        else if (fabs(fabs(4 * a * t) - 1.0) < 1e-9)
            v = a / sqrt(2) * ((1 + 2 / M_PI) * sin(M_PI / (4 * a)) + (1 - 2 / M_PI) * cos(M_PI / (4 * a)));
        else
            v = (sin(M_PI * t * (1 - a)) + 4 * a * t * cos(M_PI * t * (1 + a))) / (M_PI * t * (1 - 16 * a * a * t * t));
        h[i] = (float)v; e += v * v;
    }
    for (int i = 0; i < n; i++) h[i] /= (float)sqrt(e);
}

/* ---------------- modulator (polyphase RRC via lookup tables) ---------------- */
void phy_mod_init(phy_mod *m, float scale) {
    memset(m, 0, sizeof(*m));
    float h[PHY_NTAPS]; phy_rrc_taps(h);
    for (int k = 0; k < PHY_SPS; k++)
        for (int g = 0; g < PHY_LUT_GROUPS; g++)
            for (int v = 0; v < 256; v++) {
                double acc = 0;
                for (int b = 0; b < 8; b++) {
                    int j = 8 * g + b, t = k + PHY_SPS * j;          /* symbol j back, tap index t */
                    if (j >= PHY_NPH || t >= PHY_NTAPS) continue;
                    acc += h[t] * ((v >> b) & 1 ? -0.70710678 : 0.70710678);
                }
                m->lut[k][g][v] = (int32_t)lrint(acc * scale);
            }
    m->scale = scale;
}
static inline int16_t sat16i(int32_t v, long *clip) {
    if (v > 32767) { (*clip)++; return 32767; }
    if (v < -32767) { (*clip)++; return -32767; }
    return (int16_t)v;
}
void phy_mod_symbol(phy_mod *m, int sym, int16_t *iq) {
    const uint32_t mask = (PHY_NPH >= 32) ? 0xFFFFFFFFu : ((1u << PHY_NPH) - 1u);
    m->hi = ((m->hi << 1) | (sym & 1)) & mask;          /* bit set = negative I */
    m->hq = ((m->hq << 1) | ((sym >> 1) & 1)) & mask;   /* bit set = negative Q */
    for (int k = 0; k < PHY_SPS; k++) {
        int32_t yi = 0, yq = 0;
        for (int g = 0; g < PHY_LUT_GROUPS; g++) {
            yi += m->lut[k][g][(m->hi >> (8 * g)) & 0xFF];
            yq += m->lut[k][g][(m->hq >> (8 * g)) & 0xFF];
        }
        iq[2 * k] = sat16i(yi, &m->clipped);
        iq[2 * k + 1] = sat16i(yq, &m->clipped);
    }
}
void phy_mod_bytes(phy_mod *m, const uint8_t *b, size_t n, int16_t *iq) {
    for (size_t i = 0; i < n; i++)
        for (int k = 0; k < 4; k++) { phy_mod_symbol(m, (b[i] >> (6 - 2 * k)) & 3, iq); iq += 2 * PHY_SPS; }
}

/* ---------------- demodulator ---------------- */
void phy_demod_init(phy_demod *d) {
    memset(d, 0, sizeof(*d));
    float h[PHY_NTAPS]; phy_rrc_taps(h);
    for (int j = 0; j < PHY_NTAPS; j++) d->hr[j] = h[PHY_NTAPS - 1 - j];
    d->mu = 0.5f; d->pwr = 0.f; d->nco_c = 1.f;
}
int phy_demod_process(phy_demod *d, const int16_t *iq, int nsamp, uint8_t *out, int max_sym) {
    const float t_gain = 0.01f, a1 = 0.02f, a2 = 0.0002f;
    int ns = 0;
    for (int n = 0; n < nsamp && ns < max_sym; n++) {
        float xi = iq[2 * n], xq = iq[2 * n + 1];
        d->bi[d->pos] = d->bi[d->pos + PHY_NTAPS] = xi;
        d->bq[d->pos] = d->bq[d->pos + PHY_NTAPS] = xq;
        d->pos = d->pos + 1 == PHY_NTAPS ? 0 : d->pos + 1;
        const float *wi = d->bi + d->pos, *wq = d->bq + d->pos;
        float yi = 0, yq = 0;
        for (int j = 0; j < PHY_NTAPS; j++) { yi += d->hr[j] * wi[j]; yq += d->hr[j] * wq[j]; }
        if (++d->cnt >= PHY_SPS) {
            d->cnt -= PHY_SPS;
            float mu = d->mu;
            float si = d->mf_prev_i + mu * (yi - d->mf_prev_i), sq = d->mf_prev_q + mu * (yq - d->mf_prev_q);
            float mi = d->mf_prev2_i + mu * (d->mf_prev_i - d->mf_prev2_i), mq = d->mf_prev2_q + mu * (d->mf_prev_q - d->mf_prev2_q);
            d->pwr = 0.99f * d->pwr + 0.01f * (si * si + sq * sq);
            float e = ((d->prev_i - si) * mi + (d->prev_q - sq) * mq) / (d->pwr + 1e-3f);
            mu += t_gain * e;
            if (mu >= 1.f) { mu -= 1.f; d->cnt -= 1; } else if (mu < 0.f) { mu += 1.f; d->cnt += 1; }
            d->mu = mu; d->prev_i = si; d->prev_q = sq;
            float zi = si * d->nco_c + sq * d->nco_s, zq = -si * d->nco_s + sq * d->nco_c;
            float di = zi > 0 ? 1.f : -1.f, dq = zq > 0 ? 1.f : -1.f;
            float pe = (di * zq - dq * zi) / (fabsf(zi) + fabsf(zq) + 1e-3f);
            d->fr += a2 * pe;
            float st = d->fr + a1 * pe, dc = 1.f - 0.5f * st * st;
            float nc = d->nco_c * dc - d->nco_s * st, nsn = d->nco_s * dc + d->nco_c * st;
            float g = 1.5f - 0.5f * (nc * nc + nsn * nsn);
            d->nco_c = nc * g; d->nco_s = nsn * g;
            out[ns++] = (uint8_t)(((zq < 0) << 1) | (zi < 0));
        }
        d->mf_prev2_i = d->mf_prev_i; d->mf_prev2_q = d->mf_prev_q;
        d->mf_prev_i = yi; d->mf_prev_q = yq;
    }
    return ns;
}

/* ---------------- deframer ---------------- */
/* symbol rotated by k*90 degrees (sym: bit1 -> Q sign, bit0 -> I sign) */
static inline int rot_sym(int b, int k) {
    int i = (b & 1) ? -1 : 1, q = (b & 2) ? -1 : 1;
    for (int r = 0; r < k; r++) { int t = i; i = -q; q = t; }
    return ((q < 0) << 1) | (i < 0);
}
static uint8_t g_rot[4][4];
static int g_rot_ready = 0;

void phy_deframer_init(phy_deframer *f) {
    memset(f, 0, sizeof(*f));
    if (!g_rot_ready) {
        /* hypothesis r: received = original rotated by r*90 -> correct by rotating back */
        for (int r = 0; r < 4; r++) for (int s = 0; s < 4; s++) g_rot[r][s] = (uint8_t)rot_sym(s, (4 - r) % 4);
        g_rot_ready = 1;
    }
}

void phy_deframer_feed(phy_deframer *f, const uint8_t *sym, int n, phy_frame_cb cb, void *user) {
    for (int i = 0; i < n; i++) {
        int s = sym[i] & 3;
        if (f->state == 0) {
            for (int r = 0; r < 4; r++) {
                f->reg[r] = (f->reg[r] << 2) | g_rot[r][s];
                if (f->reg[r] == PHY_SYNC) {
                    f->rot = r; f->state = 1; f->nbytes = 0; f->need = PHY_HDR_BYTES;
                    f->nsym_in_byte = 0; f->cur = 0; f->lfsr = PN15_SEED; f->syncs++;
                    for (int k = 0; k < 4; k++) f->reg[k] = 0;
                    break;
                }
            }
            continue;
        }
        f->cur = (uint8_t)((f->cur << 2) | g_rot[f->rot][s]);
        if (++f->nsym_in_byte < 4) continue;
        f->nsym_in_byte = 0;
        f->buf[f->nbytes++] = f->cur ^ pn15_byte(&f->lfsr);
        f->cur = 0;
        if (f->nbytes < f->need) continue;
        if (f->state == 1) {
            const uint8_t *h = f->buf;
            uint16_t hc = (uint16_t)((h[6] << 8) | h[7]);
            uint16_t len = (uint16_t)((h[2] << 8) | h[3]);
            if (h[0] != PHY_VERSION || phy_crc16(h, 6) != hc || len > PHY_MAX_PAYLOAD || h[1] > PHY_FT_DATA) {
                f->hdr_bad++; f->state = 0; continue;
            }
            f->type = h[1]; f->len = len; f->seq = (uint16_t)((h[4] << 8) | h[5]);
            f->state = 2; f->need = PHY_HDR_BYTES + len + 4;
            continue;
        }
        /* state 2: payload + CRC complete */
        const uint8_t *p = f->buf + PHY_HDR_BYTES;
        uint32_t pc = ((uint32_t)p[f->len] << 24) | ((uint32_t)p[f->len + 1] << 16) | ((uint32_t)p[f->len + 2] << 8) | p[f->len + 3];
        if (phy_crc32(p, f->len) == pc) {
            if (f->type == PHY_FT_IDLE) f->idle_ok++; else f->frames_ok++;
            if (cb) cb(user, f->type, f->seq, p, f->len);
        } else {
            f->pay_bad++;
        }
        f->state = 0;
    }
}
