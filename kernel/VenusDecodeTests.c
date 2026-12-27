// SPDX-License-Identifier: GPL-2.0-only
// Host tests for VenusDecode.h: a simulated codec that checks every command and answers as the real one should.
// cc -std=c11 -fsanitize=address,undefined -Wall -Wextra -Werror VenusDecodeTests.c
#include <stdio.h>
#include <stdlib.h>
#include "VenusDecode.h"

static int failures;
#define CHECK(c) do {if (!(c)) {fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c); ++failures;}} while (0)

struct sim {
    struct venus_dec *d;
    uint32_t q[4096][40]; unsigned qw[4096], head, tail;        // messages on their way
    uint32_t next_da; unsigned allocs, sent, last_type;
    int fail_alloc, fail_send;
    int init, loaded, started, configured, continued, ended, work;
    uint32_t props[64]; unsigned nprops;
    unsigned refs[64], nrefs, outs[64], nouts, frames, held;
    uint32_t ref_da[64];
    uint32_t seq[40]; unsigned seq_words;
    int hold_refs;
};
static void post(struct sim *s, const uint32_t *w, unsigned n) {
    memcpy(s->q[s->tail % 4096u], w, n * 4u); s->q[s->tail % 4096u][0] = n * 4u; s->qw[s->tail++ % 4096u] = n;
}
static void answer(struct sim *s, uint32_t type, uint32_t error) {const uint32_t w[5] = {0, type, s->d->id, error, 0}; post(s, w, 5);}
static void fill_done(struct sim *s, uint32_t stream, uint32_t tag, uint32_t da, uint64_t ts, uint32_t flags, uint32_t bytes) {
    uint32_t w[25] = {0, HFI_MSG_SESSION_FILL_BUFFER, s->d->id, stream};
    w[6] = (uint32_t)(ts >> 32); w[7] = (uint32_t)ts; w[8] = flags; w[13] = bytes; w[21] = tag; w[23] = da;
    post(s, w, 25);
}
static int sim_alloc(void *c, uint32_t bytes, int cached, struct venus_dec_mem *m) {
    struct sim *s = c; (void)cached;
    if (s->fail_alloc && (int)s->allocs + 1 == s->fail_alloc) return -1;
    ++s->allocs; m->da = s->next_da; m->bytes = bytes; s->next_da += venus_align_up(bytes, 16384u);
    CHECK(bytes && !(bytes & 255u));
    return 0;
}
static int sim_send(void *c, const void *pkt) {
    struct sim *s = c; const uint32_t *p = pkt;
    ++s->sent; s->last_type = p[1];
    if (s->fail_send && (int)s->sent == s->fail_send) return -28;
    CHECK(!(p[0] & 3u) && p[0] >= 12u && p[2] == s->d->id);
    switch (p[1]) {
    case HFI_CMD_SYS_SESSION_INIT: CHECK(p[0] == 20u && p[3] == 2u && p[4] == 2u); s->init = 1; answer(s, HFI_MSG_SYS_SESSION_INIT, 0); break;
    case HFI_CMD_SESSION_SET_PROPERTY: CHECK(s->init && p[3] == 1u); if (s->nprops < 64u) s->props[s->nprops++] = p[4];
        if (p[4] == HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL) CHECK(p[0] == 32u);
        if (p[4] == 0x201002u) CHECK(p[0] == 60u && p[5] == 3u && p[6] == 2u);
        break;
    case HFI_CMD_SESSION_SET_BUFFERS: CHECK(p[0] == 36u && p[4] == p[6] && p[7] == 1u && p[8]); ++s->work; break;
    case HFI_CMD_SESSION_RELEASE_BUFFERS: CHECK(p[0] == 36u && p[7] == 1u && p[8]); --s->work; answer(s, HFI_MSG_SESSION_RELEASE_BUFFERS, 0); break;
    case HFI_CMD_SESSION_LOAD_RESOURCES: CHECK(s->work == 3); s->loaded = 1; answer(s, HFI_MSG_SESSION_LOAD_RESOURCES, 0); break;
    case HFI_CMD_SESSION_START: CHECK(s->loaded); s->started = 1; answer(s, HFI_MSG_SESSION_START, 0); break;
    case HFI_CMD_SESSION_EMPTY_BUFFER: {
        CHECK(s->started && p[0] == 60u);
        const uint64_t ts = (uint64_t)p[3] << 32 | p[4];
        if (!s->continued) post(s, s->seq, s->seq_words);
        if (p[5] & 1u) {CHECK(p[10] == 0u && p[12] == 0u); if (s->nouts) {const unsigned t = s->outs[--s->nouts]; fill_done(s, 1, t, 0, 0, 1u, 0);}}
        else {
            CHECK(p[10] && p[12]);
            if (s->continued && s->nrefs && s->nouts) {
                const unsigned r = s->refs[0], o = s->outs[0];
                memmove(s->refs, s->refs + 1, --s->nrefs * sizeof *s->refs); memmove(s->outs, s->outs + 1, --s->nouts * sizeof *s->outs);
                fill_done(s, 0, r, s->ref_da[r - VENUS_DEC_REF_TAG], ts, s->hold_refs ? 0x210u : 0x10u, 1000);
                fill_done(s, 1, o, 0, ts, 0x10u, 1000); ++s->frames;
                if (s->hold_refs) {const uint32_t w[9] = {0, HFI_MSG_EVENT_NOTIFY, s->d->id, 0x1000006u, 0, 0, s->ref_da[r - VENUS_DEC_REF_TAG], 0, r}; post(s, w, 9);}
            }
        }
        const uint32_t w[8] = {0, HFI_MSG_SESSION_EMPTY_BUFFER, s->d->id, 0, 0, 0, p[11], p[12]}; post(s, w, 8); break;}
    case HFI_CMD_SESSION_CONTINUE: CHECK(s->work == 3); s->continued = 1; break;
    case HFI_CMD_SESSION_FILL_BUFFER:
        CHECK(s->continued && p[0] == 44u && p[8]);
        if (p[3] == 0u) {CHECK(p[7] >= VENUS_DEC_REF_TAG && p[5] == s->d->ubwc_bytes); for (unsigned i = 0; i < s->nrefs; ++i) CHECK(s->refs[i] != p[7]); s->ref_da[p[7] - VENUS_DEC_REF_TAG] = p[8]; s->refs[s->nrefs++] = p[7];}
        else {CHECK(p[3] == 1u && p[7] < VENUS_DEC_OUTPUTS && p[5] == s->d->linear_bytes); for (unsigned i = 0; i < s->nouts; ++i) CHECK(s->outs[i] != p[7]); s->outs[s->nouts++] = p[7];}
        break;
    case HFI_CMD_SESSION_STOP: s->started = 0; answer(s, HFI_MSG_SESSION_STOP, 0); break;
    case HFI_CMD_SESSION_RELEASE_RESOURCES: answer(s, HFI_MSG_SESSION_RELEASE_RESOURCES, 0); break;
    case HFI_CMD_SYS_SESSION_END: s->ended = 1; answer(s, HFI_MSG_SYS_SESSION_END, 0); break;
    default: CHECK(!"unknown command");
    }
    return 0;
}
static void pump(struct sim *s) {while (s->head != s->tail) {uint32_t *q = malloc(s->qw[s->head % 4096u] * 4u); const unsigned n = s->qw[s->head % 4096u]; memcpy(q, s->q[s->head++ % 4096u], n * 4u); venus_dec_message(s->d, q, n); free(q);}}
static struct sim *start(struct venus_dec *d, uint32_t w, uint32_t h, uint32_t sw, uint32_t sh) {
    struct sim *s = calloc(1, sizeof *s);
    s->d = d; s->next_da = 0x40000000u;
    // size, bit depth, progressive, crop, frame counts
    const uint32_t seq[] = {0, HFI_MSG_EVENT_NOTIFY, 0x101u, 0x1000003u, HFI_EVENT_SEQ_CHANGED_INSUFFICIENT, 5, HFI_PROPERTY_PARAM_FRAME_SIZE, 2, sw, sh, 0x1003007u, 2, 0,
        0x1003009u, 1, 0x700000eu, 28, 0, 0, 0, 0, w, h, 0x120300eu, 0, 0, 0, 0, 20};
    memcpy(s->seq, seq, sizeof seq); s->seq_words = sizeof seq / 4u;
    const struct venus_dec_ops ops = {s, sim_send, sim_alloc};
    venus_dec_open(d, &ops, 0x101u, HFI_VIDEO_CODEC_H264, w, h, 1);
    return s;
}

int main(void) {
    static struct venus_dec d;
    // sizes: 1080p, checked by hand against the formulas in hfi_plat_bufs_v6.c
    CHECK(venus_linear_bytes(1920, 1088) == 3145728u && venus_h264_scratch(1920, 1088) == 12533760u && venus_h264_persist1() == 278528u);
    CHECK(venus_ubwc_bytes(1920, 1088) == 12288u + 2088960u + 8192u + 1044480u + 92160u + 2048u);   // the last: up to a page

    for (int hold = 0; hold < 2; ++hold) {      // a whole stream, 300 frames; the second time the references are given back by event
        struct sim *s = start(&d, 1920, 1080, 1920, 1088);
        s->hold_refs = hold;
        CHECK(venus_dec_input(&d) == -1);
        pump(s);
        CHECK(d.phase == VENUS_DEC_RUN && !d.error && venus_dec_next(&d) == -1);
        uint64_t want = 0; unsigned got = 0;
        for (unsigned n = 0; n < 301; ++n) {
            int i = venus_dec_input(&d);
            CHECK(i >= 0 && venus_dec_feed(&d, (unsigned)i, n < 1u ? 40u : 5000u, n) == 0);
            pump(s);
            for (int o; (o = venus_dec_next(&d)) >= 0; venus_dec_done(&d, (unsigned)o)) {CHECK(d.outs[o].timestamp > want || !got); want = d.outs[o].timestamp; ++got; CHECK(d.outs[o].filled == 1000u);}
        }
        CHECK(d.changes == 1u && d.refs == 20u && d.crop_h == 1080u && d.height == 1088u && got == 300u && d.frames_out == 300u && s->frames == 300u);
        CHECK(venus_dec_feed(&d, (unsigned)venus_dec_input(&d), 0, 0) == 0);
        pump(s);
        CHECK(d.eos && !d.error);
        venus_dec_close(&d); CHECK(d.phase == VENUS_DEC_STOP);
        pump(s);
        CHECK(d.phase == VENUS_DEC_CLOSED && s->ended);
        free(s);
    }
    {   // the client keeps every frame: the codec runs dry, nothing is given twice, then it goes on
        struct sim *s = start(&d, 1280, 720, 1280, 720); pump(s);
        int kept[VENUS_DEC_OUTPUTS]; unsigned k = 0;
        for (unsigned n = 0; n < 30; ++n) {const int i = venus_dec_input(&d); CHECK(i >= 0); venus_dec_feed(&d, (unsigned)i, 100, n); pump(s); const int o = venus_dec_next(&d); if (o >= 0) kept[k++] = o;}
        CHECK(k == VENUS_DEC_OUTPUTS && venus_dec_next(&d) == -1 && !d.error);
        venus_dec_done(&d, (unsigned)kept[0]); venus_dec_done(&d, (unsigned)kept[0]);
        CHECK(s->nouts == 1u);
        free(s);
    }
    {   // another size than announced, 10 bit, interlaced, too many references: a clear refusal
        for (unsigned v = 0; v < 4; ++v) {
            struct sim *s = start(&d, 1280, 720, v == 0 ? 1920 : 1280, 720);
            if (v == 1) s->seq[12] = 1; else if (v == 2) s->seq[14] = 0; else if (v == 3) s->seq[28] = 40;
            pump(s); venus_dec_feed(&d, 0, 40, 0); pump(s);
            CHECK(d.error == -95 && venus_dec_input(&d) == -1);
            venus_dec_close(&d); pump(s); CHECK(d.phase == VENUS_DEC_CLOSED);
            free(s);
        }
    }
    {   // cut-off and senseless messages
        struct sim *s = start(&d, 1280, 720, 1280, 720); pump(s);
        for (unsigned n = 1; n < s->seq_words; ++n) {uint32_t *q = malloc(n * 4u); memcpy(q, s->seq, n * 4u); struct venus_dec c = d; struct sim t = *s; t.d = &c; c.ops.ctx = &t; venus_dec_message(&c, q, n); free(q);}
        srand(1);
        for (unsigned r = 0; r < 20000; ++r) {
            const unsigned n = 4u + (unsigned)rand() % 30u; uint32_t *q = malloc(n * 4u);
            for (unsigned i = 0; i < n; ++i) q[i] = (unsigned)rand() % 4u ? (unsigned)rand() % 40u : s->seq[(unsigned)rand() % s->seq_words];
            static const uint32_t types[] = {HFI_MSG_EVENT_NOTIFY, HFI_MSG_SESSION_FILL_BUFFER, HFI_MSG_SESSION_EMPTY_BUFFER, HFI_MSG_SESSION_START};
            q[0] = n * 4u; q[1] = types[(unsigned)rand() % 4u]; q[2] = 0x101u;
            struct venus_dec c = d; static struct sim t; t = *s; t.d = &c; c.ops.ctx = &t; t.continued = 1; venus_dec_message(&c, q, n); free(q);
        }
        free(s);
    }
    for (int n = 1; n < 70; ++n) {              // every allocation and every command fails once
        for (int kind = 0; kind < 2; ++kind) {
            struct sim *s = calloc(1, sizeof *s); s->d = &d; s->next_da = 0x40000000u;
            struct sim *model = start(&d, 1280, 720, 1280, 720); memcpy(s->seq, model->seq, sizeof s->seq); s->seq_words = model->seq_words; free(model);
            if (kind) s->fail_send = n; else s->fail_alloc = n;
            const struct venus_dec_ops ops = {s, sim_send, sim_alloc};
            const int rc = venus_dec_open(&d, &ops, 0x101u, HFI_VIDEO_CODEC_H264, 1280, 720, 0);
            pump(s); if (venus_dec_input(&d) >= 0) venus_dec_feed(&d, 0, 40, 0);
            pump(s);
            if (!kind && n <= 11) CHECK(rc == -12 && d.phase == VENUS_DEC_OFF);
            if (d.error) CHECK(d.error == (kind ? -28 : -12));
            s->fail_send = 0; venus_dec_close(&d); pump(s); CHECK(d.phase == VENUS_DEC_CLOSED);
            free(s);
        }
    }
    printf(failures ? "%d failure(s)\n" : "VenusDecodeTests: all tests passed\n", failures);
    return failures != 0;
}
