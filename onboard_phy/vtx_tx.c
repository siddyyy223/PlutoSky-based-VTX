/*
 * vtx_tx.c - on-board VTX transmitter for the PlutoSky (runs on the board's ARM).
 *
 *   KV260 --RTP/UDP multicast--> [UDP thread] -> queue -> [modem] -> libiio local: -> AD9363 TX
 *
 * Every received datagram (an RTP packet; the codec does not matter) becomes one radio
 * frame (see phy.h). When no datagram is waiting, idle frames keep the carrier and the
 * receiver's loops locked. The DAC paces everything: iio_buffer_push() blocks.
 *
 * Usage (on the board):
 *   vtx_tx [--uri local:] [--freq 2.42e9] [--rate 2.5e6] [--att 30]
 *          [--group 239.255.12.34] [--port 5000] [--ifaddr 0.0.0.0]
 *          [--test PPS]            built-in test datagrams instead of / as well as UDP
 *          [--no-udp]              do not open the UDP input (test generator only)
 * Offline (no radio, any machine):
 *   vtx_tx --file out.iq --nsym N --test 0 --no-udp     writes int16 I/Q to a file
 *
 * Safety (devkit rules): attenuation is set only after the TX buffer exists and is
 * read back; on exit (Ctrl-C, SIGTERM, error) attenuation goes to 89.75 dB and the TX
 * LO is powered down. SIGKILL cannot be caught: then run mute_tx.sh.
 */
#define _GNU_SOURCE
#include "phy.h"
#include "vtx_test.h"
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifndef NO_IIO
#include <iio.h>
#endif

/* ---------------- options ---------------- */
static const char *o_uri = "local:", *o_group = "239.255.12.34", *o_ifaddr = "0.0.0.0", *o_file = NULL;
static double o_freq = 2.42e9, o_rate = 2.5e6, o_att = 30.0, o_test_pps = -1;
static int o_port = 5000, o_no_udp = 0, o_bufsamp = 65536, o_kbufs = 4;
static long o_nsym_file = 2000000;
static float o_scale = 16384.f * 1.2f;   /* DAC int16 full scale 32767; RRC peak ~1.3x */

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

/* ---------------- datagram queue ---------------- */
#define QCAP 512
typedef struct { uint16_t len; uint8_t data[PHY_MAX_PAYLOAD]; } slot_t;
static slot_t *g_q;
static int g_qhead = 0, g_qtail = 0, g_qn = 0;
static pthread_mutex_t g_qlock = PTHREAD_MUTEX_INITIALIZER;
static long g_rx_dgrams = 0, g_rx_bytes = 0, g_dropped = 0, g_too_big = 0;

static void q_put(const uint8_t *d, int len) {
    if (len > PHY_MAX_PAYLOAD) { __sync_fetch_and_add(&g_too_big, 1); return; }
    pthread_mutex_lock(&g_qlock);
    if (g_qn == QCAP) { g_dropped++; pthread_mutex_unlock(&g_qlock); return; }   /* keep order: drop newest */
    g_q[g_qtail].len = (uint16_t)len; memcpy(g_q[g_qtail].data, d, len);
    g_qtail = (g_qtail + 1) % QCAP; g_qn++; g_rx_dgrams++; g_rx_bytes += len;
    pthread_mutex_unlock(&g_qlock);
}
static int q_get(uint8_t *d) {   /* returns length, or -1 if empty */
    int len = -1;
    pthread_mutex_lock(&g_qlock);
    if (g_qn) { len = g_q[g_qhead].len; memcpy(d, g_q[g_qhead].data, len); g_qhead = (g_qhead + 1) % QCAP; g_qn--; }
    pthread_mutex_unlock(&g_qlock);
    return len;
}

/* ---------------- inputs ---------------- */
static void *udp_thread(void *arg) {
    (void)arg;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    int one = 1, rcv = 4 << 20;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET; a.sin_port = htons(o_port); a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) { perror("vtx_tx: bind"); g_stop = 1; return NULL; }
    struct ip_mreq mr;
    mr.imr_multiaddr.s_addr = inet_addr(o_group);
    mr.imr_interface.s_addr = inet_addr(o_ifaddr);
    if (IN_MULTICAST(ntohl(mr.imr_multiaddr.s_addr)) &&
        setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr) < 0) {
        perror("vtx_tx: IP_ADD_MEMBERSHIP"); g_stop = 1; return NULL;
    }
    struct timeval tv = {0, 200000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    fprintf(stderr, "vtx_tx: listening on %s:%d (interface %s)\n", o_group, o_port, o_ifaddr);
    uint8_t buf[65536];
    while (!g_stop) {
        ssize_t n = recv(fd, buf, sizeof buf, 0);
        if (n > 0) q_put(buf, (int)n);
    }
    close(fd);
    return NULL;
}

/* deterministic test datagrams (vtx_test.h): length and content follow from the sequence number */
static void *test_thread(void *arg) {
    (void)arg;
    uint8_t buf[PHY_MAX_PAYLOAD]; uint32_t seq = 0;
    double t = now(), dt = 1.0 / o_test_pps;
    while (!g_stop) {
        uint16_t len = vtx_test_len(seq); vtx_test_fill(seq, buf, len); q_put(buf, len); seq++;
        t += dt; double w = t - now();
        if (w > 0) { struct timespec ts = {(time_t)w, (long)((w - (time_t)w) * 1e9)}; nanosleep(&ts, NULL); }
    }
    return NULL;
}

/* ---------------- sample generator: frames -> symbols -> samples ---------------- */
static phy_mod g_mod;
static uint8_t g_frame[PHY_MAX_FRAME];
static size_t g_flen = 0, g_fpos = 0;
static uint16_t g_seq = 0;
static long g_frames_data = 0, g_frames_idle = 0, g_bytes_sent = 0;
static uint32_t g_file_seq = 0;

static void next_frame(void) {
    uint8_t pl[PHY_MAX_PAYLOAD]; int len;
    if (o_file && o_test_pps == 0) {                 /* offline: test data, idle every 5th frame */
        if (g_file_seq % 5 == 4) len = -1;
        else { len = vtx_test_len(g_file_seq); vtx_test_fill(g_file_seq, pl, (uint16_t)len); }
        g_file_seq++;
    } else {
        len = q_get(pl);
    }
    if (len >= 0) { g_flen = phy_build_frame(g_frame, PHY_FT_DATA, g_seq++, pl, (uint16_t)len); g_frames_data++; g_bytes_sent += len; }
    else          { g_flen = phy_build_frame(g_frame, PHY_FT_IDLE, 0, NULL, 0); g_frames_idle++; }
    g_fpos = 0;
}
/* fill nsamp complex samples (nsamp multiple of 4*PHY_SPS) */
static void fill_samples(int16_t *iq, int nsamp) {
    int per_byte = 4 * PHY_SPS;
    for (int s = 0; s < nsamp; s += per_byte) {
        if (g_fpos >= g_flen) next_frame();
        phy_mod_bytes(&g_mod, &g_frame[g_fpos++], 1, iq + 2 * s);
    }
}

/* ---------------- radio ---------------- */
#ifndef NO_IIO
static struct iio_context *g_ctx;
static struct iio_channel *g_txlo, *g_txch;
static void radio_mute(void) {
    if (g_txch) iio_channel_attr_write_double(g_txch, "hardwaregain", -89.75);
    if (g_txlo) iio_channel_attr_write_bool(g_txlo, "powerdown", true);
}
static int run_radio(void) {
    g_ctx = strcmp(o_uri, "local:") ? iio_create_context_from_uri(o_uri) : iio_create_local_context();
    if (!g_ctx) { fprintf(stderr, "vtx_tx: cannot open IIO context %s\n", o_uri); return 1; }
    struct iio_device *phy = iio_context_find_device(g_ctx, "ad9361-phy");
    struct iio_device *dac = iio_context_find_device(g_ctx, "cf-ad9361-dds-core-lpc");
    if (!phy || !dac) { fprintf(stderr, "vtx_tx: ad9361-phy / cf-ad9361-dds-core-lpc not found\n"); return 1; }
    g_txlo = iio_device_find_channel(phy, "altvoltage1", true);
    g_txch = iio_device_find_channel(phy, "voltage0", true);
    double fs = o_rate * PHY_SPS;
    if (fs < 2.084e6) fprintf(stderr, "vtx_tx: WARNING sample rate %.0f below 2.084 MS/s needs the AD936x FIR; use --rate >= 1.042e6\n", fs);
    iio_channel_attr_write_double(g_txch, "hardwaregain", -89.75);          /* stay muted while configuring */
    iio_channel_attr_write_longlong(g_txch, "sampling_frequency", (long long)fs);
    iio_channel_attr_write_longlong(g_txch, "rf_bandwidth", (long long)(o_rate * 1.35 > 200e3 ? o_rate * 1.35 : 200e3));
    iio_channel_attr_write_longlong(g_txlo, "frequency", (long long)o_freq);
    iio_channel_attr_write_bool(g_txlo, "powerdown", false);
    struct iio_channel *ci = iio_device_find_channel(dac, "voltage0", true), *cq = iio_device_find_channel(dac, "voltage1", true);
    iio_channel_enable(ci); iio_channel_enable(cq);
    if (iio_device_set_kernel_buffers_count(dac, (unsigned)o_kbufs) < 0)
        fprintf(stderr, "vtx_tx: could not set %d kernel buffers\n", o_kbufs);
    struct iio_buffer *buf = iio_device_create_buffer(dac, o_bufsamp, false);
    if (!buf) { fprintf(stderr, "vtx_tx: cannot create TX buffer (%s)\n", strerror(errno)); radio_mute(); return 1; }
    /* prime one buffer, then set the requested attenuation and read it back */
    fill_samples((int16_t *)iio_buffer_start(buf), o_bufsamp);
    iio_buffer_push(buf);
    iio_channel_attr_write_double(g_txch, "hardwaregain", -o_att);
    double got = 0; iio_channel_attr_read_double(g_txch, "hardwaregain", &got);
    long long fs_got = 0; iio_channel_attr_read_longlong(g_txch, "sampling_frequency", &fs_got);
    fprintf(stderr, "vtx_tx: TX %.4f GHz, %.3f Msym/s (%.3f MS/s set, %.3f MS/s read back), attenuation %.2f dB (read back %.2f), buffers %d x %d samples\n",
            o_freq / 1e9, o_rate / 1e6, fs / 1e6, fs_got / 1e6, o_att, -got, o_kbufs, o_bufsamp);
    if (fabs(got + o_att) > 0.5) { fprintf(stderr, "vtx_tx: attenuation read-back mismatch, stopping\n"); g_stop = 1; }
    double t0 = now(), tp = t0; long pushed = 1, last_data = 0, last_bytes = 0;
    double fill_s = 0, push_s = 0; long nloops = 0;
    while (!g_stop) {
        double ta = now();
        fill_samples((int16_t *)iio_buffer_start(buf), o_bufsamp);
        double tb = now();
        ssize_t r = iio_buffer_push(buf);
        double tc = now();
        if (r < 0) { fprintf(stderr, "vtx_tx: push failed (%zd)\n", r); break; }
        pushed++; fill_s += tb - ta; push_s += tc - tb; nloops++;
        double t = tc;
        if (t - tp >= 2.0) {
            fprintf(stdout, "[vtx_tx] in %ld dgram (%.2f Mbit/s) | sent data %ld (+%ld) idle %ld | %.2f Mbit/s payload | queue %d | dropped %ld | clipped %ld"
                            " | per buffer: fill %.1f ms push %.1f ms airtime %.1f ms\n",
                    g_rx_dgrams, g_rx_bytes * 8 / (t - t0) / 1e6, g_frames_data, g_frames_data - last_data, g_frames_idle,
                    (g_bytes_sent - last_bytes) * 8 / (t - tp) / 1e6, g_qn, g_dropped, g_mod.clipped,
                    1e3 * fill_s / nloops, 1e3 * push_s / nloops, 1e3 * o_bufsamp / fs);
            fflush(stdout);
            last_data = g_frames_data; last_bytes = g_bytes_sent; tp = t; fill_s = push_s = 0; nloops = 0;
        }
    }
    radio_mute();
    iio_buffer_destroy(buf);
    double a = 0; iio_channel_attr_read_double(g_txch, "hardwaregain", &a);
    fprintf(stderr, "vtx_tx: stopped; TX muted (attenuation %.2f dB, LO powered down)\n", -a);
    iio_context_destroy(g_ctx);
    return 0;
}
#endif

static int run_file(void) {
    FILE *f = fopen(o_file, "wb");
    if (!f) { perror(o_file); return 1; }
    int16_t *iq = malloc(sizeof(int16_t) * 2 * o_bufsamp);
    long total = o_nsym_file * PHY_SPS;
    for (long done = 0; done < total; done += o_bufsamp) {
        fill_samples(iq, o_bufsamp);
        fwrite(iq, sizeof(int16_t) * 2, o_bufsamp, f);
    }
    fclose(f); free(iq);
    fprintf(stderr, "vtx_tx: wrote %ld samples to %s: %ld data frames, %ld idle, %ld payload bytes, %ld clipped samples\n",
            total, o_file, g_frames_data, g_frames_idle, g_bytes_sent, g_mod.clipped);
    return 0;
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--uri") && v) { o_uri = v; i++; }
        else if (!strcmp(a, "--freq") && v) { o_freq = atof(v); i++; }
        else if (!strcmp(a, "--rate") && v) { o_rate = atof(v); i++; }
        else if (!strcmp(a, "--att") && v) { o_att = atof(v); i++; }
        else if (!strcmp(a, "--group") && v) { o_group = v; i++; }
        else if (!strcmp(a, "--port") && v) { o_port = atoi(v); i++; }
        else if (!strcmp(a, "--ifaddr") && v) { o_ifaddr = v; i++; }
        else if (!strcmp(a, "--test") && v) { o_test_pps = atof(v); i++; }
        else if (!strcmp(a, "--no-udp")) { o_no_udp = 1; }
        else if (!strcmp(a, "--file") && v) { o_file = v; i++; }
        else if (!strcmp(a, "--nsym") && v) { o_nsym_file = atol(v); i++; }
        else if (!strcmp(a, "--scale") && v) { o_scale = (float)atof(v); i++; }
        else if (!strcmp(a, "--bufsamp") && v) { o_bufsamp = atoi(v) & ~7; i++; }
        else if (!strcmp(a, "--kbufs") && v) { o_kbufs = atoi(v); i++; }
        else { fprintf(stderr, "unknown option %s (see the comment at the top of vtx_tx.c)\n", a); return 2; }
    }
    if (o_att < 0 || o_att > 89.75) { fprintf(stderr, "--att must be 0..89.75 dB\n"); return 2; }
    g_q = calloc(QCAP, sizeof(slot_t));
    phy_mod_init(&g_mod, o_scale);
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig); signal(SIGHUP, on_sig);
    pthread_t tu, tt;
    if (!o_file && !o_no_udp) pthread_create(&tu, NULL, udp_thread, NULL);
    if (!o_file && o_test_pps > 0) pthread_create(&tt, NULL, test_thread, NULL);
    int rc;
    if (o_file) rc = run_file();
#ifndef NO_IIO
    else rc = run_radio();
#else
    else { fprintf(stderr, "built without libiio: use --file\n"); rc = 2; }
#endif
    g_stop = 1;
    if (!o_file && !o_no_udp) pthread_join(tu, NULL);
    if (!o_file && o_test_pps > 0) pthread_join(tt, NULL);
    return rc;
}
