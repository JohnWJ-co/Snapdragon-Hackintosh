/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for X1EGpr + X1EAudioReach packet builders & parsers (ASan/UBSan). */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "X1EGpr.h"
#include "X1EAudioReach.h"

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

int main(void)
{
    uint8_t pkt[X1E_GPR_MAX_PACKET];
    X1EGprPacket dec;
    X1EArFormat f2 = { 48000u, 16u, 2u };
    X1EArFormat f4 = { 48000u, 16u, 4u };
    uint32_t n;

    /* 1. Playback graph open/config packets fit in 1 GLINK 512B intent and decode cleanly */
    n = x1e_ar_open_speaker_device(pkt, sizeof(pkt), 0x2001u, 1u);
    assert(n > 24u && n <= 512u);
    assert(x1e_gpr_decode(pkt, n, &dec) == X1EGprOk && dec.opcode == X1E_AR_OP_GRAPH_OPEN && dec.dst_port == X1E_AR_APM_IID);
    printf("  open_speaker_device:   %u bytes OK\n", n);

    n = x1e_ar_config_speaker_device(pkt, sizeof(pkt), 0x2001u, 2u, &f2, 0x3u);
    assert(n > 24u && n <= 512u);
    assert(x1e_gpr_decode(pkt, n, &dec) == X1EGprOk && dec.opcode == X1E_AR_OP_SET_CFG);
    printf("  config_speaker_device: %u bytes OK\n", n);

    n = x1e_ar_open_playback_stream(pkt, sizeof(pkt), 0x2001u, 3u);
    assert(n > 24u && n <= 512u);
    assert(x1e_gpr_decode(pkt, n, &dec) == X1EGprOk && dec.opcode == X1E_AR_OP_GRAPH_OPEN);
    printf("  open_playback_stream:  %u bytes OK\n", n);

    n = x1e_ar_config_playback_stream(pkt, sizeof(pkt), 0x2001u, 4u, &f2);
    assert(n > 24u && n <= 512u);
    assert(x1e_gpr_decode(pkt, n, &dec) == X1EGprOk && dec.opcode == X1E_AR_OP_SET_CFG);
    printf("  config_playback_stream:%u bytes OK\n", n);

    n = x1e_ar_config_playback_shmem(pkt, sizeof(pkt), 0x2001u, 5u, &f2);
    assert(n > 24u && n <= 512u);
    assert(x1e_gpr_decode(pkt, n, &dec) == X1EGprOk && dec.dst_port == X1E_AR_IID_PLAY_SHMEM);
    /* GPR(24) + CMD(16) + PARAM_HDR(16) + MEDIA_FMT(12) + PCM(16) + CHMAP(2) + PAD(2) = 88 */
    assert(n == 88u);
    assert(pkt[48] == 32u && pkt[49] == 0u); /* param_size == 32 */
    assert(pkt[64] == 18u && pkt[65] == 0u); /* media_format.payload_size == 16 + 2 == 18 */
    assert(pkt[84] == 1u && pkt[85] == 2u);  /* 2ch FL, FR */
    printf("  config_playback_shmem(2ch): %u bytes OK\n", n);

    /* 1b. 4-channel Yoga Slim 7x speaker playback checks (FL, LB, FR, RB + exact SHMEM payload_size) */
    n = x1e_ar_config_speaker_device(pkt, sizeof(pkt), 0x2001u, 20u, &f4, 0xFu);
    assert(n > 24u && n <= 512u);
    assert(x1e_gpr_decode(pkt, n, &dec) == X1EGprOk && dec.opcode == X1E_AR_OP_SET_CFG);

    n = x1e_ar_config_playback_stream(pkt, sizeof(pkt), 0x2001u, 21u, &f4);
    assert(n > 24u && n <= 512u);
    assert(x1e_gpr_decode(pkt, n, &dec) == X1EGprOk && dec.opcode == X1E_AR_OP_SET_CFG);
    /* Two 48-byte PARAM_PCM_OUTPUT blocks starting at offset 40 and offset 88; channel_map at +44 inside each */
    assert(n == 136u);
    assert(pkt[40 + 44] == 1u && pkt[40 + 45] == 8u && pkt[40 + 46] == 2u && pkt[40 + 47] == 9u);
    assert(pkt[88 + 44] == 1u && pkt[88 + 45] == 8u && pkt[88 + 46] == 2u && pkt[88 + 47] == 9u);
    printf("  config_playback_stream(4ch): %u bytes map=[1,8,2,9] OK\n", n);

    n = x1e_ar_config_playback_shmem(pkt, sizeof(pkt), 0x2001u, 22u, &f4);
    assert(n == 88u);
    assert(x1e_gpr_decode(pkt, n, &dec) == X1EGprOk && dec.dst_port == X1E_AR_IID_PLAY_SHMEM);
    assert(pkt[48] == 32u && pkt[49] == 0u); /* param_size == 32 */
    assert(pkt[64] == 20u && pkt[65] == 0u); /* media_format.payload_size == 16 + 4 == 20 (linux 394e1d6c5e) */
    assert(pkt[84] == 1u && pkt[85] == 8u && pkt[86] == 2u && pkt[87] == 9u); /* FL, LB, FR, RB */
    printf("  config_playback_shmem(4ch): %u bytes payload_size=20 map=[1,8,2,9] OK\n", n);

    /* 2. Capture graph open/config packets */
    n = x1e_ar_open_mic_device(pkt, sizeof(pkt), 0x2001u, 6u);
    assert(n > 24u && n <= 512u);
    assert(x1e_gpr_decode(pkt, n, &dec) == X1EGprOk && dec.opcode == X1E_AR_OP_GRAPH_OPEN);
    printf("  open_mic_device:       %u bytes OK\n", n);

    n = x1e_ar_config_mic_device(pkt, sizeof(pkt), 0x2001u, 7u, &f2, 0x3u);
    assert(n > 24u && n <= 512u);
    assert(x1e_gpr_decode(pkt, n, &dec) == X1EGprOk && dec.opcode == X1E_AR_OP_SET_CFG);
    printf("  config_mic_device:     %u bytes OK\n", n);

    n = x1e_ar_open_capture_stream(pkt, sizeof(pkt), 0x2001u, 8u);
    assert(n > 24u && n <= 512u);
    assert(x1e_gpr_decode(pkt, n, &dec) == X1EGprOk && dec.opcode == X1E_AR_OP_GRAPH_OPEN);
    printf("  open_capture_stream:   %u bytes OK\n", n);

    n = x1e_ar_config_capture_stream(pkt, sizeof(pkt), 0x2001u, 9u, &f2);
    assert(n > 24u && n <= 512u);
    assert(x1e_gpr_decode(pkt, n, &dec) == X1EGprOk && dec.opcode == X1E_AR_OP_SET_CFG);
    printf("  config_capture_stream: %u bytes OK\n", n);

    /* 3. Lifecycle, map, data, PRM */
    n = x1e_ar_graph_cmd(pkt, sizeof(pkt), 0x2001u, 10u, X1E_AR_OP_GRAPH_PREPARE, X1E_AR_SG_SPEAKER);
    assert(n > 24u && n <= 512u);
    n = x1e_ar_mem_map(pkt, sizeof(pkt), 0x2001u, 11u, 0x18D800000ULL, 65536u);
    assert(n > 24u && n <= 512u);
    n = x1e_ar_write(pkt, sizeof(pkt), 0x2001u, 12u, 0x18D800000ULL, 0x42u, 1920u);
    assert(n > 24u && n <= 512u);
    n = x1e_ar_read(pkt, sizeof(pkt), 0x2001u, 13u, 0x18D810000ULL, 0x42u, 1920u);
    assert(n > 24u && n <= 512u);
    n = x1e_ar_prm_vote(pkt, sizeof(pkt), X1E_AR_PRM_IID, 14u, X1E_AR_HW_MACRO, 1);
    assert(n > 24u && n <= 512u);
    n = x1e_ar_prm_clock(pkt, sizeof(pkt), X1E_AR_PRM_IID, 15u, X1E_AR_CLK_WSA_CORE_MCLK, 19200000u, 1u);
    assert(n > 24u && n <= 512u);

    /* 4. Parse synthetic answers */
    uint8_t pl[56] = {0};
    X1EGprPacket rp = { .dst_domain = X1E_GPR_DOMAIN_APPS, .src_domain = X1E_GPR_DOMAIN_ADSP,
                        .src_port = X1E_AR_APM_IID, .dst_port = 0x2001u, .token = 11u,
                        .opcode = X1E_AR_OP_MEM_MAP_DONE };
    put32(pl, 0x12345678u);
    n = x1e_gpr_encode(pkt, sizeof(pkt), &rp, pl, 4u);
    X1EArAnswer ans;
    assert(x1e_ar_parse(pkt, n, &ans) == X1EArMapped && ans.handle == 0x12345678u && ans.token == 11u);

    rp.opcode = X1E_AR_OP_READ_DONE;
    rp.token = 13u;
    put32(pl + 0, 0u);
    put32(pl + 4, 0x8D810000u);
    put32(pl + 8, 1u);
    put32(pl + 12, 0x12345678u);
    put32(pl + 16, 1920u);
    n = x1e_gpr_encode(pkt, sizeof(pkt), &rp, pl, sizeof(pl));
    assert(x1e_ar_parse(pkt, n, &ans) == X1EArReadDone && ans.data_bytes == 1920u && ans.address == 0x18D810000ULL);
    X1EArAnswer timestamped;
    put32(pl + 20, 0xfedcba99u);
    put32(pl + 24, 0x12345678u);
    put32(pl + 28, 0x80000000u);
    put32(pl + 32, 1u);
    n = x1e_gpr_encode(pkt, sizeof(pkt), &rp, pl, sizeof(pl));
    assert(x1e_ar_parse(pkt, n, &timestamped) == X1EArReadDone);
    assert(memcmp(&ans, &timestamped, sizeof(ans)) == 0);
    n = x1e_gpr_encode(pkt, sizeof(pkt), &rp, pl, 16u);
    assert(x1e_ar_parse(pkt, n, &timestamped) == X1EArBad);

    printf("ALL X1E AUDIOREACH HOST TESTS PASSED!\n");
    return 0;
}
