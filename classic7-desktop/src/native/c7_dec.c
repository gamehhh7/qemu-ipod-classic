/* Decoding primitives for the Classic7 SM1 and H.264 peripherals.
 * Only block codecs and sample conversion are used. No demuxer, file or
 * display API is connected to either device.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "c7_dec.h"
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
#include <libavutil/intreadwrite.h>
#include <libswresample/swresample.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

typedef struct BlockDecoder {
    AVCodecContext *ctx;
    AVPacket *pkt;
    AVFrame *frame;
} BlockDecoder;

static void release_decoder(BlockDecoder *d)
{
    avcodec_free_context(&d->ctx);
    av_frame_free(&d->frame);
    av_packet_free(&d->pkt);
}

static int init_decoder(BlockDecoder *d, enum AVCodecID id, const uint8_t *config, int size)
{
    const AVCodec *codec = avcodec_find_decoder(id);
    if (!codec || !(d->ctx = avcodec_alloc_context3(codec)) || !(d->pkt = av_packet_alloc()) ||
        !(d->frame = av_frame_alloc())) {
        goto fail;
    }
    d->ctx->thread_count = 1;
    d->ctx->thread_type = 0;
    d->ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    d->ctx->err_recognition = AV_EF_EXPLODE;
    if (size) {
        d->ctx->extradata = av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!d->ctx->extradata) {
            goto fail;
        }
        d->ctx->extradata_size = size;
        memcpy(d->ctx->extradata, config, size);
    }
    if (avcodec_open2(d->ctx, codec, NULL) < 0) {
        goto fail;
    }
    return 0;
fail:
    release_decoder(d);
    return -1;
}

static int decode_block(BlockDecoder *d, const uint8_t *p, int len)
{
    int r;
    av_frame_unref(d->frame);
    if (av_new_packet(d->pkt, len) < 0) {
        return -1;
    }
    memcpy(d->pkt->data, p, len);
    r = avcodec_send_packet(d->ctx, d->pkt);
    av_packet_unref(d->pkt);
    if (r < 0) {
        return r;
    }
    r = avcodec_receive_frame(d->ctx, d->frame);
    if (r < 0 || d->frame->decode_error_flags || (d->frame->flags & AV_FRAME_FLAG_CORRUPT)) {
        return r < 0 ? r : -1;
    }
    return 0;
}

/* This board contains exactly one SM1. Access from the device under BQL. */
static BlockDecoder aac;
static int aac_config, mix_rate, partial;
static int16_t tail_sample;
static SwrContext *convert;

/* The SM1 program has already selected AAC. Inspect only the LC syntax
 * element ID, including optional leading fill elements, to distinguish
 * a single channel (SCE) from a pair (CPE). The ARM mixer itself expands
 * mono. Giving it interleaved stereo would double the sample count. */
static unsigned aac_read_bits(const uint8_t *data, size_t pos, unsigned n)
{
    unsigned v = 0;
    while (n--) {
        v = (v << 1) | ((data[pos / 8] >> (7 - (pos & 7))) & 1);
        pos++;
    }
    return v;
}

int c7_aac_channels(const uint8_t *data, size_t len)
{
    if (data && len <= 4096) {
        size_t end = len * 8;
        for (size_t pos = 0; pos + 7 <= end;) {
            unsigned id = aac_read_bits(data, pos, 3);
            if (id <= 1) {
                return id + 1;
            }
            if (id != 6) {
                break;
            }
            unsigned count = aac_read_bits(data, pos + 3, 4);
            pos += 7;
            if (count == 15) {
                if (pos + 8 > end) {
                    break;
                }
                count = 14 + aac_read_bits(data, pos, 8);
                pos += 8;
            }
            pos += count * 8;
        }
    }
    return aac_config ? (aac_config >> 3) & 15 : 2;
}

void c7_aac_reset(void)
{
    swr_free(&convert);
    release_decoder(&aac);
    aac_config = mix_rate = partial = 0;
}

int c7_aac_decode(const uint8_t *data, size_t len, int hz, int target_hz, int channels,
                  int16_t *pcm, size_t capacity)
{
    static const int rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                22050, 16000, 12000, 11025, 8000,  7350};
    unsigned index = 0;
    int n, config;
    if (!data || channels < 1 || channels > 2 || !len || len > 4096 || target_hz < 8000 ||
        target_hz > 96000 || !pcm) {
        return -1;
    }
    while (index < sizeof(rates) / sizeof(*rates) && hz != rates[index]) {
        index++;
    }
    if (index == sizeof(rates) / sizeof(*rates)) {
        return -1;
    }
    config = (2 << 11) | (index << 7) | (channels << 3);
    if (config != aac_config) {
        c7_aac_reset();
        uint8_t asc[] = {config >> 8, config};
        if (init_decoder(&aac, AV_CODEC_ID_AAC, asc, sizeof(asc))) {
            return -1;
        }
        aac_config = config;
    }
    if (decode_block(&aac, data, (int)len) < 0 || aac.frame->format != AV_SAMPLE_FMT_FLTP ||
        aac.frame->ch_layout.nb_channels != channels || aac.frame->sample_rate != hz) {
        return -1;
    }
    n = aac.frame->nb_samples;
    int slots = (int)(capacity / sizeof(*pcm) / channels);
    if (n <= 0 || n > 2048 || slots <= 0) {
        return -1;
    }
    /* SM1 writes into a fixed-capacity mailbox. Keep filter state and
     * fractional phase between access units. At 48 kHz in and the nominal
     * 44.1 kHz I2S setting, publishing 1024 untouched samples would slow
     * both the soundtrack and the guest's video presentation clock. */
    if (target_hz != hz) {
        if (!convert || mix_rate != target_hz) {
            partial = 0;
            swr_free(&convert);
            if (swr_alloc_set_opts2(&convert, &aac.frame->ch_layout, AV_SAMPLE_FMT_S16, target_hz,
                                    &aac.frame->ch_layout, AV_SAMPLE_FMT_FLTP, hz, 0, NULL) < 0 ||
                swr_init(convert) < 0) {
                swr_free(&convert);
                return -1;
            }
            mix_rate = target_hz;
        }
        if ((int64_t)n * target_hz > (int64_t)slots * hz) {
            return -1;
        }
        /* The mixer transfers packed 32-bit words. Retain an unpaired
         * mono halfword across AUs instead of advertising a partial word. */
        if (partial) {
            pcm[0] = tail_sample;
        }
        uint8_t *dst[] = {(uint8_t *)(pcm + partial)};
        int got = swr_convert(convert, dst, slots - partial,
                              (const uint8_t **)aac.frame->extended_data, n);
        if (got < 0 || got > slots) {
            return -1;
        }
        got += partial;
        partial = channels == 1 && (got & 1);
        if (partial) {
            tail_sample = pcm[--got];
        }
        return got * channels * sizeof(*pcm);
    }
    if (convert) {
        swr_free(&convert);
        mix_rate = partial = 0;
    }
    if (n > slots) {
        return -1;
    }
    for (int i = 0; i < n; i++) {
        for (int ch = 0; ch < channels; ch++) {
            float x = ((const float *)aac.frame->extended_data[ch])[i] * 32768.0f;
            *pcm++ = x >= 32767    ? 32767
                     : x <= -32768 ? -32768
                     : isfinite(x) ? (int16_t)lrintf(x)
                                   : 0;
        }
    }
    return n * channels * sizeof(*pcm);
}

/* The guest already selected and demultiplexed the track. Reconstruct
 * only the decoder configuration from the SM1 program's parameters. */
static BlockDecoder alac;

void c7_alac_reset(void)
{
    release_decoder(&alac);
}

int c7_alac_decode(const uint8_t *data, size_t len, const C7AlacConfig *cfg, int16_t *pcm,
                   size_t capacity)
{
    uint8_t cookie[36] = {0, 0, 0, 36, 'a', 'l', 'a', 'c'};
    AVFrame *f;
    unsigned n;
    if (!data || !cfg || !pcm || len < 3 || len > C7_ALAC_MAX_AU || cfg->hz < 8000 ||
        cfg->hz > 96000 || (cfg->channels != 1 && cfg->channels != 2) ||
        (cfg->bits != 16 && cfg->bits != 20 && cfg->bits != 24) || cfg->multiplier > 255 ||
        cfg->initial > 255 || !cfg->limit || cfg->limit > 31) {
        return -1;
    }
    AV_WB32(cookie + 12, C7_ALAC_FRAMES);
    cookie[17] = cfg->bits;
    cookie[18] = cfg->multiplier;
    cookie[19] = cfg->initial;
    cookie[20] = cfg->limit;
    cookie[21] = cfg->channels;
    AV_WB32(cookie + 32, cfg->hz);

    if (!alac.ctx || memcmp(cookie, alac.ctx->extradata, sizeof(cookie))) {
        c7_alac_reset();
        if (init_decoder(&alac, AV_CODEC_ID_ALAC, cookie, sizeof(cookie))) {
            return -1;
        }
    }
    if (decode_block(&alac, data, (int)len) < 0) {
        goto fail;
    }
    f = alac.frame;
    n = f->nb_samples;
    if (!n || n > C7_ALAC_FRAMES || n > capacity / (cfg->channels * sizeof(*pcm)) ||
        f->sample_rate != (int)cfg->hz || f->ch_layout.nb_channels != (int)cfg->channels ||
        f->format != (cfg->bits == 16 ? AV_SAMPLE_FMT_S16P : AV_SAMPLE_FMT_S32P)) {
        goto fail;
    }
    /* ALAC outputs planar, left-aligned samples. The hardware mailbox
     * contains interleaved 16-bit words. The ARM mixer handles mono. */
    for (unsigned c = 0; c < cfg->channels; c++) {
        if (cfg->bits == 16) {
            const int16_t *samples = (const int16_t *)f->data[c];
            for (unsigned i = 0; i < n; i++) {
                pcm[i * cfg->channels + c] = samples[i];
            }
        } else {
            const int32_t *samples = (const int32_t *)f->data[c];
            for (unsigned i = 0; i < n; i++) {
                pcm[i * cfg->channels + c] = samples[i] >> 16;
            }
        }
    }
    return (int)n;
fail:
    c7_alac_reset();
    return -1;
}

/* S5L8702 receives the CAVLC slice body, with header parameters and start
 * bit supplied separately. Present the entropy engine with equivalent
 * Baseline syntax, independent of the original container, POC and NALs.
 * Field pictures, B slices, CABAC and weighted prediction are not supported. */
#define RBSP_LIMIT (C7_AVC_MAX_MB * 400 + 1024)
#define AU_LIMIT (RBSP_LIMIT * 3 / 2 + 4096)

struct C7AvcCore {
    BlockDecoder h;
    uint8_t rbsp[RBSP_LIMIT];
    uint8_t au[AU_LIMIT];
    size_t bits, len;
    unsigned frame_bits, initial_qp;
    int failed;
};

void c7_avc_free(C7AvcCore **ctx)
{
    if (ctx && *ctx) {
        release_decoder(&(*ctx)->h);
        free(*ctx);
        *ctx = NULL;
    }
}

static void bit(C7AvcCore *s, unsigned v)
{
    size_t n = s->bits;
    if (n / 8 >= sizeof(s->rbsp)) {
        s->failed = 1;
        return;
    }
    if (!(n & 7)) {
        s->rbsp[n >> 3] = 0;
    }
    s->rbsp[n >> 3] |= (v & 1) << (7 - (n & 7));
    s->bits++;
}

static void fixed(C7AvcCore *s, unsigned width, unsigned v)
{
    while (width) {
        bit(s, v >> (--width));
    }
}

static void ue(C7AvcCore *s, unsigned v)
{
    unsigned k = 0;
    for (unsigned t = ++v; t > 1; t >>= 1) {
        bit(s, 0);
        k++;
    }
    fixed(s, k + 1, v);
}

static void se(C7AvcCore *s, int v)
{
    ue(s, v <= 0 ? -2 * v : 2 * v - 1);
}

static int end_nal(C7AvcCore *s, uint8_t header, int stop)
{
    size_t n;
    if (stop) {
        bit(s, 1);
    }
    n = (s->bits + 7) / 8;
    if (s->failed || s->len + 6 + n + n / 2 > sizeof(s->au)) {
        return -1;
    }
    memcpy(s->au + s->len, "\0\0\0\1", 4);
    s->len += 4;
    s->au[s->len++] = header;
    /* Rebuilt I_PCM references are mostly unescaped pixel runs. Only a
     * pair of zeros followed by 00..03 requires insertion. An emitted 03
     * resets the run, so the next candidate can start two bytes later. */
    const uint8_t *start = s->rbsp, *end = start + n, *p = start;
    uint8_t *out = s->au + s->len;
    while (end - p >= 3) {
        p = memchr(p, 0, end - p - 2);
        if (!p) {
            break;
        }
        if (p[1] || p[2] > 3) {
            p += 2;
            continue;
        }
        memcpy(out, start, p - start);
        out += p - start;
        do {
            *out++ = 0;
            *out++ = 0;
            *out++ = 3;
            p += 2;
        } while (end - p >= 3 && !p[0] && !p[1] && p[2] <= 3);
        start = p;
    }
    memcpy(out, start, end - start);
    s->len = (out - s->au) + (end - start);
    s->bits = 0;
    return 0;
}

static int parameters(C7AvcCore *s, const C7AvcRequest *j)
{
    fixed(s, 8, 66);
    fixed(s, 8, 0xc0);
    fixed(s, 8, 41);
    ue(s, 0); /* sps_id */
    ue(s, s->frame_bits - 4);
    ue(s, 2); /* POC type 2 */
    ue(s, j->refs ? j->refs : 1);
    bit(s, 0);
    ue(s, j->cols - 1);
    ue(s, j->rows - 1);
    bit(s, 1);
    bit(s, 1);
    bit(s, 0);
    bit(s, 0);
    if (end_nal(s, 0x67, 1)) {
        return -1;
    }
    ue(s, 0);
    ue(s, 0);
    bit(s, 0);
    bit(s, 0);
    ue(s, 0);
    ue(s, 0);
    ue(s, 0);
    bit(s, 0);
    fixed(s, 2, 0);
    se(s, (int)s->initial_qp - 26);
    se(s, 0);
    se(s, 0);
    bit(s, 1);
    bit(s, (j->slice[0].params >> 14) & 1);
    bit(s, 0);
    return end_nal(s, 0x68, 1);
}

static int signed4(unsigned v)
{
    return (int)((v & 15) ^ 8) - 8;
}

static void slice_header(C7AvcCore *s, unsigned first, unsigned kind, unsigned frame, unsigned refs,
                         unsigned qp, unsigned p)
{
    unsigned db = (p >> 8) & 3;
    ue(s, first);
    ue(s, kind);
    ue(s, 0);
    fixed(s, s->frame_bits, frame);
    if (!frame) {
        ue(s, 0);
    }
    if (kind == 0) {
        bit(s, refs > 1);
        if (refs > 1) {
            ue(s, refs - 1);
        }
        bit(s, 0);
    }
    bit(s, 0);
    if (!frame) {
        bit(s, 0);
    }
    se(s, (int)qp - (int)s->initial_qp);
    ue(s, db);
    if (db != 1) {
        se(s, signed4(p >> 4));
        se(s, signed4(p));
    }
}

/*
 * CAVLC does not normally care where a slice starts within its first
 * octet. An I_PCM macroblock does: its raw samples start on the next
 * byte boundary in the original RBSP. Replacing the ARM-parsed header
 * with a fixed-size one would silently shift those samples. Keep the
 * bit offset supplied by the slice descriptors. The synthetic SPS can
 * use any legal frame_num width from 5 to 12, even with 16 references.
 * If slices have different QPs, try equivalent PPS initial QPs too:
 * the delta in each slice is adjusted so its actual QP is unchanged.
 * No entropy parsing or modification of the guest bitstream is needed.
 */
static int align_slices(C7AvcCore *s, const C7AvcRequest *j)
{
    unsigned first = 0, best = 0, width = 5, qp = 26;
    for (unsigned k = 0; k < j->slices; k++) {
        const C7AvcSlice *a = &j->slice[k];
        if (a->qp > 51 || !a->mb_count || a->mb_count > j->rows * j->cols - first ||
            (a->kind != 2 && (a->kind != 0 || !j->refs)) || a->skip > 7) {
            return -1;
        }
        first += a->mb_count;
    }
    if (first != j->rows * j->cols) {
        return -1;
    }
    s->frame_bits = 5;
    for (unsigned n = 0; n < 52 && best < j->slices; n++) {
        unsigned count[8] = {0};
        s->initial_qp = (26 + n) % 52;
        first = 0;
        for (unsigned k = 0; k < j->slices; k++) {
            const C7AvcSlice *a = &j->slice[k];
            unsigned active = a->kind == 0 ? 1 + ((a->params >> 10) & 15) : 0;
            if (active > j->refs) {
                return -1;
            }
            slice_header(s, first, a->kind, j->refs, active, a->qp, a->params);
            unsigned pad = (a->skip - s->bits) & 7;
            if (++count[pad] > best) {
                width = 5 + pad;
                qp = s->initial_qp;
                best = count[pad];
            }
            s->bits = 0;
            first += a->mb_count;
        }
    }
    s->frame_bits = width;
    s->initial_qp = qp;
    return 0;
}

/* Load the device's DMA reference list, including surfaces modified by
 * firmware. I_PCM losslessly imports the YUV samples into the decoder's
 * prediction buffers. The host codec never chooses a playback sequence. */
static int load_reference(C7AvcCore *s, const C7AvcRequest *j, unsigned frame)
{
    unsigned idx = j->refs - 1 - frame;
    slice_header(s, 0, 2, frame, 0, 26, 1 << 8);
    for (unsigned my = 0; my < j->rows; my++) {
        for (unsigned mx = 0; mx < j->cols; mx++) {
            ue(s, 25); /* I_PCM */
            s->bits = (s->bits + 7) & ~(size_t)7;
            if (s->bits / 8 + 384 > sizeof(s->rbsp)) {
                return -1;
            }
            uint8_t *out = s->rbsp + s->bits / 8;
            for (unsigned c = 0; c < 3; c++) {
                unsigned m = c ? 8 : 16, pitch = j->cols * m;
                const uint8_t *p = j->ref[idx][c] + my * m * pitch + mx * m;
                for (unsigned y = 0; y < m; y++) {
                    memcpy(out, p + y * pitch, m);
                    out += m;
                }
            }
            s->bits += 384 * 8;
        }
    }
    if (end_nal(s, frame ? 0x41 : 0x65, 1) || decode_block(&s->h, s->au, (int)s->len) < 0) {
        return -1;
    }
    s->len = 0;
    return 0;
}

/* The descriptors retain NAL emulation-prevention bytes even though the
 * leading slice header has been removed. Unescape only the DMA staging
 * buffer. Never write back to the source region owned by the guest. */
static unsigned unescape(uint8_t *data, unsigned n)
{
    unsigned z = 0, w = 0;
    for (unsigned i = 0; i < n; i++) {
        uint8_t v = data[i];
        if (z == 2 && v == 3 && i + 1 < n && data[i + 1] <= 3) {
            z = 0;
            continue;
        }
        data[w++] = v;
        z = v ? 0 : z + 1;
    }
    return w;
}

static int append_body(C7AvcCore *s, const C7AvcSlice *a)
{
    /* Copy full octets between differently aligned MSB-first bit streams. */
    size_t pos = a->skip;
    size_t end = (size_t)a->size * 8;
    if (!a->data || !a->size || a->size > C7_AVC_MAX_AU || pos >= 8 ||
        s->bits + end > 8 * sizeof(s->rbsp)) {
        return -1;
    }
    end = (size_t)unescape(a->data, a->size) * 8;
    while (pos < end && (s->bits & 7)) {
        bit(s, a->data[pos >> 3] >> (7 - (pos & 7)));
        pos++;
    }
    /* Alignment is normally preserved by align_slices(). Copy the bulk
     * directly and shift only genuinely misaligned bodies. */
    size_t bytes = (end - pos) / 8;
    const uint8_t *src = a->data + (pos >> 3);
    uint8_t *dst = s->rbsp + (s->bits >> 3);
    unsigned shift = pos & 7;
    if (!shift) {
        memcpy(dst, src, bytes);
    } else {
        for (size_t i = 0; i < bytes; i++) {
            dst[i] = (src[i] << shift) | (src[i + 1] >> (8 - shift));
        }
    }
    pos += bytes * 8;
    s->bits += bytes * 8;
    while (pos < end) {
        bit(s, a->data[pos >> 3] >> (7 - (pos & 7)));
        pos++;
    }
    return 0;
}

int c7_avc_run(C7AvcCore **ctx, const C7AvcRequest *j)
{
    unsigned first = 0;
    if (!ctx || !j || !j->cols || j->cols > 64 || !j->rows || j->rows > 64 ||
        j->cols * j->rows > C7_AVC_MAX_MB ||
        !j->slices || j->slices > C7_AVC_SLICES || j->refs > C7_AVC_REFS) {
        return -1;
    }
    for (unsigned c = 0; c < 3; c++) {
        if (!j->out[c]) {
            return -1;
        }
        for (unsigned i = 0; i < j->refs; i++) {
            if (!j->ref[i][c]) {
                return -1;
            }
        }
    }
    C7AvcCore *s = *ctx;
    if (!s) {
        *ctx = s = calloc(1, sizeof(*s));
        if (!s || init_decoder(&s->h, AV_CODEC_ID_H264, NULL, 0)) {
            c7_avc_free(ctx);
            return -2;
        }
    }
    avcodec_flush_buffers(s->h.ctx);
    s->bits = s->len = 0;
    s->failed = 0;
    if (align_slices(s, j) || parameters(s, j)) {
        return -3;
    }
    for (unsigned i = 0; i < j->refs; i++) {
        if (load_reference(s, j, i)) {
            return -4;
        }
    }
    for (unsigned k = 0; k < j->slices; k++) {
        const C7AvcSlice *a = &j->slice[k];
        unsigned active = a->kind == 0 ? 1 + ((a->params >> 10) & 15) : 0;
        slice_header(s, first, a->kind, j->refs, active, a->qp, a->params);
        if (append_body(s, a) || end_nal(s, j->refs ? 0x41 : 0x65, 0)) {
            return -6;
        }
        first += a->mb_count;
    }
    if (decode_block(&s->h, s->au, (int)s->len) < 0) {
        return -8;
    }
    AVFrame *f = s->h.frame;
    if (f->format != AV_PIX_FMT_YUV420P || f->width != (int)j->cols * 16 ||
        f->height != (int)j->rows * 16) {
        return -9;
    }
    for (unsigned k = 0; k < 3; k++) {
        unsigned m = k ? 8 : 16, pitch = j->cols * m;
        for (unsigned y = 0; y < j->rows * m; y++) {
            memcpy(j->out[k] + pitch * y, f->data[k] + f->linesize[k] * y, pitch);
        }
    }
    return 0;
}
