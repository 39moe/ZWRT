/* SPDX-License-Identifier: GPL-2.0-only */
/* On-board STAR SG350H zero-libm CLI for `znp-hw-dump` & `ZNP2` container verifier (Pure C11) */
#include "znp_hw_dump.h"
#include "znp_oem_decode.h"
#include "znp2_loader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int cmd_verify_znp2(const char *path)
{
    FILE *fp = fopen(path, "rb");
    long sz;
    uint8_t *buf;
    uint32_t stored_crc;
    uint16_t sec_cnt, hook_cnt;
    int rc;

    if (!fp) {
        fprintf(stderr, "znp-hw-dump: failed to open %s\n", path);
        return 1;
    }
    if (fseek(fp, 0, SEEK_END) != 0 || (sz = ftell(fp)) < 32L || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return 1;
    }
    buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(fp);
        return 1;
    }
    if (fread(buf, 1U, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return 1;
    }
    fclose(fp);

    /* Full structural + FG-27 CRC32 + FG-33 overlap + FG-34 per-chip hook target validation */
    rc = znp2_validate_package(buf, (size_t)sz);
    if (rc != ZNP2_ERR_OK) {
        fprintf(stderr, "znp-hw-dump: ZNP2 package rejected (%d)\n", rc);
        free(buf);
        return 2;
    }
    stored_crc = (uint32_t)buf[24] | ((uint32_t)buf[25] << 8U) |
                 ((uint32_t)buf[26] << 16U) | ((uint32_t)buf[27] << 24U);
    sec_cnt = (uint16_t)((uint16_t)buf[12] | ((uint16_t)buf[13] << 8U));
    hook_cnt = (uint16_t)((uint16_t)buf[14] | ((uint16_t)buf[15] << 8U));
    printf("{\"znp2_file\":\"%s\",\"bytes\":%ld,\"sections\":%u,\"hooks\":%u,\"crc32\":\"0x%08x\",\"status\":\"VALID\"}\n",
           path, sz, (unsigned int)sec_cnt, (unsigned int)hook_cnt, stored_crc);
    free(buf);
    return 0;
}

static int cmd_decode_sdt_all(int is_132)
{
    char line[256];
    for (unsigned int sdt = 0; sdt < 128U; ++sdt) {
        if (znp_decode_sdt_summary(is_132, (uint8_t)sdt, line, sizeof(line)) > 0)
            printf("%s\n", line);
    }
    return 0;
}

static int cmd_dump_snapshot_file(const char *path)
{
    FILE *fp = fopen(path, "rb");
    static struct znp_hw_snapshot snap;
    static char json[8192];

    if (!fp) {
        fprintf(stderr, "znp-hw-dump: cannot open snapshot %s\n", path);
        return 1;
    }
    if (fread(&snap, 1U, sizeof(snap), fp) != sizeof(snap)) {
        fclose(fp);
        fprintf(stderr, "znp-hw-dump: truncated binary snapshot\n");
        return 1;
    }
    fclose(fp);

    if (znp_hwdump_format_json(&snap, json, sizeof(json)) <= 0) {
        fprintf(stderr, "znp-hw-dump: invalid snapshot magic or geometry\n");
        return 2;
    }
    printf("%s\n", json);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "--verify-znp2") == 0)
        return cmd_verify_znp2(argv[2]);
    if (argc >= 2 && strcmp(argv[1], "--sdt-133") == 0)
        return cmd_decode_sdt_all(0);
    if (argc >= 2 && strcmp(argv[1], "--sdt-132") == 0)
        return cmd_decode_sdt_all(1);
    if (argc >= 3 && strcmp(argv[1], "--snapshot") == 0)
        return cmd_dump_snapshot_file(argv[2]);

    printf("Usage: znp-hw-dump [--verify-znp2 <file.znp2> | --sdt-133 | --sdt-132 | --snapshot <raw.znph>]\n");
    return 0;
}
