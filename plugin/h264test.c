// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of h264.h, with address and undefined-behaviour sanitizers.
#include "h264.h"
#include <stdio.h>
#include <stdlib.h>
static int bad;
#define CHECK(c) do {if (!(c)) {fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c); ++bad;}} while (0)
struct wr {uint8_t b[256]; size_t at;};
static void put(struct wr *w, unsigned v, unsigned n) {while (n--) {if (v >> n & 1) w->b[w->at >> 3] |= (uint8_t)(0x80u >> (w->at & 7)); ++w->at;}}
static void ue(struct wr *w, unsigned v) {unsigned n = 0; for (unsigned x = v + 1; x > 1; x >>= 1) ++n; put(w, 0, n); put(w, v + 1, n + 1);}
static size_t sps(uint8_t *out, unsigned profile, unsigned chroma, unsigned depth, unsigned frame_only, unsigned w, unsigned h) {
    struct wr b = {0};
    put(&b, 0x67, 8); put(&b, profile, 8); put(&b, 0, 8); put(&b, 40, 8); ue(&b, 0);
    if (profile >= 100) {ue(&b, chroma); ue(&b, depth - 8); ue(&b, depth - 8); put(&b, 0, 1); put(&b, 0, 1);}
    ue(&b, 0); ue(&b, 0); ue(&b, 2); ue(&b, 4); put(&b, 0, 1); ue(&b, w - 1); ue(&b, h - 1); put(&b, frame_only, 1); put(&b, 1, 8);
    memcpy(out, b.b, (b.at + 7) / 8); return (b.at + 7) / 8;
}
int main(void) {
    uint8_t s[64]; struct h264_sps r; size_t n;
    n = sps(s, 100, 1, 8, 1, 120, 68); CHECK(!h264_read_sps(s, n, &r) && r.mb_w == 120 && r.mb_h == 68 && r.refs == 4 && r.level == 40 && h264_supported(&r));
    n = sps(s, 66, 1, 8, 1, 80, 45); CHECK(!h264_read_sps(s, n, &r) && h264_supported(&r));
    n = sps(s, 110, 1, 10, 1, 120, 68); CHECK(!h264_read_sps(s, n, &r) && r.depth_y == 10 && !h264_supported(&r));
    n = sps(s, 100, 1, 8, 0, 120, 34); CHECK(!h264_read_sps(s, n, &r) && r.mb_h == 68 && !h264_supported(&r));     // interlaced
    n = sps(s, 100, 2, 8, 1, 120, 68); CHECK(!h264_read_sps(s, n, &r) && !h264_supported(&r));
    n = sps(s, 100, 1, 8, 1, 300, 68); CHECK(!h264_read_sps(s, n, &r) && !h264_supported(&r));
    const uint8_t sets[] = {0, 0, 0, 1, 0x67, 9}, in[] = {0, 0, 0, 2, 9, 0x10, 0, 0, 0, 3, 0x65, 1, 2, 0, 0, 0, 1, 0x65}, two[] = {0, 2, 0x41, 7};
    const uint8_t want[] = {0, 0, 0, 1, 9, 0x10, 0, 0, 0, 1, 0x67, 9, 0, 0, 0, 1, 0x65, 1, 2, 0, 0, 0, 1, 0x65};
    uint8_t out[64];
    CHECK(h264_annexb(in, sizeof in, 4, sets, sizeof sets, 0, out, sizeof out) == sizeof want && !memcmp(out, want, sizeof want));
    CHECK(h264_annexb(two, 4, 2, sets, sizeof sets, 0, out, sizeof out) == 6 && h264_annexb(two, 4, 2, sets, sizeof sets, 1, out, sizeof out) == 12);
    CHECK(!h264_annexb(in, sizeof in - 1, 4, sets, sizeof sets, 0, out, sizeof out) && !h264_annexb(in, 3, 4, sets, 6, 0, out, sizeof out) && !h264_annexb(in, sizeof in, 3, sets, 6, 0, out, 64));
    for (size_t room = 0; room < sizeof want; ++room) {uint8_t *o = malloc(room + 1); CHECK(!h264_annexb(in, sizeof in, 4, sets, sizeof sets, 0, o, room)); free(o);}
    srand(1);
    for (int i = 0; i < 300000; ++i) {
        const size_t k = 1 + (size_t)rand() % 48, room = (size_t)rand() % 80; uint8_t *a = malloc(k), *o = malloc(room + 1);
        for (size_t j = 0; j < k; ++j) a[j] = (uint8_t)(rand() % 3 ? rand() % 4 : rand());
        CHECK(h264_annexb(a, k, 1u << rand() % 3, sets, sizeof sets, rand() & 1, o, room) <= room);
        a[0] = 0x67; h264_read_sps(a, k, &r); free(a); free(o);
    }
    printf(bad ? "%d failure(s)\n" : "h264test: all passed\n", bad); return bad != 0;
}
