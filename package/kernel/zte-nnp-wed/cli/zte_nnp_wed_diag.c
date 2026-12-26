// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte_nnp_wed_diag.c — `L3` On-Board Forensics & Verification CLI (`zte-nnp-wed-diag`)
 * for ZWRT Slot C `kmod-zte-nnp-wed` (`v3.0`).
 *
 * Interfaces cleanly with `/sys/kernel/debug/zte_nnp_wed/`:
 *   - `status`             : Print WOE lease, per-band ring/token/SER/MLO counters
 *   - `mlo_ba_table`       : Print `NPPT+0x18000` `0x3e` ECO check, `TU_TIME`, 32 BAIDs
 *   - `conservation_check` : Verify `EQ2` (TX Token) & `EQ3` (`4032` RX Slab) invariants
 *   - `clamp [0|1]`        : Query or toggle EHT `<= 256` `ADDBA Resp` window clamping
 *   - `ser <L1|L0.5|GC>`   : Trigger live L1/L0.5 SER recovery or Quarantine GC
 *   - `--self-test`        : Run built-in mock-debugfs regression self-test
 *
 * Stack discipline: every function maintains `< 512 B` AArch64 stack frame.
 */
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DEFAULT_DBG_ROOT "/sys/kernel/debug/zte_nnp_wed"
#define DIAG_IO_CAP      16384U

static int open_debugfs_node(const char *root, const char *node, int flags)
{
	char path[256];
	int n;

	n = snprintf(path, sizeof(path), "%s/%s", root, node);
	if (n < 0 || (size_t)n >= sizeof(path)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	return open(path, flags);
}

static char *read_node_alloc(const char *root, const char *node)
{
	char *buf;
	int fd;
	ssize_t n;
	size_t off = 0U;

	fd = open_debugfs_node(root, node, O_RDONLY);
	if (fd < 0)
		return NULL;

	buf = calloc(1U, DIAG_IO_CAP);
	if (!buf) {
		close(fd);
		return NULL;
	}

	while (off < DIAG_IO_CAP - 1U) {
		n = read(fd, buf + off, DIAG_IO_CAP - 1U - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			close(fd);
			return NULL;
		}
		if (n == 0)
			break;
		off += (size_t)n;
	}
	buf[off] = '\0';
	close(fd);
	return buf;
}

static int write_node_str(const char *root, const char *node, const char *val)
{
	int fd;
	size_t len = strlen(val);
	ssize_t w;

	fd = open_debugfs_node(root, node, O_WRONLY | O_TRUNC);
	if (fd < 0)
		return -1;
	w = write(fd, val, len);
	close(fd);
	return (w == (ssize_t)len) ? 0 : -1;
}

static int create_mock_node(const char *root, const char *node, const char *txt)
{
	char path[256];
	FILE *fp;
	int n;

	n = snprintf(path, sizeof(path), "%s/%s", root, node);
	if (n < 0 || (size_t)n >= sizeof(path))
		return -1;
	fp = fopen(path, "w");
	if (!fp)
		return -1;
	fputs(txt, fp);
	fclose(fp);
	return 0;
}

static void unlink_mock_node(const char *root, const char *node)
{
	char path[256];
	int n;

	n = snprintf(path, sizeof(path), "%s/%s", root, node);
	if (n > 0 && (size_t)n < sizeof(path))
		unlink(path);
}

static int cmd_print_node(const char *root, const char *node)
{
	char *buf = read_node_alloc(root, node);

	if (!buf) {
		fprintf(stderr, "zte-nnp-wed-diag: cannot read %s/%s: %s\n",
			root, node, strerror(errno));
		return 1;
	}
	fputs(buf, stdout);
	free(buf);
	return 0;
}

static int cmd_conservation(const char *root, bool quiet)
{
	char *buf = read_node_alloc(root, "conservation_check");
	bool eq2_pass, eq3_pass;

	if (!buf) {
		if (!quiet)
			fprintf(stderr,
				"zte-nnp-wed-diag: cannot read %s/conservation_check: %s\n",
				root, strerror(errno));
		return 1;
	}
	if (!quiet)
		fputs(buf, stdout);

	eq2_pass = (strstr(buf, "EQ2_CONSERVATION=PASS") != NULL);
	eq3_pass = (strstr(buf, "EQ3_CONSERVATION=PASS") != NULL);
	free(buf);
	return (eq2_pass && eq3_pass) ? 0 : 2;
}

static int run_self_test(void)
{
	char dir_tmpl[] = "/tmp/zte_nnp_wed_diag_selftest.XXXXXX";
	char *dir = mkdtemp(dir_tmpl);
	int rc = 1;

	if (!dir) {
		perror("mkdtemp");
		return 1;
	}

	if (create_mock_node(dir, "status",
		"chip=zx279133\nprofile=mtk-connac3-wifi7-2band(2)\nreorder_en_reg=0x0000003f eco_0x3e_ok=1\n") != 0)
		goto cleanup;
	if (create_mock_node(dir, "mlo_ba_table",
		"reorder_en_reg=0x0000003f eco_0x3e=1 tu_aging=100 hw_sta_bmap=0x00000001\nbaid=0 mlo_shared=1 tid=0 pri_wcid=1025 links=2[1025,2049,0] ssn=128 win_size=256 win_code=5\n") != 0)
		goto cleanup;
	if (create_mock_node(dir, "conservation_check",
		"EQ2_TOKEN_SUM=4096 EQ2_TOKEN_BUDGET=4096 TKPLA_MAX=4096 EQ2_CONSERVATION=PASS\nEQ3_RX_FREE=2688 EQ3_RX_IN_WFDMA=1344 EQ3_RX_IN_PPU_BA=0 EQ3_RX_QUARANTINED=0 EQ3_RX_SUM=4032 EQ3_RX_TOTAL=4032 DRAINING_CHUNKS=0 EQ3_CONSERVATION=PASS\n") != 0)
		goto cleanup;
	if (create_mock_node(dir, "eht_rx_win_clamp", "1\n") != 0)
		goto cleanup;
	if (create_mock_node(dir, "ser_trigger", "l1=0 l05=0 quar_slots=0\n") != 0)
		goto cleanup;

	if (cmd_conservation(dir, true) != 0) {
		rc = 2;
		goto cleanup;
	}
	if (write_node_str(dir, "eht_rx_win_clamp", "0\n") != 0) {
		rc = 3;
		goto cleanup;
	}
	if (write_node_str(dir, "ser_trigger", "L1\n") != 0) {
		rc = 4;
		goto cleanup;
	}

	/* Negative counter-proof: corrupt EQ3 sum -> MUST return exit code 2! */
	if (create_mock_node(dir, "conservation_check",
		"EQ2_CONSERVATION=PASS\nEQ3_RX_SUM=4031 EQ3_RX_TOTAL=4032 EQ3_CONSERVATION=FAIL\n") != 0)
		goto cleanup;

	if (cmd_conservation(dir, true) != 2) {
		fprintf(stderr, "SELF_TEST_FAIL: corrupt EQ3 was not caught\n");
		rc = 5;
		goto cleanup;
	}
	puts("ZTE_NNP_WED_DIAG_SELFTEST_PASS");
	rc = 0;

cleanup:
	unlink_mock_node(dir, "status");
	unlink_mock_node(dir, "mlo_ba_table");
	unlink_mock_node(dir, "conservation_check");
	unlink_mock_node(dir, "eht_rx_win_clamp");
	unlink_mock_node(dir, "ser_trigger");
	rmdir(dir);
	return rc;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [--root <debugfs_dir>] <command> [args]\n"
		"Commands:\n"
		"  status               Show WOE lease, ring, token, MLO & SER counters\n"
		"  mlo_ba_table         Show 0x18000 BA reorder ECO/TU & active MLO BAIDs\n"
		"  conservation_check   Verify EQ2 (TX Token) & EQ3 (4032 RX Slab) invariants\n"
		"  clamp [0|1]          Read or set EHT <= 256 RX BA window clamp\n"
		"  ser <L1|L0.5|GC>     Trigger L1/L0.5 SER recovery or 256 KiB Quarantine GC\n"
		"  --self-test          Run offline positive + negative diagnostic self-test\n",
		prog);
}

int main(int argc, char **argv)
{
	const char *root = DEFAULT_DBG_ROOT;
	int idx = 1;

	if (argc >= 2 && strcmp(argv[1], "--self-test") == 0)
		return run_self_test();

	if (argc >= 3 && strcmp(argv[1], "--root") == 0) {
		root = argv[2];
		idx = 3;
	}
	if (idx >= argc) {
		usage(argv[0]);
		return 1;
	}

	if (strcmp(argv[idx], "status") == 0)
		return cmd_print_node(root, "status");
	if (strcmp(argv[idx], "mlo_ba_table") == 0 ||
	    strcmp(argv[idx], "mlo-ba") == 0)
		return cmd_print_node(root, "mlo_ba_table");
	if (strcmp(argv[idx], "conservation_check") == 0 ||
	    strcmp(argv[idx], "conservation") == 0)
		return cmd_conservation(root, false);
	if (strcmp(argv[idx], "clamp") == 0) {
		if (idx + 1 >= argc)
			return cmd_print_node(root, "eht_rx_win_clamp");
		if (write_node_str(root, "eht_rx_win_clamp", argv[idx + 1]) != 0) {
			perror("write eht_rx_win_clamp");
			return 1;
		}
		return cmd_print_node(root, "eht_rx_win_clamp");
	}
	if (strcmp(argv[idx], "ser") == 0) {
		if (idx + 1 >= argc)
			return cmd_print_node(root, "ser_trigger");
		if (write_node_str(root, "ser_trigger", argv[idx + 1]) != 0) {
			perror("write ser_trigger");
			return 1;
		}
		return cmd_print_node(root, "ser_trigger");
	}

	usage(argv[0]);
	return 1;
}
