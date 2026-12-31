/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAudioReach.c — AudioReach APM/PRM GPR packet builders for Lenovo Yoga Slim 7x (X1E80100).
 * Adapted from UniXNU-sheng (package/ShengAudioReach.c, BSD-2-Clause-Patent).
 */
#include "X1EAudioReach.h"
#include "X1EGpr.h"

#define PARAM_HEADER            16u
#define CMD_HEADER              16u
#define PARAM_CONTAINER_CONFIG  0x08001000u
#define PARAM_SG_CONFIG         0x08001001u
#define PARAM_MODULE_LIST       0x08001002u
#define PARAM_MODULE_PROP       0x08001003u
#define PARAM_MODULE_CONN       0x08001004u
#define PARAM_SG_LIST           0x08001005u
#define PARAM_PCM_OUTPUT        0x08001008u
#define PARAM_MEDIA_FORMAT      0x0800100Cu
#define PROP_SG_PERF            0x0800100Eu
#define PROP_SG_DIRECTION       0x0800100Fu
#define PROP_SG_SCENARIO        0x08001010u
#define PROP_CONT_CAPS          0x08001011u
#define PROP_CONT_POS           0x08001012u
#define PROP_CONT_STACK         0x08001013u
#define PROP_CONT_DOMAIN        0x08001014u
#define PROP_PORT_INFO          0x08001015u
#define PARAM_HW_EP_MF          0x08001017u
#define PARAM_FRAME_SIZE_FACTOR 0x08001018u
#define PARAM_CODEC_DMA_INTF    0x08001063u
#define PARAM_HW_EP_POWER_MODE  0x08001176u

#define CONTAINER_GC            0x0B001001u
#define MEDIA_PCM               0x09001000u
#define PERF_LOW_LATENCY        2u
#define DIR_TX                  1u
#define DIR_RX                  2u
#define SCENARIO_PLAYBACK       1u
#define SCENARIO_RECORD         2u
#define POS_STREAM              1u
#define POS_GLOBAL_DEV          4u
#define DOMAIN_ADSP             2u
#define STACK_BYTES             8192u
#define OUT_PORT                1u
#define IN_PORT                 2u

/* Verified from X1E80100-LENOVO-Yoga-Slim7x-tplg.bin */
#define LPAIF_WSA               2u  /* T251=0x2 on WSA_CODEC_DMA_RX_0 */
#define LPAIF_VA                3u  /* T251=0x3 on VA_CODEC_DMA_TX_0 */
#define CODEC_DMA_IDX_0         1u  /* T250=0x1 */

#define INTERLEAVED             1u
#define DEINTERLEAVED_UNPACKED  3u

typedef struct {
    uint8_t *p;
    uint32_t n, cap;
    int bad;
} W;

static void put8(W *w, uint32_t v)
{
    if (w->n + 1u > w->cap) { w->bad = 1; return; }
    w->p[w->n++] = (uint8_t)v;
}
static void put16(W *w, uint32_t v) { put8(w, v); put8(w, v >> 8); }
static void put32(W *w, uint32_t v) { put16(w, v); put16(w, v >> 16); }
static void pad_to(W *w, uint32_t end) { while (!w->bad && w->n < end) put8(w, 0); }
static uint32_t align8(uint32_t v) { return (v + 7u) & ~7u; }
static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void set32(W *w, uint32_t at, uint32_t v)
{
    if (at + 4u <= w->n) {
        w->p[at] = (uint8_t)v;
        w->p[at + 1] = (uint8_t)(v >> 8);
        w->p[at + 2] = (uint8_t)(v >> 16);
        w->p[at + 3] = (uint8_t)(v >> 24);
    }
}

static void begin(W *w, uint8_t *out, uint32_t capacity, uint32_t port, uint32_t dst,
                  uint32_t token, uint32_t opcode)
{
    w->p = out;
    w->n = 0;
    w->cap = capacity < X1E_GPR_MAX_PACKET ? capacity : X1E_GPR_MAX_PACKET;
    w->bad = (out == 0);
    put32(w, 0);
    put32(w, X1E_GPR_DOMAIN_ADSP | (X1E_GPR_DOMAIN_APPS << 8));
    put32(w, port);
    put32(w, dst);
    put32(w, token);
    put32(w, opcode);
}

static uint32_t finish(W *w)
{
    if (w->bad) return 0;
    set32(w, 0, (X1E_GPR_VERSION & 0xfu) | ((X1E_GPR_HEADER_BYTES / 4u) << 4) | (w->n << 8));
    return w->n;
}

static uint32_t cmd_payload_start(W *w)
{
    uint32_t at = w->n;
    put32(w, 0); put32(w, 0); put32(w, 0); put32(w, 0);
    return at;
}
static void cmd_payload_end(W *w, uint32_t at) { set32(w, at + 12u, w->n - at - CMD_HEADER); }

static uint32_t param_begin(W *w, uint32_t iid, uint32_t id)
{
    uint32_t at = w->n;
    put32(w, iid); put32(w, id); put32(w, 0); put32(w, 0);
    return at;
}
static void param_end(W *w, uint32_t at)
{
    pad_to(w, at + align8(w->n - at));
    set32(w, at + 8u, w->n - at - PARAM_HEADER);
}

typedef struct { uint32_t id, perf, direction, scenario; } Sg;
typedef struct { uint32_t id, position; } Container;
typedef struct { uint32_t module, iid, inputs, outputs; } Module;
typedef struct { uint32_t from, to; } Link;

static uint32_t graph_open(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token,
                           const Sg *sg, const Container *c,
                           const Module *m, unsigned modules,
                           const Link *l, unsigned links)
{
    W w;
    begin(&w, out, capacity, port, X1E_AR_APM_IID, token, X1E_AR_OP_GRAPH_OPEN);
    const uint32_t cmd = cmd_payload_start(&w);

    uint32_t at = param_begin(&w, X1E_AR_APM_IID, PARAM_SG_CONFIG);
    put32(&w, 1);
    put32(&w, sg->id); put32(&w, 3);
    put32(&w, PROP_SG_PERF);      put32(&w, 4); put32(&w, sg->perf);
    put32(&w, PROP_SG_DIRECTION); put32(&w, 4); put32(&w, sg->direction);
    put32(&w, PROP_SG_SCENARIO);  put32(&w, 4); put32(&w, sg->scenario);
    param_end(&w, at);

    at = param_begin(&w, X1E_AR_APM_IID, PARAM_CONTAINER_CONFIG);
    put32(&w, 1);
    put32(&w, c->id); put32(&w, 4);
    put32(&w, PROP_CONT_CAPS);   put32(&w, 8); put32(&w, 1); put32(&w, CONTAINER_GC);
    put32(&w, PROP_CONT_POS);    put32(&w, 4); put32(&w, c->position);
    put32(&w, PROP_CONT_STACK);  put32(&w, 4); put32(&w, STACK_BYTES);
    put32(&w, PROP_CONT_DOMAIN); put32(&w, 4); put32(&w, DOMAIN_ADSP);
    param_end(&w, at);

    at = param_begin(&w, X1E_AR_APM_IID, PARAM_MODULE_LIST);
    put32(&w, 1);
    put32(&w, sg->id); put32(&w, c->id); put32(&w, modules);
    for (unsigned i = 0; i < modules; ++i) {
        put32(&w, m[i].module);
        put32(&w, m[i].iid);
    }
    param_end(&w, at);

    at = param_begin(&w, X1E_AR_APM_IID, PARAM_MODULE_PROP);
    put32(&w, modules);
    for (unsigned i = 0; i < modules; ++i) {
        put32(&w, m[i].iid); put32(&w, 1);
        put32(&w, PROP_PORT_INFO); put32(&w, 8);
        put32(&w, m[i].inputs); put32(&w, m[i].outputs);
    }
    param_end(&w, at);

    at = param_begin(&w, X1E_AR_APM_IID, PARAM_MODULE_CONN);
    put32(&w, links);
    for (unsigned i = 0; i < links; ++i) {
        put32(&w, l[i].from); put32(&w, OUT_PORT);
        put32(&w, l[i].to);   put32(&w, IN_PORT);
    }
    param_end(&w, at);

    cmd_payload_end(&w, cmd);
    return finish(&w);
}

static void channel_map(W *w, uint16_t channels)
{
    if (channels == 4u) {
        /* Mainline Linux x1e80100.c (cf03e271fd): WSA_CODEC_DMA_RX_0 4-speaker order */
        static const uint8_t kMap4[4] = { 1u, 8u, 2u, 9u }; /* FL, LB, FR, RB */
        for (uint16_t i = 0; i < 4u; ++i) put8(w, kMap4[i]);
        return;
    }
    for (uint16_t i = 0; i < channels; ++i) put8(w, (uint32_t)(i + 1u));
}

static void pcm_output(W *w, uint32_t iid, const X1EArFormat *f, uint32_t interleaving)
{
    const uint32_t at = param_begin(w, iid, PARAM_PCM_OUTPUT);
    put32(w, 1u); /* DATA_FORMAT_FIXED_POINT */
    put32(w, MEDIA_PCM);
    put32(w, (16u + (uint32_t)f->channels + 3u) & ~3u);
    put16(w, f->bits);
    put16(w, 1u); /* endianness: little */
    put16(w, f->bits);
    put16(w, (uint16_t)(f->bits - 1u)); /* q_factor */
    put16(w, 1u); /* LSB aligned */
    put16(w, (uint16_t)interleaving);
    put16(w, 0u); /* num_channels padding / fmt */
    put16(w, f->channels);
    channel_map(w, f->channels);
    param_end(w, at);
}

static void mfc_output(W *w, uint32_t iid, const X1EArFormat *f)
{
    (void)w; (void)iid; (void)f;
}

uint32_t x1e_ar_open_speaker_device(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token)
{
    const Sg sg = { X1E_AR_SG_SPEAKER, PERF_LOW_LATENCY, DIR_TX, SCENARIO_PLAYBACK };
    const Container c = { X1E_AR_SG_SPEAKER, POS_STREAM };
    /* Compact 1-module device subgraph (CODEC_DMA_SINK directly fed by playback PCM_CNV) */
    const Module m[1] = { { X1E_AR_MOD_CODEC_DMA_SINK, X1E_AR_IID_SPK_DMA, 1, 0 } };
    return graph_open(out, cap, port, token, &sg, &c, m, 1, 0, 0);
}

uint32_t x1e_ar_config_speaker_device(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                                      const X1EArFormat *f, uint32_t channel_mask)
{
    W w;
    begin(&w, out, cap, port, X1E_AR_APM_IID, token, X1E_AR_OP_SET_CFG);
    const uint32_t cmd = cmd_payload_start(&w);

    uint32_t at = param_begin(&w, X1E_AR_IID_SPK_DMA, PARAM_HW_EP_MF);
    put32(&w, f->rate);
    put16(&w, f->bits);
    put16(&w, f->channels);
    put32(&w, 1u); /* DATA_FORMAT_FIXED_POINT */
    param_end(&w, at);

    at = param_begin(&w, X1E_AR_IID_SPK_DMA, PARAM_FRAME_SIZE_FACTOR);
    put32(&w, 1u);
    param_end(&w, at);

    at = param_begin(&w, X1E_AR_IID_SPK_DMA, PARAM_CODEC_DMA_INTF);
    put32(&w, LPAIF_WSA);
    put32(&w, CODEC_DMA_IDX_0);
    put32(&w, channel_mask);
    param_end(&w, at);

    at = param_begin(&w, X1E_AR_IID_SPK_DMA, PARAM_HW_EP_POWER_MODE);
    put32(&w, 0u);
    param_end(&w, at);

    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t x1e_ar_open_playback_stream(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token)
{
    const Sg sg = { X1E_AR_SG_PLAY, PERF_LOW_LATENCY, DIR_RX, SCENARIO_PLAYBACK };
    const Container c = { X1E_AR_SG_PLAY, POS_STREAM };
    const Module m[3] = {
        { X1E_AR_MOD_WR_SHMEM, X1E_AR_IID_PLAY_SHMEM, 0, 1 },
        { X1E_AR_MOD_PCM_DEC,  X1E_AR_IID_PLAY_DEC,   1, 1 },
        { X1E_AR_MOD_PCM_CNV,  X1E_AR_IID_PLAY_CNV,   1, 1 },
    };
    const Link l[3] = {
        { X1E_AR_IID_PLAY_SHMEM, X1E_AR_IID_PLAY_DEC },
        { X1E_AR_IID_PLAY_DEC,   X1E_AR_IID_PLAY_CNV },
        { X1E_AR_IID_PLAY_CNV,   X1E_AR_IID_SPK_DMA  },
    };
    return graph_open(out, cap, port, token, &sg, &c, m, 3, l, 3);
}

uint32_t x1e_ar_config_playback_stream(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                                       const X1EArFormat *f)
{
    W w;
    begin(&w, out, cap, port, X1E_AR_APM_IID, token, X1E_AR_OP_SET_CFG);
    const uint32_t cmd = cmd_payload_start(&w);
    pcm_output(&w, X1E_AR_IID_PLAY_DEC, f, INTERLEAVED);
    pcm_output(&w, X1E_AR_IID_PLAY_CNV, f, DEINTERLEAVED_UNPACKED);
    mfc_output(&w, X1E_AR_IID_PLAY_MFC, f);
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t x1e_ar_config_playback_shmem(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                                      const X1EArFormat *f)
{
    W w;
    begin(&w, out, cap, port, X1E_AR_IID_PLAY_SHMEM, token, X1E_AR_OP_SET_CFG);
    const uint32_t cmd = cmd_payload_start(&w);
    const uint32_t at = param_begin(&w, X1E_AR_IID_PLAY_SHMEM, PARAM_MEDIA_FORMAT);
    /* Mainline Linux audioreach.c (394e1d6c5e): payload_size = struct_size(payload_media_fmt_pcm, channel_mapping, ch) */
    put32(&w, 1u); put32(&w, MEDIA_PCM); put32(&w, 16u + (uint32_t)f->channels);
    put32(&w, f->rate);
    put16(&w, f->bits); put16(&w, 1); put16(&w, f->bits); put16(&w, f->bits - 1u); put16(&w, 1);
    put16(&w, f->channels);
    channel_map(&w, f->channels);
    param_end(&w, at);
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t x1e_ar_open_mic_device(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token)
{
    const Sg sg = { X1E_AR_SG_MIC, PERF_LOW_LATENCY, DIR_TX, SCENARIO_RECORD };
    const Container c = { X1E_AR_SG_MIC, POS_GLOBAL_DEV };
    const Module m[1] = { { X1E_AR_MOD_CODEC_DMA_SOURCE, X1E_AR_IID_MIC_DMA, 0, 1 } };
    return graph_open(out, cap, port, token, &sg, &c, m, 1, 0, 0);
}

uint32_t x1e_ar_config_mic_device(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                                  const X1EArFormat *f, uint32_t channel_mask)
{
    W w;
    begin(&w, out, cap, port, X1E_AR_APM_IID, token, X1E_AR_OP_SET_CFG);
    const uint32_t cmd = cmd_payload_start(&w);

    uint32_t at = param_begin(&w, X1E_AR_IID_MIC_DMA, PARAM_HW_EP_MF);
    put32(&w, f->rate);
    put16(&w, f->bits);
    put16(&w, f->channels);
    put32(&w, 1u); /* DATA_FORMAT_FIXED_POINT */
    param_end(&w, at);

    at = param_begin(&w, X1E_AR_IID_MIC_DMA, PARAM_FRAME_SIZE_FACTOR);
    put32(&w, 1u);
    param_end(&w, at);

    at = param_begin(&w, X1E_AR_IID_MIC_DMA, PARAM_CODEC_DMA_INTF);
    put32(&w, LPAIF_VA);
    put32(&w, CODEC_DMA_IDX_0);
    put32(&w, channel_mask);
    param_end(&w, at);

    at = param_begin(&w, X1E_AR_IID_MIC_DMA, PARAM_HW_EP_POWER_MODE);
    put32(&w, 0u);
    param_end(&w, at);

    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t x1e_ar_open_capture_stream(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token)
{
    const Sg sg = { X1E_AR_SG_CAPTURE, PERF_LOW_LATENCY, DIR_TX, SCENARIO_RECORD };
    const Container c = { X1E_AR_SG_CAPTURE, POS_GLOBAL_DEV };
    const Module m[3] = {
        { X1E_AR_MOD_PCM_CNV,  X1E_AR_IID_CAP_CNV,   1, 1 },
        { X1E_AR_MOD_PCM_ENC,  X1E_AR_IID_CAP_ENC,   1, 1 },
        { X1E_AR_MOD_RD_SHMEM, X1E_AR_IID_CAP_SHMEM, 1, 0 },
    };
    const Link l[3] = {
        { X1E_AR_IID_MIC_DMA, X1E_AR_IID_CAP_CNV   },
        { X1E_AR_IID_CAP_CNV, X1E_AR_IID_CAP_ENC   },
        { X1E_AR_IID_CAP_ENC, X1E_AR_IID_CAP_SHMEM },
    };
    return graph_open(out, cap, port, token, &sg, &c, m, 3, l, 3);
}

uint32_t x1e_ar_config_capture_stream(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                                      const X1EArFormat *f)
{
    W w;
    begin(&w, out, cap, port, X1E_AR_APM_IID, token, X1E_AR_OP_SET_CFG);
    const uint32_t cmd = cmd_payload_start(&w);
    pcm_output(&w, X1E_AR_IID_CAP_CNV, f, INTERLEAVED);
    pcm_output(&w, X1E_AR_IID_CAP_ENC, f, INTERLEAVED);
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t x1e_ar_graph_cmd(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                          uint32_t opcode, uint32_t sg)
{
    W w;
    begin(&w, out, cap, port, X1E_AR_APM_IID, token, opcode);
    const uint32_t cmd = cmd_payload_start(&w);
    const uint32_t at = param_begin(&w, X1E_AR_APM_IID, PARAM_SG_LIST);
    put32(&w, 1); put32(&w, sg);
    param_end(&w, at);
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t x1e_ar_mem_map(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                        uint64_t address, uint32_t bytes)
{
    W w;
    begin(&w, out, cap, port, X1E_AR_APM_IID, token, X1E_AR_OP_MEM_MAP);
    put16(&w, 3); put16(&w, 1); put32(&w, 0);
    put32(&w, (uint32_t)address);
    put32(&w, (uint32_t)(address >> 32));
    put32(&w, (bytes + 4095u) & ~4095u);
    pad_to(&w, w.n + CMD_HEADER);
    return finish(&w);
}

uint32_t x1e_ar_mem_unmap(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token, uint32_t handle)
{
    W w;
    begin(&w, out, cap, port, X1E_AR_APM_IID, token, X1E_AR_OP_MEM_UNMAP);
    put32(&w, handle);
    pad_to(&w, w.n + CMD_HEADER);
    return finish(&w);
}

uint32_t x1e_ar_write(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                      uint64_t address, uint32_t handle, uint32_t bytes)
{
    W w;
    begin(&w, out, cap, port, X1E_AR_IID_PLAY_SHMEM, token, X1E_AR_OP_WRITE);
    put32(&w, (uint32_t)address); put32(&w, (uint32_t)(address >> 32));
    put32(&w, handle); put32(&w, bytes);
    put32(&w, 0); put32(&w, 0); put32(&w, 0);
    put32(&w, 0); put32(&w, 0); put32(&w, 0); put32(&w, 0);
    return finish(&w);
}

uint32_t x1e_ar_read(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                     uint64_t address, uint32_t handle, uint32_t bytes)
{
    W w;
    begin(&w, out, cap, port, X1E_AR_IID_CAP_SHMEM, token, X1E_AR_OP_READ);
    put32(&w, (uint32_t)address); put32(&w, (uint32_t)(address >> 32));
    put32(&w, handle); put32(&w, bytes);
    put32(&w, 0); put32(&w, 0); put32(&w, 0); put32(&w, 0);
    return finish(&w);
}

uint32_t x1e_ar_prm_clock(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                          uint32_t clock_id, uint32_t hz, uint32_t attribute)
{
    W w;
    begin(&w, out, cap, port, X1E_AR_PRM_IID, token, hz ? X1E_AR_OP_PRM_REQUEST : X1E_AR_OP_PRM_RELEASE);
    const uint32_t cmd = cmd_payload_start(&w);
    const uint32_t at = param_begin(&w, X1E_AR_PRM_IID, 0x0800102Cu);
    put32(&w, 1);
    put32(&w, clock_id);
    if (hz) {
        put32(&w, hz);
        put32(&w, attribute);
        put32(&w, 0);
    }
    set32(&w, at + 8u, w.n - at - PARAM_HEADER);
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t x1e_ar_prm_vote(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                         uint32_t block, int enable)
{
    W w;
    begin(&w, out, cap, port, X1E_AR_PRM_IID, token, enable ? X1E_AR_OP_PRM_REQUEST : X1E_AR_OP_PRM_RELEASE);
    const uint32_t cmd = cmd_payload_start(&w);
    const uint32_t at = param_begin(&w, X1E_AR_PRM_IID, 0x08001032u);
    put32(&w, block);
    set32(&w, at + 8u, w.n - at - PARAM_HEADER);
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

int x1e_ar_parse(const uint8_t *in, uint32_t length, X1EArAnswer *a)
{
    X1EGprPacket p;
    if (!a) return X1EArBad;
    for (unsigned i = 0; i < sizeof(*a); ++i) ((uint8_t *)a)[i] = 0;
    if (x1e_gpr_decode(in, length, &p) != X1EGprOk) return X1EArBad;
    a->opcode = p.opcode;
    a->token = p.token;
    a->src_port = p.src_port;
    const uint8_t *d = p.payload;
    switch (p.opcode) {
    case X1E_GPR_OP_BASIC_RESULT:
        if (p.payload_bytes < 8u) return X1EArBad;
        a->result_opcode = le32(d);
        a->status = le32(d + 4u);
        return X1EArBasicResult;
    case X1E_AR_OP_PRM_REQUEST_DONE:
    case X1E_AR_OP_PRM_RELEASE_DONE:
        if (p.payload_bytes < 4u) return X1EArBad;
        a->status = le32(d + (p.payload_bytes >= 8u ? 4u : 0u));
        return X1EArPrmDone;
    case X1E_GPR_OP_APM_SPF_STATE:
        if (p.payload_bytes < 4u) return X1EArBad;
        a->status = le32(d);
        return X1EArFrameworkState;
    case X1E_AR_OP_MEM_MAP_DONE:
        if (p.payload_bytes < 4u) return X1EArBad;
        a->handle = le32(d);
        return X1EArMapped;
    case X1E_AR_OP_WRITE_DONE:
        if (p.payload_bytes < 16u) return X1EArBad;
        a->address = le32(d) | ((uint64_t)le32(d + 4u) << 32);
        a->handle = le32(d + 8u);
        a->status = le32(d + 12u);
        return X1EArWriteDone;
    case X1E_AR_OP_READ_DONE:
        if (p.payload_bytes < 20u) return X1EArBad;
        a->status = le32(d);
        a->address = le32(d + 4u) | ((uint64_t)le32(d + 8u) << 32);
        a->handle = le32(d + 12u);
        a->data_bytes = le32(d + 16u);
        return X1EArReadDone;
    default:
        return X1EArUnknown;
    }
}
