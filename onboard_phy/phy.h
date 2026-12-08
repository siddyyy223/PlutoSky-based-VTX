/*
 * phy.h - on-board QPSK PHY for the PlutoSky VTX (shared by TX and RX programs).
 *
 * Waveform: Gray-coded coherent QPSK, root-raised-cosine (alpha 0.35, 33 taps),
 * 2 samples/symbol. Same DSP as onboard_phy/bench/phy_bench_opt.c (benchmarked on
 * the Pluto: TX 3.15 Msym/s, RX 1.12 Msym/s per Cortex-A9 core).
 *
 * Radio frame (one per RTP/UDP datagram; idle frames fill gaps):
 *
 *   SYNC 8 B | ver 1 | type 1 | len 2 | seq 2 | hcrc 2 | payload len B | pcrc 4
 *   (sent as-is)  \______________ scrambled (PN15, reset each frame) ______________/
 *
 *   SYNC  0x1ACFFC1DE8A3F25B, never scrambled; the receiver finds it in all four
 *         QPSK phase rotations, which also resolves the carrier-phase ambiguity.
 *   hcrc  CRC-16/CCITT over ver..seq, so a corrupted length is never trusted.
 *   pcrc  CRC-32 (IEEE) over the payload.
 * Bytes go out MSB first, two bits per symbol: sym = (b0 << 1) | b1,
 * I = b1 ? -A : +A, Q = b0 ? -A : +A.
 */
#ifndef PHY_H
#define PHY_H
#include <stddef.h>
#include <stdint.h>

#define PHY_SPS          2
#define PHY_NTAPS        33
#define PHY_NPH          ((PHY_NTAPS + PHY_SPS - 1) / PHY_SPS)
#define PHY_ALPHA        0.35f
#define PHY_SYNC         0x1ACFFC1DE8A3F25BULL
#define PHY_SYNC_BYTES   8
#define PHY_HDR_BYTES    8
#define PHY_MAX_PAYLOAD  2048
#define PHY_MAX_FRAME    (PHY_SYNC_BYTES + PHY_HDR_BYTES + PHY_MAX_PAYLOAD + 4)
#define PHY_VERSION      1

enum { PHY_FT_IDLE = 0, PHY_FT_DATA = 1 };

uint32_t phy_crc32(const uint8_t *p, size_t n);
uint16_t phy_crc16(const uint8_t *p, size_t n);
void     phy_rrc_taps(float *h);

/* Build one complete frame into out (>= PHY_MAX_FRAME bytes); returns its length. */
size_t phy_build_frame(uint8_t *out, int type, uint16_t seq, const uint8_t *payload, uint16_t len);

/* ---- modulator: one symbol in, PHY_SPS complex int16 samples out ----
 * Lookup-table pulse shaping: QPSK I and Q are each a +-A sequence, so the RRC
 * output of polyphase branch k is a function of the last PHY_NPH sign bits only.
 * Those bits are kept in a shift register and split into 8-bit groups; each group
 * indexes a precomputed table of partial sums. */
#define PHY_LUT_GROUPS ((PHY_NPH + 7) / 8)
typedef struct {
    int32_t  lut[PHY_SPS][PHY_LUT_GROUPS][256];
    uint32_t hi, hq;          /* sign-bit histories, bit j = symbol j back (1 = negative) */
    float    scale;
    long     clipped;
} phy_mod;
void phy_mod_init(phy_mod *m, float scale);
void phy_mod_symbol(phy_mod *m, int sym, int16_t *iq_out /* 2*PHY_SPS */);
/* Modulate whole bytes: 4 symbols per byte, MSB first; writes 8*PHY_SPS int16 per byte. */
void phy_mod_bytes(phy_mod *m, const uint8_t *b, size_t n, int16_t *iq_out);

/* ---- demodulator: int16 I/Q in, hard symbols (0..3) out ---- */
typedef struct {
    float hr[PHY_NTAPS];
    float bi[2 * PHY_NTAPS], bq[2 * PHY_NTAPS];
    int   pos, cnt;
    float mf_prev2_i, mf_prev2_q, mf_prev_i, mf_prev_q, prev_i, prev_q;
    float mu, pwr, nco_c, nco_s, fr;
} phy_demod;
void phy_demod_init(phy_demod *d);
int  phy_demod_process(phy_demod *d, const int16_t *iq, int nsamp, uint8_t *sym_out, int max_sym);

/* ---- deframer: symbols in, frames out through a callback ---- */
typedef void (*phy_frame_cb)(void *user, int type, uint16_t seq, const uint8_t *payload, uint16_t len);
typedef struct {
    uint64_t reg[4];        /* last 32 symbols under each rotation hypothesis */
    int      state;         /* 0 search, 1 header, 2 payload */
    int      rot;
    uint8_t  buf[PHY_HDR_BYTES + PHY_MAX_PAYLOAD + 4];
    int      nbytes, need, nsym_in_byte;
    uint8_t  cur;
    uint16_t lfsr;
    int      type; uint16_t seq, len;
    long     syncs, frames_ok, idle_ok, hdr_bad, pay_bad;
} phy_deframer;
void phy_deframer_init(phy_deframer *f);
void phy_deframer_feed(phy_deframer *f, const uint8_t *sym, int n, phy_frame_cb cb, void *user);

#endif
