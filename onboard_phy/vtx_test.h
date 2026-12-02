/* vtx_test.h - deterministic test datagrams shared by vtx_tx (generator) and the
 * receivers (checker): length and every byte follow from the sequence number. */
#ifndef VTX_TEST_H
#define VTX_TEST_H
#include <stdint.h>
static inline uint16_t vtx_test_len(uint32_t seq) { return (uint16_t)(200 + (seq * 37u) % 1201u); }
static inline void vtx_test_fill(uint32_t seq, uint8_t *p, uint16_t len) {
    for (int i = 0; i < len; i++) p[i] = (uint8_t)(seq * 31u + (uint32_t)i * 7u + (uint32_t)(i >> 8));
    p[0] = (uint8_t)(seq >> 8); p[1] = (uint8_t)seq;
}
#endif
