/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * On-Board Pure-C11 Zero-libm `< 512 B`-Stack CLI for Scheme-A `libznpa` & `ZFP 5.0` (`znp-oem-ctl`)
 * Supports:
 *   `--selftest`
 *   `plcr <cir_bps> <pir_bps> [burst_ms]`
 *   `fastkey-v4 <vid> <proto> <saddr_hex> <daddr_hex> <sport> <dport>`
 *   `encap-check <l2_off> <pkt_len> <delta_bytes> [mtu_limit]`
 *   `faststat-delta <hw_pkts> <hw_bytes> <base_pkts> <base_bytes>`
 */
#include "znpa_zfp5.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct znpa_zcam_table g_selftest_ztbl;
static struct znpa_zfp5_ext_pool g_selftest_pool;
static struct znpa_woe_port_state g_selftest_woe;

static uint16_t cpu_to_be16_u16(uint16_t v)
{
    uint16_t out;
    uint8_t *p = (uint8_t *)&out;
    p[0] = (uint8_t)((v >> 8U) & 0xffU);
    p[1] = (uint8_t)(v & 0xffU);
    return out;
}

static uint32_t cpu_to_be32_u32(uint32_t v)
{
    uint32_t out;
    uint8_t *p = (uint8_t *)&out;
    p[0] = (uint8_t)((v >> 24U) & 0xffU);
    p[1] = (uint8_t)((v >> 16U) & 0xffU);
    p[2] = (uint8_t)((v >> 8U) & 0xffU);
    p[3] = (uint8_t)(v & 0xffU);
    return out;
}

static int run_onboard_selftest(void)
{
    struct znpa_plcr_hw_cfg pcfg;
    struct znpa_zfp5_encap_decision edec;
    uint8_t key[16], resp[32], row32[32], row64[64];
    uint16_t udp_out = 0U, slot = 0U, tok = 0U;
    uint8_t gen4 = 0U;
    uint32_t pay24 = 0U;
    uint64_t bp = 100ULL, bb = 1000ULL, dp = 0ULL, db = 0ULL;

    /* 1. FG-55 IPv6 UDP zero-checksum rejection */
    if (znpa_rfc1624_apply_udp_ex(0x0000U, 0x1234U, 1, &udp_out) != ZNPA_ERR_INVAL)
        return 1;
    /* 2. FG-56 FAST_MULTI half_delta != 0 -> -EMSGSIZE -> FAST_FULL (0xe0) */
    znpa_build_fast_key_ipv4(100U, 6U, cpu_to_be32_u32(0xc0a8010aU),
                             cpu_to_be32_u32(0x08080808U),
                             cpu_to_be16_u16(8080U), cpu_to_be16_u16(443U), key);
    memset(resp, 0, sizeof(resp));
    if (znpa_pack_fast_multi32(key, resp, 10U, row32) != ZNPA_OK || row32[31] != ZNPA_FAST_MULTI_FOOTER)
        return 2;
    resp[16] = 4U;
    if (znpa_pack_fast_multi32(key, resp, 10U, row32) != ZNPA_ERR_MSGSIZE)
        return 3;
    if (znpa_pack_fast_full64(key, resp, 10U, row64) != ZNPA_OK || row64[63] != ZNPA_FAST_FULL_FOOTER)
        return 4;
    /* 3. FG-56 Atomic ZCAM saturation conservation */
    znpa_zcam_init(&g_selftest_ztbl, 4U);
    for (uint32_t i = 1U; i <= 24U; ++i) {
        uint8_t k[16];
        memset(k, 0, sizeof(k));
        k[0] = (uint8_t)i;
        k[7] = (uint8_t)(i * 73U);
        (void)znpa_zcam_plan_insert_atomic(&g_selftest_ztbl, k, i, 100U, 300U);
    }
    if (g_selftest_ztbl.active_count == 0U || g_selftest_ztbl.active_count > 16U)
        return 5;
    /* 4. FG-57 344,064,000 Hz (44,041 bps/token) CIR454 benchmark */
    if (znpa_plcr_compile_rate_bps(20000000ULL, 100000000ULL, 10U, &pcfg) != ZNPA_OK ||
        pcfg.unit_bps != 44041U || pcfg.cir_tokens != 454U || pcfg.pir_tokens != 2270U)
        return 6;
    /* 5. FG-67 Paired-Gen4 cold-boot VALID=0 guard + publish/teardown */
    if (znpa_zfp5_pool_init(&g_selftest_pool, 64U) != ZNPA_OK ||
        znpa_zfp5_sim_lookup(&g_selftest_pool, 0U, 0U, 0U, &pay24) != ZNPA_ERR_ENOENT ||
        znpa_zfp5_flow_publish(&g_selftest_pool, NULL, 1U, 2U, 0x00abc1U, NULL, 1U, &slot, &gen4) != ZNPA_OK ||
        znpa_zfp5_sim_lookup(&g_selftest_pool, slot, 2U, gen4, &pay24) != ZNPA_OK ||
        pay24 != 0x00abc1U ||
        znpa_zfp5_flow_teardown_batch(&g_selftest_pool, NULL, &slot, 1U) != ZNPA_OK)
        return 7;
    /* 6. FG-66 Encap headroom/MTU & FG-69 FAST_STAT reset guard & FG-68 WOE TKPLA deferral */
    if (znpa_zfp5_check_encap_bounds(8U, 1400U, 12U, 1500U, &edec) != ZNPA_ERR_MSGSIZE ||
        znpa_fast_stat_read_delta(50ULL, 1000ULL, &bp, &bb, &dp, &db) != ZNPA_ERR_IO ||
        znpa_woe_port_init(&g_selftest_woe, 0U, 1U) != ZNPA_OK ||
        znpa_woe_alloc_token(&g_selftest_woe, &tok) != ZNPA_OK ||
        znpa_woe_on_tx_free(&g_selftest_woe, tok) != ZNPA_ERR_AGAIN ||
        znpa_woe_bind_tkpla_pa(&g_selftest_woe, tok) != ZNPA_OK ||
        g_selftest_woe.free_count != 4096U)
        return 8;

    printf("{\"znp_oem_ctl_selftest\":\"PASS\",\"unit_bps\":%u,\"cir20m_tokens\":%u,"
           "\"pir100m_tokens\":%u,\"zcam_active\":%u,\"zfp5_plugins\":%u,\"woe_b1_tokens\":%u}\n",
           pcfg.unit_bps, pcfg.cir_tokens, pcfg.pir_tokens,
           g_selftest_ztbl.active_count, ZNP_ZFP5_SUITE_PLUGIN_COUNT,
           g_selftest_woe.free_count);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0)
        return run_onboard_selftest();

    if (argc >= 4 && strcmp(argv[1], "plcr") == 0) {
        struct znpa_plcr_hw_cfg cfg;
        uint64_t cir = strtoull(argv[2], NULL, 0);
        uint64_t pir = strtoull(argv[3], NULL, 0);
        uint32_t burst = (argc >= 5) ? (uint32_t)strtoul(argv[4], NULL, 0) : 10U;

        if (znpa_plcr_compile_rate_bps(cir, pir, burst, &cfg) != ZNPA_OK) {
            fprintf(stderr, "znp-oem-ctl: invalid plcr rate parameters\n");
            return 22;
        }
        printf("{\"crystal_hz\":344064000,\"time_count\":%u,\"unit_bps\":%u,"
               "\"cir_tokens\":%u,\"pir_tokens\":%u,\"cbs_bytes\":%u,\"pbs_bytes\":%u}\n",
               cfg.time_count, cfg.unit_bps, cfg.cir_tokens, cfg.pir_tokens,
               cfg.cbs_bytes, cfg.pbs_bytes);
        return 0;
    }

    if (argc >= 5 && strcmp(argv[1], "encap-check") == 0) {
        struct znpa_zfp5_encap_decision dec;
        uint8_t l2_off = (uint8_t)strtoul(argv[2], NULL, 0);
        uint16_t plen = (uint16_t)strtoul(argv[3], NULL, 0);
        uint8_t delta = (uint8_t)strtoul(argv[4], NULL, 0);
        uint16_t mtu = (argc >= 6) ? (uint16_t)strtoul(argv[5], NULL, 0) : 1500U;
        int rc = znpa_zfp5_check_encap_bounds(l2_off, plen, delta, mtu, &dec);

        printf("{\"rc\":%d,\"action\":\"%s\",\"new_l2_off\":%u,\"new_pkt_len\":%u,"
               "\"dst_port\":%u,\"qid\":%u}\n",
               rc, (dec.action == ZNPA_ENCAP_ACTION_HW_ENCAP) ? "hw_encap" : "punt_cpu",
               dec.new_l2_off, dec.new_pkt_len, dec.dst_port, dec.qid);
        return (rc == ZNPA_OK) ? 0 : 90;
    }

    if (argc >= 6 && strcmp(argv[1], "faststat-delta") == 0) {
        uint64_t hp = strtoull(argv[2], NULL, 0);
        uint64_t hb = strtoull(argv[3], NULL, 0);
        uint64_t bp = strtoull(argv[4], NULL, 0);
        uint64_t bb = strtoull(argv[5], NULL, 0);
        uint64_t dp = 0ULL, db = 0ULL;
        int rc = znpa_fast_stat_read_delta(hp, hb, &bp, &bb, &dp, &db);

        printf("{\"rc\":%d,\"delta_pkts\":%" PRIu64 ",\"delta_bytes\":%" PRIu64 "}\n",
               rc, dp, db);
        return (rc == ZNPA_OK) ? 0 : 5;
    }

    if (argc >= 8 && strcmp(argv[1], "fastkey-v4") == 0) {
        uint8_t key[16];
        uint16_t vid = (uint16_t)strtoul(argv[2], NULL, 0);
        uint8_t proto = (uint8_t)strtoul(argv[3], NULL, 0);
        uint32_t saddr = (uint32_t)strtoul(argv[4], NULL, 0);
        uint32_t daddr = (uint32_t)strtoul(argv[5], NULL, 0);
        uint16_t sport = (uint16_t)strtoul(argv[6], NULL, 0);
        uint16_t dport = (uint16_t)strtoul(argv[7], NULL, 0);

        znpa_build_fast_key_ipv4(vid, proto, cpu_to_be32_u32(saddr),
                                 cpu_to_be32_u32(daddr), cpu_to_be16_u16(sport),
                                 cpu_to_be16_u16(dport), key);
        for (size_t i = 0U; i < 16U; ++i)
            printf("%02x", key[i]);
        printf("\n");
        return 0;
    }

    fprintf(stderr,
            "Usage: znp-oem-ctl --selftest | plcr <cir_bps> <pir_bps> [burst_ms] | "
            "encap-check <l2_off> <pkt_len> <delta> [mtu] | "
            "faststat-delta <hw_p> <hw_b> <base_p> <base_b> | "
            "fastkey-v4 <vid> <proto> <saddr_hex> <daddr_hex> <sport> <dport>\n");
    return 1;
}
