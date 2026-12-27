// SPDX-License-Identifier: BSD-2-Clause-Patent
// H.264 for the plug-in: what a stream's parameter sets promise, and length-prefixed samples to Annex B. Never reads or writes outside the
// given sizes (tests: h264test.c).
#ifndef PIPA_H264_H
#define PIPA_H264_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct h264_sps {unsigned profile, level, chroma, depth_y, depth_c, frame_only, refs, mb_w, mb_h;};
struct h264_bits {const uint8_t *p; size_t n, at; int bad;};              // at: in bits, of data without emulation bytes
static inline unsigned h264_u(struct h264_bits *b, unsigned count) {
    unsigned v = 0;
    while (count--) {
        if (b->at >= b->n * 8) {b->bad = 1; return 0;}
        v = v << 1 | (b->p[b->at >> 3] >> (7 - (b->at & 7)) & 1u);
        ++b->at;
    }
    return v;
}
static inline unsigned h264_ue(struct h264_bits *b) {
    unsigned zeros = 0;
    while (!b->bad && !h264_u(b, 1)) if (++zeros > 31) {b->bad = 1; return 0;}
    return b->bad ? 0 : (1u << zeros) - 1u + h264_u(b, zeros);
}
static inline int h264_se(struct h264_bits *b) {const unsigned k = h264_ue(b); return k & 1u ? (int)(k / 2u + 1u) : -(int)(k / 2u);}
// nal: one unit with its header byte. 0: read.
static inline int h264_read_sps(const uint8_t *nal, size_t n, struct h264_sps *s) {
    uint8_t raw[512];
    size_t m = 0;
    if (n < 4 || (nal[0] & 31u) != 7u) return -1;
    for (size_t i = 1, zeros = 0; i < n && m < sizeof raw; ++i) {
        if (zeros >= 2 && nal[i] == 3) {zeros = 0; continue;}
        zeros = nal[i] ? 0 : zeros + 1;
        raw[m++] = nal[i];
    }
    struct h264_bits b = {raw, m, 0, 0};
    memset(s, 0, sizeof *s);
    s->profile = h264_u(&b, 8); h264_u(&b, 8); s->level = h264_u(&b, 8); h264_ue(&b);
    s->chroma = 1; s->depth_y = s->depth_c = 8;
    switch (s->profile) {
    case 100: case 110: case 122: case 244: case 44: case 83: case 86: case 118: case 128: case 138: case 139: case 134: case 135:
        s->chroma = h264_ue(&b);
        if (s->chroma == 3) h264_u(&b, 1);
        s->depth_y = 8 + h264_ue(&b); s->depth_c = 8 + h264_ue(&b); h264_u(&b, 1);
        if (h264_u(&b, 1))
            for (unsigned i = 0; i < (s->chroma == 3 ? 12u : 8u) && !b.bad; ++i)
                if (h264_u(&b, 1))
                    for (int j = 0, last = 8, next = 8; j < (i < 6 ? 16 : 64) && !b.bad; ++j) {
                        if (next) next = (last + h264_se(&b) + 256) & 255;
                        if (next) last = next;
                    }
    }
    h264_ue(&b);
    const unsigned order = h264_ue(&b);
    if (!order) h264_ue(&b);
    else if (order == 1) {
        h264_u(&b, 1); h264_se(&b); h264_se(&b);
        for (unsigned i = h264_ue(&b); i && !b.bad; --i) h264_se(&b);
    }
    s->refs = h264_ue(&b); h264_u(&b, 1);
    s->mb_w = h264_ue(&b) + 1u; s->mb_h = h264_ue(&b) + 1u;
    s->frame_only = h264_u(&b, 1);
    if (!s->frame_only) s->mb_h *= 2u;
    return b.bad ? -1 : 0;
}
// What the video chip's driver takes: 8 bit 4:2:0, no interlacing, Baseline, Main or High.
static inline int h264_supported(const struct h264_sps *s) {
    return (s->profile == 66 || s->profile == 77 || s->profile == 100) && s->chroma == 1 && s->depth_y == 8 && s->depth_c == 8 && s->frame_only &&
        s->mb_w >= 6 && s->mb_h >= 6 && s->mb_w <= 256 && s->mb_h <= 144 && s->refs <= 16;
}
// One sample to Annex B. sets/sets_n (Annex B already) go in before its first unit that is not an access unit delimiter, if the sample has an
// IDR picture or force is set. The size written; 0: not a sample or it does not fit.
static inline size_t h264_annexb(const uint8_t *in, size_t n, unsigned length_bytes, const uint8_t *sets, size_t sets_n, int force, uint8_t *out, size_t room) {
    size_t o = 0;
    int with = force;
    if (length_bytes < 1 || length_bytes > 4 || length_bytes == 3) return 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (size_t at = 0; at < n;) {
            size_t len = 0;
            if (n - at < length_bytes) return 0;
            for (unsigned i = 0; i < length_bytes; ++i) len = len << 8 | in[at + i];
            at += length_bytes;
            if (len > n - at) return 0;
            if (len) {
                const unsigned type = in[at] & 31u;
                if (!pass) {if (type == 5) with = 1;}
                else {
                    if (with && type != 9) {
                        if (sets_n > room - o) return 0;
                        memcpy(out + o, sets, sets_n); o += sets_n; with = 0;
                    }
                    if (room - o < 4 || len > room - o - 4) return 0;
                    memcpy(out + o, "\0\0\0\1", 4); memcpy(out + o + 4, in + at, len); o += len + 4;
                }
            }
            at += len;
        }
    }
    return o;
}
#endif
