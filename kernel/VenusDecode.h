// SPDX-License-Identifier: GPL-2.0-only
// One decoding session of the video codec, driven only by the codec's messages: nothing here waits. The codec writes its reference frames
// compressed (UBWC) into OUTPUT buffers and a linear NV12 copy of each shown frame into OUTPUT2 buffers; the copies are never references.
// Message order, layouts and buffer sizes: Linux 6.12 drivers/media/platform/qcom/venus (vdec.c, hfi_cmds.c, hfi_plat_bufs_v6.c), HFI 6xx.
// The caller serialises everything. Host-tested by VenusDecodeTests.c against a simulated codec.
#ifndef PIPA_VENUS_DECODE_H
#define PIPA_VENUS_DECODE_H
#include "VenusBoard.h"

#define VENUS_DEC_INPUTS     8u
#define VENUS_DEC_OUTPUTS    18u          // hfi_plat_bufs_v6.c output_buffer_count (H.264, HEVC)
#define VENUS_DEC_REFS       32u          // the most the codec may ask for
#define VENUS_DEC_CLAIMED    32u          // the count both output types are announced with (VB2_MAX_FRAME)
#define VENUS_DEC_PIPES      4u           // core.c sm8250_res num_vpp_pipes
#define VENUS_DEC_REF_TAG    0x100u

struct venus_dec_mem {uint32_t da, bytes; void *kva, *handle;};
struct venus_dec_ops {
    void *ctx;
    int (*send)(void *ctx, const void *pkt);                                   // 0: queued
    int (*alloc)(void *ctx, uint32_t bytes, int cached, struct venus_dec_mem *out);   // zeroed, mapped for the codec
};
enum venus_dec_phase {VENUS_DEC_OFF, VENUS_DEC_INIT, VENUS_DEC_LOAD, VENUS_DEC_START, VENUS_DEC_RUN, VENUS_DEC_STOP, VENUS_DEC_RELEASE, VENUS_DEC_END, VENUS_DEC_CLOSED};
enum {VENUS_BUF_FREE, VENUS_BUF_CODEC, VENUS_BUF_READY, VENUS_BUF_CLIENT, VENUS_BUF_REFERENCED};
struct venus_dec_out {uint64_t timestamp; uint32_t flags, filled, offset; uint8_t state;};
struct venus_dec {
    struct venus_dec_ops ops;
    uint32_t id, codec, width, height;                  // what the session was opened with, rounded up to 16
    uint32_t crop_x, crop_y, crop_w, crop_h, bit_depth, progressive, fw_refs;
    enum venus_dec_phase phase;
    int error;                                          // ours: < 0
    uint32_t codec_error, changes, frames_in, frames_out;
    unsigned set_n, dbg_skip, dbg_at, dbg_word;          // debugging: properties sent so far; the one left out; the one whose word dbg_word becomes dbg_value
    uint32_t dbg_value;
    int decode_order;                                   // frames come back in the order they were fed, each without waiting for later ones
    int eos;                                            // the codec has returned the end-of-stream mark
    unsigned refs;
    uint32_t input_bytes, linear_bytes, ubwc_bytes;
    struct venus_dec_mem work[3], in[VENUS_DEC_INPUTS], out[VENUS_DEC_OUTPUTS], ref[VENUS_DEC_REFS];
    uint8_t in_state[VENUS_DEC_INPUTS], ref_state[VENUS_DEC_REFS];
    struct venus_dec_out outs[VENUS_DEC_OUTPUTS];
    uint8_t ready[VENUS_DEC_OUTPUTS];
    unsigned ready_head, ready_count;
};

static inline uint32_t venus_max(uint32_t a, uint32_t b) {return a > b ? a : b;}
static inline uint32_t venus_dma_up(uint32_t v) {return venus_align_up(v, 256u);}

static inline uint32_t venus_linear_bytes(uint32_t w, uint32_t h) {
    const uint32_t stride = venus_align_up(w, 128u);
    return venus_align_up(stride * venus_align_up(h, 32u) + stride * venus_align_up((h + 1u) / 2u, 16u) + 4096u + 8192u, 4096u);
}
static inline uint32_t venus_ubwc_bytes(uint32_t w, uint32_t h) {
    const uint32_t stride = venus_align_up(w, 128u);
    const uint32_t y_meta = venus_align_up(venus_align_up((w + 31u) / 32u, 64u) * venus_align_up((h + 7u) / 8u, 16u), 4096u);
    const uint32_t uv_meta = venus_align_up(venus_align_up((w / 2u + 15u) / 16u, 64u) * venus_align_up((h / 2u + 7u) / 8u, 16u), 4096u);
    const uint32_t y = venus_align_up(stride * venus_align_up(h, 32u), 4096u), uv = venus_align_up(stride * venus_align_up(h / 2u, 32u), 4096u);
    return venus_align_up(y_meta + y + uv_meta + uv + venus_max(16384u, stride * 48u), 4096u);
}
// The codec's working memory for H.264, progressive: bin buffers; motion vectors of every buffer, line buffers; slice lists.
static inline uint32_t venus_h264_scratch(uint32_t w, uint32_t h) {
    const uint32_t yuv = venus_max(venus_align_up(w, 16u) * venus_align_up(h, 16u), 1280u * 736u) * 3u / 2u;
    return venus_dma_up(yuv) + venus_dma_up(yuv * 3u);
}
static inline uint32_t venus_h264_scratch1(uint32_t w, uint32_t h, uint32_t buffers, uint32_t pipes) {
    const uint32_t mw = (w + 15u) >> 4, mh = (h + 15u) >> 4, half = (mh + 1u) >> 1;
    const uint32_t zero = venus_align_up(venus_align_up(venus_align_up(mw << 2, 16u) * half, 64u) << 1, 512u);
    const uint32_t colloc = venus_align_up(venus_align_up((mw << 7) * half, 64u) << 1, 512u) + zero + 512u;
    uint32_t slices = ((venus_align_up(h, 32u) + 15u) >> 4) * 12u;
    if (slices > 1800u) slices = 1800u;
    uint32_t vpp = slices * 512u;
    if (vpp > 1u << 20) vpp = 1u << 20;
    const uint32_t lines = venus_dma_up(slices * 128u) + venus_dma_up(vpp) + venus_dma_up(32u * 2048u) + venus_dma_up(640u * venus_align_up(w, 16u) * 3u) +
        venus_dma_up(64u * mw) + venus_dma_up(64u * mh) * pipes + venus_dma_up(16u * mw) + venus_dma_up(16u * mh) * pipes +
        venus_dma_up(384u * mw) + venus_dma_up(mw << 7) + venus_dma_up(venus_align_up(h, 16u) * 32u) * 2u +
        venus_dma_up(((w + 63u) >> 6) * ((h + 63u) >> 6) * 128u);
    const uint32_t top = venus_max(venus_dma_up(venus_align_up(w, 32u) / 32u * 256u) + 31u * 256u, 32u * venus_align_up(h, 16u));
    const uint32_t left = venus_align_up(venus_align_up(h, 16u) / 2u * 64u, 32u);
    return colloc * buffers + 512u + lines + 2u * top + 2u * left;     // the last two: the linear copy
}
static inline uint32_t venus_h264_persist1(void) {return venus_dma_up(512u * 288u + 32u * 4096u);}

static inline int venus_dec_fail(struct venus_dec *d, int error) {if (!d->error) d->error = error; return d->error;}
static inline int venus_dec_send(struct venus_dec *d, const void *pkt) {
    const int rc = d->error ? d->error : d->ops.send(d->ops.ctx, pkt);
    return rc ? venus_dec_fail(d, rc) : 0;
}
static inline int venus_dec_cmd(struct venus_dec *d, uint32_t type) {
    struct venus_hfi_session_hdr p;
    venus_pkt_session_cmd(&p, d->id, type);
    return venus_dec_send(d, &p);
}
static inline int venus_dec_set(struct venus_dec *d, uint32_t property, const uint32_t *values, unsigned count) {
    uint32_t p[5 + 12] = {(5u + count) * 4u, HFI_CMD_SESSION_SET_PROPERTY, d->id, 1u, property};
    if (count > 12u) return venus_dec_fail(d, -22);
    for (unsigned i = 0; i < count; ++i) p[5 + i] = values[i];
    if (++d->set_n == d->dbg_skip) return 0;
    if (d->set_n == d->dbg_at && d->dbg_word < count) p[5 + d->dbg_word] = d->dbg_value;
    return venus_dec_send(d, p);
}
#define VENUS_SET(d, property, ...) venus_dec_set(d, property, (const uint32_t[]){__VA_ARGS__}, sizeof((const uint32_t[]){__VA_ARGS__}) / 4u)

static const uint32_t venus_dec_work_type[3] = {HFI_BUFFER_INTERNAL_SCRATCH, HFI_BUFFER_INTERNAL_SCRATCH_1, HFI_BUFFER_INTERNAL_PERSIST_1};
static inline void venus_dec_give_work(struct venus_dec *d) {
    for (unsigned i = 0; i < 3u; ++i) {
        const uint32_t n = d->work[i].bytes;
        const uint32_t p[9] = {36u, HFI_CMD_SESSION_SET_BUFFERS, d->id, venus_dec_work_type[i], n, 0u, n, 1u, d->work[i].da};
        venus_dec_send(d, p);
    }
}
static inline void venus_dec_take_work(struct venus_dec *d) {
    for (unsigned i = 0; i < 3u; ++i) {
        const uint32_t p[9] = {36u, HFI_CMD_SESSION_RELEASE_BUFFERS, d->id, venus_dec_work_type[i], d->work[i].bytes, 0u, 1u, 1u, d->work[i].da};   // answered; the answer needs no action
        venus_dec_send(d, p);
    }
}
static inline void venus_dec_formats(struct venus_dec *d) {
    const uint32_t mbs = d->width * d->height / 256u;
    VENUS_SET(d, HFI_PROPERTY_PARAM_WORK_MODE, mbs <= 1280u * 720u / 256u ? 1u : 2u);
    VENUS_SET(d, HFI_PROPERTY_PARAM_UNCOMPRESSED_FMT_SEL, HFI_BUFFER_OUTPUT2, HFI_COLOR_FORMAT_NV12);
    VENUS_SET(d, 0x201002u, HFI_BUFFER_OUTPUT2, 2u, 128u, 8192u, 32u, 256u, 128u, 8192u, 16u, 256u);      // plane constraints
    VENUS_SET(d, 0x1003001u, HFI_BUFFER_OUTPUT, 0u);                                                      // multi stream
    VENUS_SET(d, 0x1003001u, HFI_BUFFER_OUTPUT2, 1u);
    VENUS_SET(d, HFI_PROPERTY_PARAM_UNCOMPRESSED_FMT_SEL, HFI_BUFFER_OUTPUT, HFI_COLOR_FORMAT_NV12_UBWC);
    VENUS_SET(d, HFI_PROPERTY_PARAM_FRAME_SIZE, HFI_BUFFER_OUTPUT2, d->width, d->height);
    VENUS_SET(d, HFI_PROPERTY_PARAM_BUFFER_SIZE_ACTUAL, HFI_BUFFER_OUTPUT2, d->linear_bytes);
    VENUS_SET(d, HFI_PROPERTY_PARAM_BUFFER_SIZE_ACTUAL, HFI_BUFFER_OUTPUT, d->ubwc_bytes);
    VENUS_SET(d, HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL, HFI_BUFFER_INPUT, VENUS_DEC_INPUTS, VENUS_DEC_INPUTS);
    VENUS_SET(d, HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL, HFI_BUFFER_OUTPUT, VENUS_DEC_CLAIMED, VENUS_DEC_CLAIMED);
    VENUS_SET(d, HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL, HFI_BUFFER_OUTPUT2, VENUS_DEC_CLAIMED, VENUS_DEC_CLAIMED);
}

static inline int venus_dec_open(struct venus_dec *d, const struct venus_dec_ops *ops, uint32_t id, uint32_t codec, uint32_t width, uint32_t height, int decode_order) {
    memset(d, 0, sizeof *d);
    d->ops = *ops;
    if (codec != HFI_VIDEO_CODEC_H264 || !id || width < 96u || height < 96u || width > 4096u || height > 2304u) return venus_dec_fail(d, -22);
    d->id = id;
    d->decode_order = decode_order;
    d->codec = codec;
    d->width = venus_align_up(width, 16u);
    d->height = venus_align_up(height, 16u);
    d->crop_w = width;
    d->crop_h = height;
    d->linear_bytes = venus_linear_bytes(d->width, d->height);
    d->ubwc_bytes = venus_ubwc_bytes(d->width, d->height);
    d->input_bytes = venus_align_up(venus_max(d->width * d->height * 3u / 2u, 1u << 20), 4096u);
    const uint32_t work[3] = {venus_h264_scratch(d->width, d->height), venus_h264_scratch1(d->width, d->height, VENUS_DEC_CLAIMED, VENUS_DEC_PIPES), venus_h264_persist1()};
    for (unsigned i = 0; i < 3u && !d->error; ++i) if (ops->alloc(ops->ctx, work[i], 0, &d->work[i])) venus_dec_fail(d, -12); else d->work[i].bytes = work[i];
    for (unsigned i = 0; i < VENUS_DEC_INPUTS && !d->error; ++i) if (ops->alloc(ops->ctx, d->input_bytes, 0, &d->in[i])) venus_dec_fail(d, -12);
    if (d->error) return d->error;
    struct venus_hfi_session_init_pkt p;
    if (venus_pkt_session_init(&p, id, HFI_SESSION_TYPE_DEC, codec)) return venus_dec_fail(d, -22);
    d->phase = VENUS_DEC_INIT;
    return venus_dec_send(d, &p);
}

static inline void venus_dec_give_ref(struct venus_dec *d, unsigned i) {
    struct venus_hfi_session_ftb_pkt p;
    if (venus_pkt_session_ftb(&p, d->id, 0u, d->ref[i].da, d->ubwc_bytes, VENUS_DEC_REF_TAG + i)) {venus_dec_fail(d, -22); return;}
    if (!venus_dec_send(d, &p)) d->ref_state[i] = VENUS_BUF_CODEC;
}
static inline void venus_dec_give_out(struct venus_dec *d, unsigned i) {
    struct venus_hfi_session_ftb_pkt p;
    if (venus_pkt_session_ftb(&p, d->id, 1u, d->out[i].da, d->linear_bytes, i)) {venus_dec_fail(d, -22); return;}
    if (!venus_dec_send(d, &p)) d->outs[i].state = VENUS_BUF_CODEC;
}

// The stream's own description has been read (at the start, or it changed): settings again, then the frame buffers.
static inline void venus_dec_change(struct venus_dec *d, const uint32_t *p, unsigned words) {
    uint32_t width = 0, height = 0, cx = 0, cy = 0, cw = 0, ch = 0, refs = 0;
    unsigned at = 6;
    d->bit_depth = 0;
    d->progressive = 1;
    for (uint32_t n = p[5]; n && at < words; --n) {
        const uint32_t type = p[at++], *v = p + at;
        unsigned size = 0;
        switch (type) {
        case HFI_PROPERTY_PARAM_FRAME_SIZE: size = 3; break;
        case 0x1005u: size = 2; break;             // profile and level
        case 0x1003007u: size = 2; break;          // bit depth
        case 0x1003009u: size = 1; break;          // progressive only
        case 0x100300au: size = 1; break;          // colour space
        case 0x1204004u: size = 1; break;          // entropy coding
        case 0x202001u: size = 8; break;           // buffer requirements
        case 0x700000eu: size = 7; break;          // crop
        case 0x120300eu: size = 5; break;          // reference frame counts
        default: n = 1; continue;                  // unknown length: the rest cannot be read
        }
        if (size > words - at) break;
        if (type == HFI_PROPERTY_PARAM_FRAME_SIZE) {width = v[1]; height = v[2];}
        else if (type == 0x1003007u) d->bit_depth = v[1];
        else if (type == 0x1003009u) d->progressive = v[0];
        else if (type == 0x202001u) refs = v[4];
        else if (type == 0x120300eu) refs = v[4];
        else if (type == 0x700000eu) {cx = v[3]; cy = v[4]; cw = v[5]; ch = v[6];}
        at += size;
    }
    ++d->changes;
    d->fw_refs = refs;
    if (!width || !height || venus_align_up(width, 16u) != d->width || venus_align_up(height, 16u) != d->height || d->bit_depth || !d->progressive) {
        venus_dec_fail(d, -95);                    // another size, 10 bit or interlaced: not with these buffers
        return;
    }
    if (!cw || !ch) {cw = width; ch = height;}
    if (cx < d->width && cy < d->height && cw <= d->width - cx && ch <= d->height - cy) {d->crop_x = cx; d->crop_y = cy; d->crop_w = cw; d->crop_h = ch;}
    const unsigned want = venus_max(VENUS_DEC_OUTPUTS, refs);
    if (want > VENUS_DEC_REFS) {venus_dec_fail(d, -95); return;}
    venus_dec_formats(d);
    venus_dec_take_work(d);
    venus_dec_give_work(d);
    for (; d->refs < want; ++d->refs) if (d->ops.alloc(d->ops.ctx, d->ubwc_bytes, 0, &d->ref[d->refs])) {venus_dec_fail(d, -12); return;}
    for (unsigned i = 0; i < VENUS_DEC_OUTPUTS; ++i)
        if (!d->out[i].da && d->ops.alloc(d->ops.ctx, d->linear_bytes, 1, &d->out[i])) {venus_dec_fail(d, -12); return;}
    venus_dec_cmd(d, HFI_CMD_SESSION_CONTINUE);
    for (unsigned i = 0; i < d->refs; ++i) if (d->ref_state[i] == VENUS_BUF_FREE) venus_dec_give_ref(d, i);
    for (unsigned i = 0; i < VENUS_DEC_OUTPUTS; ++i) if (d->outs[i].state == VENUS_BUF_FREE) venus_dec_give_out(d, i);
}

// A message of this session: words 32-bit words.
static inline void venus_dec_message(struct venus_dec *d, const uint32_t *p, unsigned words) {
    if (words < 4u || p[2] != d->id) return;
    const uint32_t type = p[1];
    struct venus_hfi_msg_info m;
    if (type == HFI_MSG_EVENT_NOTIFY) {
        if (words < 6u) return;
        if (p[3] == HFI_EVENT_SYS_ERROR || p[3] == HFI_EVENT_SESSION_ERROR) {d->codec_error = p[4]; if (p[3] == HFI_EVENT_SYS_ERROR || d->phase < VENUS_DEC_STOP) venus_dec_fail(d, -5);}   // while closing only the answers count
        else if (p[3] == 0x1000003u && (p[4] == HFI_EVENT_SEQ_CHANGED_SUFFICIENT || p[4] == HFI_EVENT_SEQ_CHANGED_INSUFFICIENT)) venus_dec_change(d, p, words);
        else if (p[3] == 0x1000006u && words >= 9u) {          // the codec no longer reads from this frame
            for (unsigned i = 0; i < d->refs; ++i)
                if (d->ref[i].da == p[6] && d->ref_state[i] == VENUS_BUF_REFERENCED) {d->ref_state[i] = VENUS_BUF_FREE; venus_dec_give_ref(d, i);}
        }
        return;
    }
    if (type == HFI_MSG_SESSION_EMPTY_BUFFER) {
        if (words < 8u) return;
        if (p[6] < VENUS_DEC_INPUTS) d->in_state[p[6]] = VENUS_BUF_FREE;
        if (p[3]) d->codec_error = p[3];                       // a damaged unit: decoding goes on
        return;
    }
    if (type == HFI_MSG_SESSION_FILL_BUFFER) {
        if (words < 25u || venus_hfi_parse_msg(p, words * 4u, 0, &m)) return;
        if (p[3] == 0u) {
            const uint32_t i = m.tag - VENUS_DEC_REF_TAG;
            if (i >= d->refs || d->ref_state[i] != VENUS_BUF_CODEC) return;
            d->ref_state[i] = (m.flags & 0x200u) ? VENUS_BUF_REFERENCED : VENUS_BUF_FREE;
            if (d->ref_state[i] == VENUS_BUF_FREE && d->phase == VENUS_DEC_RUN) venus_dec_give_ref(d, i);
        } else if (m.tag < VENUS_DEC_OUTPUTS && d->outs[m.tag].state == VENUS_BUF_CODEC) {
            struct venus_dec_out *o = &d->outs[m.tag];
            if (m.flags & HFI_BUFFERFLAG_EOS) d->eos = 1;
            o->state = VENUS_BUF_FREE;
            if (!m.filled_len || (m.flags & 0x20000000u)) {    // nothing in it: end mark or dropped
                if (d->phase == VENUS_DEC_RUN && !d->eos) venus_dec_give_out(d, m.tag);
                return;
            }
            if (m.offset > d->linear_bytes || m.filled_len > d->linear_bytes - m.offset) {venus_dec_fail(d, -5); return;}
            o->state = VENUS_BUF_READY;
            o->timestamp = m.timestamp_us;
            o->flags = m.flags;
            o->filled = m.filled_len;
            o->offset = m.offset;
            d->ready[(d->ready_head + d->ready_count++) % VENUS_DEC_OUTPUTS] = (uint8_t)m.tag;
            ++d->frames_out;
        }
        return;
    }
    const uint32_t error = p[3];
    const enum venus_dec_phase was = d->phase;
    if (type == HFI_MSG_SYS_SESSION_INIT && was == VENUS_DEC_INIT) {
        if (error) {d->codec_error = error; venus_dec_fail(d, -5); return;}
        VENUS_SET(d, HFI_PROPERTY_PARAM_FRAME_SIZE, HFI_BUFFER_INPUT, d->width, d->height);
        // not 0x100300b (an event also when the buffers would do): firmware 1.0 refuses it with 0x1008; Linux sends it from 5.4.51 on
        VENUS_SET(d, 0x1003002u, 0x00808010u, 0x20080040u);   // damage shows as black (8 bit, 10 bit)
        VENUS_SET(d, HFI_PROPERTY_PARAM_WORK_ROUTE, VENUS_DEC_PIPES);
        if (d->decode_order) VENUS_SET(d, 0x1203005u, 0x1000002u);       // vdec.c: display delay 0
        venus_dec_formats(d);
        venus_dec_give_work(d);
        d->phase = VENUS_DEC_LOAD;
        venus_dec_cmd(d, HFI_CMD_SESSION_LOAD_RESOURCES);
    } else if (type == HFI_MSG_SESSION_LOAD_RESOURCES && was == VENUS_DEC_LOAD) {
        if (error) {d->codec_error = error; venus_dec_fail(d, -5); return;}
        d->phase = VENUS_DEC_START;
        venus_dec_cmd(d, HFI_CMD_SESSION_START);
    } else if (type == HFI_MSG_SESSION_START && was == VENUS_DEC_START) {
        if (error) {d->codec_error = error; venus_dec_fail(d, -5); return;}
        d->phase = VENUS_DEC_RUN;
    } else if (type == HFI_MSG_SESSION_STOP && was == VENUS_DEC_STOP) {
        d->phase = VENUS_DEC_RELEASE;
        venus_dec_cmd(d, HFI_CMD_SESSION_RELEASE_RESOURCES);
    } else if (type == HFI_MSG_SESSION_RELEASE_RESOURCES && was == VENUS_DEC_RELEASE) {
        d->phase = VENUS_DEC_END;
        venus_dec_cmd(d, HFI_CMD_SYS_SESSION_END);
    } else if (type == HFI_MSG_SYS_SESSION_END) {
        d->phase = VENUS_DEC_CLOSED;                           // only now may the memory go
    }
}

// Where the next unit (one frame, Annex B) goes; -1: none free. Then venus_dec_feed with its size; 0 bytes: the end of the stream.
static inline int venus_dec_input(const struct venus_dec *d) {
    if (d->phase != VENUS_DEC_RUN || d->error) return -1;
    for (unsigned i = 0; i < VENUS_DEC_INPUTS; ++i) if (d->in_state[i] == VENUS_BUF_FREE) return (int)i;
    return -1;
}
static inline int venus_dec_feed(struct venus_dec *d, unsigned i, uint32_t bytes, uint64_t timestamp) {
    if (i >= VENUS_DEC_INPUTS || d->in_state[i] != VENUS_BUF_FREE || d->phase != VENUS_DEC_RUN || bytes > d->input_bytes) return -22;
    struct venus_hfi_session_etb_dec_pkt p;
    if (venus_pkt_session_etb_dec(&p, d->id, d->in[i].da, d->input_bytes, bytes, 0u, timestamp, bytes ? HFI_BUFFERFLAG_ENDOFFRAME : HFI_BUFFERFLAG_EOS, i)) return -22;
    if (!bytes) {p.packet_buffer = 0u; p.alloc_len = 0u;}      // vdec.c, firmware VPU 1.0.87 and later
    if (venus_dec_send(d, &p)) return d->error;
    d->in_state[i] = VENUS_BUF_CODEC;
    if (bytes) ++d->frames_in;
    return 0;
}
// The next finished frame, in display order unless opened with decode_order; -1: none yet. Give it back with venus_dec_done.
static inline int venus_dec_next(struct venus_dec *d) {
    if (!d->ready_count) return -1;
    const unsigned i = d->ready[d->ready_head];
    d->ready_head = (d->ready_head + 1u) % VENUS_DEC_OUTPUTS;
    --d->ready_count;
    d->outs[i].state = VENUS_BUF_CLIENT;
    return (int)i;
}
static inline void venus_dec_done(struct venus_dec *d, unsigned i) {
    if (i >= VENUS_DEC_OUTPUTS || d->outs[i].state != VENUS_BUF_CLIENT) return;
    d->outs[i].state = VENUS_BUF_FREE;
    if (d->phase == VENUS_DEC_RUN && !d->eos) venus_dec_give_out(d, i);
}
// Begins the end; the phase reaches VENUS_DEC_CLOSED by messages. Until then the codec may use the memory.
static inline void venus_dec_close(struct venus_dec *d) {
    if (d->phase == VENUS_DEC_OFF) {d->phase = VENUS_DEC_CLOSED; return;}
    if (d->phase >= VENUS_DEC_STOP) return;
    const enum venus_dec_phase was = d->phase;
    d->error = 0;
    d->phase = was == VENUS_DEC_RUN ? VENUS_DEC_STOP : VENUS_DEC_END;
    venus_dec_cmd(d, was == VENUS_DEC_RUN ? HFI_CMD_SESSION_STOP : HFI_CMD_SYS_SESSION_END);
}
#endif
