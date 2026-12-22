/*
 * Wire format for the ELRS Joy mod's tg_stream (socket run/guerradr_elrs_joy/stream.sock):
 * fixed 84-byte little-endian records, one per snapshot publication.
 *
 *   offset  size  field
 *   0       4     magic 'E' 'L' 'R' 'J'
 *   4       1     version = 1
 *   5       1     flags: bit 0 = link_ok (1), other bits 0
 *   6       2     reserved = 0
 *   8       4     seq (uint32 LE)          rc_snapshot_t.seq
 *   12      8     stamp_us (uint64 LE)     CLOCK_MONOTONIC receive timestamp
 *   20      64    ch[16] (float32 LE)      normalized channels
 *   total   84
 *
 * A consumer reads 84-byte records in order: the first record on connect is the latest snapshot,
 * then one per change (new frame or failsafe transition). A record with link_ok 0 carries zeroed
 * channels. Decisions on endian are intentional so the device (AArch64 LE) and PC consumers agree.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef JOY_WIRE_H
#define JOY_WIRE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "elrs_joy.h"

#ifdef __cplusplus
extern "C" {
#endif

#define JOY_WIRE_VERSION  1u
#define JOY_WIRE_BYTES    84u
#define JOY_WIRE_FLAG_LINK 0x01u

static inline void joy_wire_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}
static inline void joy_wire_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}
static inline void joy_wire_u64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (8 * i)) & 0xffu);
}
static inline uint16_t joy_wire_get16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static inline uint32_t joy_wire_get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t joy_wire_get64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static inline void joy_wire_encode(uint8_t out[JOY_WIRE_BYTES], const rc_snapshot_t *s) {
    memset(out, 0, JOY_WIRE_BYTES);
    out[0] = 'E'; out[1] = 'L'; out[2] = 'R'; out[3] = 'J';
    out[4] = (uint8_t)JOY_WIRE_VERSION;
    out[5] = s->link_ok ? (uint8_t)JOY_WIRE_FLAG_LINK : 0u;
    joy_wire_u32(out + 8, s->seq);
    joy_wire_u64(out + 12, s->stamp_us);
    for (int i = 0; i < 16; i++) {
        uint32_t bits = 0;
        memcpy(&bits, &s->ch[i], sizeof bits);
        joy_wire_u32(out + 20 + 4 * i, bits);
    }
}

static inline bool joy_wire_decode(const uint8_t in[JOY_WIRE_BYTES], rc_snapshot_t *s) {
    if (!in || !s) return false;
    if (in[0] != 'E' || in[1] != 'L' || in[2] != 'R' || in[3] != 'J') return false;
    if (in[4] != (uint8_t)JOY_WIRE_VERSION) return false;
    memset(s, 0, sizeof *s);
    s->link_ok = (in[5] & JOY_WIRE_FLAG_LINK) != 0;
    s->seq = joy_wire_get32(in + 8);
    s->stamp_us = joy_wire_get64(in + 12);
    for (int i = 0; i < 16; i++) {
        uint32_t bits = joy_wire_get32(in + 20 + 4 * i);
        memcpy(&s->ch[i], &bits, sizeof bits);
    }
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* JOY_WIRE_H */
