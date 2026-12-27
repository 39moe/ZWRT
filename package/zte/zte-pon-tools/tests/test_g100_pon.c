// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host unit tests for ZTE ZXHN G100 (ZX279132) PON user-space adaptation:
 *   - BUG-G100-PON-01: tag 512 17-byte board barcode + tag 2182 12-char GPON SN
 *   - BUG-G100-PON-02: GN28L96 live I2C probe + EEPROM Soft_TX_DIS clear +
 *                      1,344 B bob_ux3326.bin safely ignored
 *
 * Uses strictly synthetic test vectors (no real device credentials).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "zte_core.h"
#include "zte_pond.h"

typedef int (*zc_i2c_read_fn)(int bus, uint8_t addr, uint8_t reg,
			      uint8_t *out, uint16_t len);
typedef int (*zc_i2c_write_fn)(int bus, uint8_t addr, uint8_t reg, uint8_t val);

void zc_pon_calib_set_i2c_mock(zc_i2c_read_fn rfn, zc_i2c_write_fn wfn);

/* ── Synthetic TAGH0201 builder ─────────────────────────────────────────────── */

struct tag_builder {
	uint8_t buf[512];
	size_t len;
};

static void tb_init(struct tag_builder *tb)
{
	memset(tb, 0, sizeof(*tb));
	memcpy(tb->buf, "TAGH0201", 8);
	tb->len = 20;
}

static void tb_add_str(struct tag_builder *tb, uint16_t tag, const char *val)
{
	uint16_t vlen = (uint16_t)strlen(val);

	assert(tb->len + 6U + vlen <= sizeof(tb->buf));
	tb->buf[tb->len + 0] = (uint8_t)(tag & 0xffU);
	tb->buf[tb->len + 1] = (uint8_t)(tag >> 8);
	tb->buf[tb->len + 2] = (uint8_t)(vlen & 0xffU);
	tb->buf[tb->len + 3] = (uint8_t)(vlen >> 8);
	tb->buf[tb->len + 4] = (uint8_t)(vlen & 0xffU);
	tb->buf[tb->len + 5] = (uint8_t)(vlen >> 8);
	memcpy(tb->buf + tb->len + 6, val, vlen);
	tb->len += 6U + vlen;
}

static void test_bug_g100_pon_01_paramtag(void)
{
	struct tag_builder tb;
	struct zte_factory_info fi;

	/* Case 1: G100 - tag 512 is 17-char barcode, no 2176/2177, tag 2182 is 12-char GPON SN */
	tb_init(&tb);
	tb_add_str(&tb, 512, "01G100TEST0000123");
	tb_add_str(&tb, 2182, "ZTEG12345678");
	memset(&fi, 0, sizeof(fi));
	assert(zte_parse_paramtag_buf(tb.buf, tb.len, &fi) == 0);
	assert(fi.valid);
	assert(strcmp(fi.sn, "ZTEG12345678") == 0);
	assert(strcmp(fi.vendor_id, "ZTEG") == 0);
	assert(strcmp(fi.vssn, "12345678") == 0);

	/* Case 2: F7005MV3 - tag 512 already holds valid 12-char GPON SN; tag 2182 must NOT overwrite */
	tb_init(&tb);
	tb_add_str(&tb, 512, "ZTEG11223344");
	tb_add_str(&tb, 2182, "ZTEG99887766");
	memset(&fi, 0, sizeof(fi));
	assert(zte_parse_paramtag_buf(tb.buf, tb.len, &fi) == 0);
	assert(fi.valid);
	assert(strcmp(fi.sn, "ZTEG11223344") == 0);
	assert(strcmp(fi.vendor_id, "ZTEG") == 0);
	assert(strcmp(fi.vssn, "11223344") == 0);

	/* Case 3: G7615 CU - tag 512 is barcode, valid 2176+2177 must keep priority over tag 2182 */
	tb_init(&tb);
	tb_add_str(&tb, 512, "01G100TEST0000123");
	tb_add_str(&tb, 2176, "ZTEG");
	tb_add_str(&tb, 2177, "AABBCCDD");
	tb_add_str(&tb, 2182, "ZTEG99887766");
	memset(&fi, 0, sizeof(fi));
	assert(zte_parse_paramtag_buf(tb.buf, tb.len, &fi) == 0);
	assert(fi.valid);
	assert(strcmp(fi.sn, "ZTEGAABBCCDD") == 0);
	assert(strcmp(fi.vendor_id, "ZTEG") == 0);
	assert(strcmp(fi.vssn, "AABBCCDD") == 0);
}

/* ── Mock GN28L96 EEPROM I2C state ─────────────────────────────────────────── */

static struct {
	uint8_t page;
	uint8_t reg6e;
	uint8_t a2_60[10];
	int reg6e_writes;
	uint8_t reg6e_write_page;
	uint8_t reg6e_written_val;
} g_bosa;

static void mock_bosa_reset(void)
{
	static const uint8_t sample_a2[10] = {
		0x21, 0x00, 0x80, 0xe8, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66
	};

	memset(&g_bosa, 0, sizeof(g_bosa));
	g_bosa.page = 0xffU; /* start off A2 page to verify explicit switch to 0x00 */
	g_bosa.reg6e = 0x42U; /* BIT(6) Soft_TX_DIS asserted + BIT(1) preserved */
	memcpy(g_bosa.a2_60, sample_a2, sizeof(sample_a2));
}

static int mock_i2c_read(int bus, uint8_t addr, uint8_t reg,
			 uint8_t *out, uint16_t len)
{
	(void)bus;
	if (addr != 0x51U)
		return -ENXIO;

	if (g_bosa.page == 0xffU && reg == 0x80U && len == 7U) {
		memcpy(out, "GN28L96", 7U);
		return 0;
	}
	if (g_bosa.page == 0x81U && reg == 0x89U && len == 1U) {
		out[0] = 0x00U; /* BIT(0) == 0 -> EEPROM self-load mode */
		return 0;
	}
	if (g_bosa.page == 0x00U && reg == 0x6eU && len == 1U) {
		out[0] = g_bosa.reg6e;
		return 0;
	}
	if (g_bosa.page == 0x00U && reg == 0x60U && len == 10U) {
		memcpy(out, g_bosa.a2_60, 10U);
		return 0;
	}
	memset(out, 0, len);
	return 0;
}

static int mock_i2c_write(int bus, uint8_t addr, uint8_t reg, uint8_t val)
{
	(void)bus;
	if (addr != 0x51U)
		return -ENXIO;

	if (reg == 0x7fU) {
		g_bosa.page = val;
		return 0;
	}
	if (reg == 0x6eU) {
		g_bosa.reg6e = val;
		g_bosa.reg6e_writes++;
		g_bosa.reg6e_write_page = g_bosa.page;
		g_bosa.reg6e_written_val = val;
		return 0;
	}
	return 0;
}

static void read_file_all(const char *path, char *buf, size_t sz)
{
	FILE *fp = fopen(path, "r");
	size_t nr;

	assert(fp != NULL);
	nr = fread(buf, 1, sz - 1, fp);
	buf[nr] = '\0';
	fclose(fp);
}

static void test_bug_g100_pon_02_gn28l96_eeprom(void)
{
	char tmpl[] = "/tmp/test-g100-pon-XXXXXX";
	char *root = mkdtemp(tmpl);
	char dir_var[256], dir_run[256], dir_lock[256], dir_mnt[256];
	char ux_path[300], st_path[300];
	char state_buf[1024];
	uint8_t dummy_ux[1344];
	FILE *fp;
	char *argv[] = { "zte-pon-calibrate", "--bus", "0", NULL };

	assert(root != NULL);
	snprintf(dir_var, sizeof(dir_var), "%s/var", root);
	snprintf(dir_run, sizeof(dir_run), "%s/var/run", root);
	snprintf(dir_lock, sizeof(dir_lock), "%s/var/lock", root);
	snprintf(dir_mnt, sizeof(dir_mnt), "%s/mtd3_mock", root);
	assert(mkdir(dir_var, 0755) == 0);
	assert(mkdir(dir_run, 0755) == 0);
	assert(mkdir(dir_lock, 0755) == 0);
	assert(mkdir(dir_mnt, 0755) == 0);

	/* Populate only 1,344 B downstream FTTR bob_ux3326.bin (no 1024/1028 B uplink bin) */
	snprintf(ux_path, sizeof(ux_path), "%s/bob_ux3326.bin", dir_mnt);
	memset(dummy_ux, 0x5a, sizeof(dummy_ux));
	fp = fopen(ux_path, "wb");
	assert(fp != NULL);
	assert(fwrite(dummy_ux, 1, sizeof(dummy_ux), fp) == sizeof(dummy_ux));
	fclose(fp);

	assert(setenv("ZTE_CORE_MOCK_ROOT", root, 1) == 0);
	assert(setenv("ZTE_CALIB_MOCK_DIR", dir_mnt, 1) == 0);
	unsetenv("ZTE_CALIB_MOCK_PARAM_DIR");

	/* Pass 1: mounted dir has only 1,344 B bob_ux3326.bin -> ignored, falls back to live I2C */
	mock_bosa_reset();
	zc_pon_calib_set_i2c_mock(mock_i2c_read, mock_i2c_write);
	assert(zte_pon_calibrate_main(3, argv) == 0);

	assert(g_bosa.page == 0x00U);
	assert(g_bosa.reg6e_writes == 1);
	assert(g_bosa.reg6e_write_page == 0x00U);
	assert(g_bosa.reg6e_written_val == 0x02U);
	assert(g_bosa.reg6e == 0x02U);

	snprintf(st_path, sizeof(st_path), "%s%s", root, ZTE_PON_CALIB_STATE);
	read_file_all(st_path, state_buf, sizeof(state_buf));
	assert(strstr(state_buf, "calib_status=already_calibrated\n") != NULL);
	assert(strstr(state_buf, "calib_chip=GN28L96\n") != NULL);
	assert(strstr(state_buf, "calib_format=eeprom\n") != NULL);
	assert(strstr(state_buf, "calib_a2_60=0x21 0x00 0x80 0xe8 0x11 0x22 0x33 0x44 0x55 0x66\n") != NULL);

	/* Pass 2: nmnts == 0 EEPROM path -> also clears Soft_TX_DIS and writes state */
	unsetenv("ZTE_CALIB_MOCK_DIR");
	mock_bosa_reset();
	assert(zte_pon_calibrate_main(3, argv) == 0);
	assert(g_bosa.page == 0x00U);
	assert(g_bosa.reg6e_writes == 1);
	assert(g_bosa.reg6e == 0x02U);

	read_file_all(st_path, state_buf, sizeof(state_buf));
	assert(strstr(state_buf, "calib_status=already_calibrated\n") != NULL);
	assert(strstr(state_buf, "calib_chip=GN28L96\n") != NULL);
	assert(strstr(state_buf, "calib_format=eeprom\n") != NULL);

	zc_pon_calib_set_i2c_mock(NULL, NULL);
	unsetenv("ZTE_CORE_MOCK_ROOT");

	(void)unlink(st_path);
	(void)unlink(ux_path);
	(void)rmdir(dir_mnt);
	(void)rmdir(dir_lock);
	(void)rmdir(dir_run);
	(void)rmdir(dir_var);
	(void)rmdir(root);
}

static uint32_t test_crc32_le(const uint8_t *buf, size_t len)
{
	uint32_t crc = 0xffffffffU;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)buf[i];
		for (int b = 0; b < 8; b++)
			crc = (crc >> 1) ^ ((crc & 1U) ? 0xedb88320U : 0U);
	}
	return ~crc;
}

static void write_bosa_blob(const char *path, const char *pn7, bool flat_lut,
			    uint16_t base_dac, bool set_ee_a0, bool add_crc)
{
	uint8_t buf[1028];
	FILE *fp;

	memset(buf, 0, sizeof(buf));
	if (pn7 && *pn7)
		memcpy(buf + 0x28, pn7, strlen(pn7) <= 7U ? strlen(pn7) : 7U);
	for (size_t idx = 0; idx < 32U; idx++) {
		uint16_t v = flat_lut ? base_dac : (uint16_t)(base_dac + idx);
		uint8_t hi = (uint8_t)((v >> 8) & 0x0fU);
		if (set_ee_a0 && idx == 23U)
			hi |= 0xa0U;
		buf[0x3c0U + idx * 2U] = hi;
		buf[0x3c0U + idx * 2U + 1U] = (uint8_t)(v & 0xffU);
	}
	if (add_crc) {
		uint32_t crc = test_crc32_le(buf, 1024U);
		buf[1024] = (uint8_t)(crc & 0xffU);
		buf[1025] = (uint8_t)((crc >> 8) & 0xffU);
		buf[1026] = (uint8_t)((crc >> 16) & 0xffU);
		buf[1027] = (uint8_t)((crc >> 24) & 0xffU);
	}
	fp = fopen(path, "wb");
	assert(fp != NULL);
	assert(fwrite(buf, 1, add_crc ? 1028U : 1024U, fp) == (add_crc ? 1028U : 1024U));
	fclose(fp);
}

static void write_pon_mode_uci(const char *root, const char *mode)
{
	char path[300];
	FILE *fp;

	snprintf(path, sizeof(path), "%s/etc/config/pon", root);
	fp = fopen(path, "w");
	assert(fp != NULL);
	fprintf(fp, "config pon 'main'\n\toption mode '%s'\n", mode);
	fclose(fp);
}

static void test_gn28l96_flat_apd_lut_fallback(void)
{
	char tmpl[] = "/tmp/zte-flat-lut-XXXXXX";
	char *root = mkdtemp(tmpl);
	char dir_etc[256], dir_cfg[256], dir_var[256], dir_run[256], dir_lock[256];
	char dir_m0[256], dir_m0_bob[256], dir_m1[256], dir_ovr[256];
	char st_path[300], uci_path[300], p_a[320], p_b[320], p_c[320], p_d[320], p_e[320];
	char state_buf[2048];
	char *argv_cal[] = { "zte-pon-calibrate", "--bus", "0", NULL };

	assert(root != NULL);
	snprintf(dir_etc, sizeof(dir_etc), "%s/etc", root);
	snprintf(dir_cfg, sizeof(dir_cfg), "%s/etc/config", root);
	snprintf(dir_var, sizeof(dir_var), "%s/var", root);
	snprintf(dir_run, sizeof(dir_run), "%s/var/run", root);
	snprintf(dir_lock, sizeof(dir_lock), "%s/var/lock", root);
	snprintf(dir_m0, sizeof(dir_m0), "%s/m0", root);
	snprintf(dir_m0_bob, sizeof(dir_m0_bob), "%s/m0/bob", root);
	snprintf(dir_m1, sizeof(dir_m1), "%s/m1", root);
	snprintf(dir_ovr, sizeof(dir_ovr), "%s/ovr", root);
	assert(mkdir(dir_etc, 0755) == 0);
	assert(mkdir(dir_cfg, 0755) == 0);
	assert(mkdir(dir_var, 0755) == 0);
	assert(mkdir(dir_run, 0755) == 0);
	assert(mkdir(dir_lock, 0755) == 0);
	assert(mkdir(dir_m0, 0755) == 0);
	assert(mkdir(dir_m0_bob, 0755) == 0);
	assert(mkdir(dir_m1, 0755) == 0);
	assert(mkdir(dir_ovr, 0755) == 0);

	assert(setenv("ZTE_CORE_MOCK_ROOT", root, 1) == 0);
	assert(setenv("ZTE_CALIB_MOCK_DIR", dir_m0, 1) == 0);
	unsetenv("ZTE_CALIB_MOCK_PARAM_DIR");
	unsetenv("ZTE_CALIB_OVERRIDE_DIR");
	zc_pon_calib_set_i2c_mock(NULL, NULL);
	snprintf(st_path, sizeof(st_path), "%s%s", root, ZTE_PON_CALIB_STATE);
	snprintf(uci_path, sizeof(uci_path), "%s/etc/config/pon", root);

	/*
	 * Case 1: Real ZTE GN28L97 flat template (0x004a x31 + 0xa04a at 0x3ee)
	 * in bob_GN28L96_epon.bin + calibrated ramp (with 0xa0f5 at 0x3ee) in
	 * bob_GN28L96_gpon.bin -> 10gepon_asym must fall back to gpon.bin.
	 */
	write_pon_mode_uci(root, "10gepon_asym");
	snprintf(p_a, sizeof(p_a), "%s/bob_GN28L96_epon.bin", dir_m0);
	snprintf(p_b, sizeof(p_b), "%s/bob_GN28L96_gpon.bin", dir_m0);
	write_bosa_blob(p_a, "GN28L97", true, 0x004aU, true, true);
	write_bosa_blob(p_b, "GN28L97", false, 0x00ddU, true, true);
	assert(zte_pon_calibrate_main(3, argv_cal) == 0);
	read_file_all(st_path, state_buf, sizeof(state_buf));
	assert(strstr(state_buf, "calib_requested_mode=epon\n") != NULL);
	assert(strstr(state_buf, "bob_GN28L96_gpon.bin") != NULL);
	assert(strstr(state_buf, "calib_mode_fallback=1\n") != NULL);

	/* Case 2: Requesting xgpon picks calibrated gpon.bin directly (no fallback). */
	write_pon_mode_uci(root, "xgpon");
	assert(zte_pon_calibrate_main(3, argv_cal) == 0);
	read_file_all(st_path, state_buf, sizeof(state_buf));
	assert(strstr(state_buf, "calib_requested_mode=gpon\n") != NULL);
	assert(strstr(state_buf, "bob_GN28L96_gpon.bin") != NULL);
	assert(strstr(state_buf, "calib_mode_fallback=0\n") != NULL);
	(void)unlink(p_a);

	/*
	 * Case 3: Generic bobdefault_epon.bin with empty A0h+0x28 PN and flat
	 * 0x004a/0xa04a LUT + calibrated bob_GN28L96_gpon.bin -> falls back.
	 */
	write_pon_mode_uci(root, "10gepon_asym");
	snprintf(p_a, sizeof(p_a), "%s/bobdefault_epon.bin", dir_m0);
	write_bosa_blob(p_a, "", true, 0x004aU, true, false);
	assert(zte_pon_calibrate_main(3, argv_cal) == 0);
	read_file_all(st_path, state_buf, sizeof(state_buf));
	assert(strstr(state_buf, "bob_GN28L96_gpon.bin") != NULL);
	assert(strstr(state_buf, "calib_mode_fallback=1\n") != NULL);

	/*
	 * Case 4: Cross-mount same-mode preference: m0 has flat bobdefault_epon.bin,
	 * m1 has calibrated bob_GN28L96_epon.bin -> prefer m1 same-mode (fallback=0).
	 */
	snprintf(p_c, sizeof(p_c), "%s/bob_GN28L96_epon.bin", dir_m1);
	write_bosa_blob(p_c, "GN28L97", false, 0x0120U, true, true);
	assert(setenv("ZTE_CALIB_MOCK_PARAM_DIR", dir_m1, 1) == 0);
	assert(zte_pon_calibrate_main(3, argv_cal) == 0);
	read_file_all(st_path, state_buf, sizeof(state_buf));
	assert(strstr(state_buf, "calib_part=mock1\n") != NULL);
	assert(strstr(state_buf, "bob_GN28L96_epon.bin") != NULL);
	assert(strstr(state_buf, "calib_mode_fallback=0\n") != NULL);
	unsetenv("ZTE_CALIB_MOCK_PARAM_DIR");
	(void)unlink(p_c);

	/* Case 5: Explicit /etc/zte-pon/bob/ override preserved even if flat. */
	snprintf(p_d, sizeof(p_d), "%s/bob_GN28L96_epon.bin", dir_ovr);
	write_bosa_blob(p_d, "GN28L97", true, 0x004aU, true, true);
	assert(setenv("ZTE_CALIB_OVERRIDE_DIR", dir_ovr, 1) == 0);
	assert(zte_pon_calibrate_main(3, argv_cal) == 0);
	read_file_all(st_path, state_buf, sizeof(state_buf));
	assert(strstr(state_buf, "calib_part=override\n") != NULL);
	assert(strstr(state_buf, "calib_mode_fallback=0\n") != NULL);
	unsetenv("ZTE_CALIB_OVERRIDE_DIR");
	(void)unlink(p_d);
	(void)unlink(p_a);
	(void)unlink(p_b);

	/*
	 * Case 6: GN28L95 safety: real OEM GN28L95 blobs have constant 0x2000 at
	 * 0x3c0..0x3ff; flat check must NOT apply to GN28L95.
	 */
	snprintf(p_a, sizeof(p_a), "%s/bob_GN28L95_epon.bin", dir_m0);
	snprintf(p_b, sizeof(p_b), "%s/bob_GN28L95_gpon.bin", dir_m0);
	write_bosa_blob(p_a, "GN28L95", true, 0x0000U, false, true);
	write_bosa_blob(p_b, "GN28L95", false, 0x0100U, false, true);
	assert(zte_pon_calibrate_main(3, argv_cal) == 0);
	read_file_all(st_path, state_buf, sizeof(state_buf));
	assert(strstr(state_buf, "bob_GN28L95_epon.bin") != NULL);
	assert(strstr(state_buf, "calib_mode_fallback=0\n") != NULL);
	(void)unlink(p_a);
	(void)unlink(p_b);

	/*
	 * Case 7: Single-mount same-mode shadowing: m0 has flat top-level
	 * bob_GN28L96_epon.bin, calibrated bob/bob_GN28L96_epon.bin, and
	 * calibrated bob_GN28L96_gpon.bin -> must pick same-mode bob/epon
	 * (fallback=0), not sibling gpon.
	 */
	snprintf(p_a, sizeof(p_a), "%s/bob_GN28L96_epon.bin", dir_m0);
	snprintf(p_b, sizeof(p_b), "%s/bob_GN28L96_gpon.bin", dir_m0);
	snprintf(p_e, sizeof(p_e), "%s/bob_GN28L96_epon.bin", dir_m0_bob);
	write_bosa_blob(p_a, "GN28L97", true, 0x004aU, true, true);
	write_bosa_blob(p_b, "GN28L97", false, 0x00ddU, true, true);
	write_bosa_blob(p_e, "GN28L97", false, 0x0130U, true, true);
	assert(zte_pon_calibrate_main(3, argv_cal) == 0);
	read_file_all(st_path, state_buf, sizeof(state_buf));
	assert(strstr(state_buf, "bob/bob_GN28L96_epon.bin") != NULL);
	assert(strstr(state_buf, "calib_mode_fallback=0\n") != NULL);
	(void)unlink(p_e);
	(void)unlink(p_b);

	/*
	 * Case 8: Single-mount sibling-mode shadowing: m0 has flat
	 * bob_GN28L96_epon.bin, flat bobdefault_gpon.bin, and calibrated
	 * bob/bob_GN28L96_gpon.bin -> must skip flat bobdefault_gpon.bin
	 * and pick calibrated bob/bob_GN28L96_gpon.bin (fallback=1).
	 */
	snprintf(p_b, sizeof(p_b), "%s/bobdefault_gpon.bin", dir_m0);
	snprintf(p_e, sizeof(p_e), "%s/bob_GN28L96_gpon.bin", dir_m0_bob);
	write_bosa_blob(p_b, "GN28L97", true, 0x004aU, true, false);
	write_bosa_blob(p_e, "GN28L97", false, 0x00ddU, true, true);
	assert(zte_pon_calibrate_main(3, argv_cal) == 0);
	read_file_all(st_path, state_buf, sizeof(state_buf));
	assert(strstr(state_buf, "bob/bob_GN28L96_gpon.bin") != NULL);
	assert(strstr(state_buf, "calib_mode_fallback=1\n") != NULL);
	(void)unlink(p_b);

	/*
	 * Case 9: Corrupt-CRC 1028 B sibling blob must not hijack flat-LUT
	 * fallback: m0 has flat bob_GN28L96_epon.bin, CRC-corrupt non-flat
	 * bob_GN28L96_gpon.bin, and valid bob/bob_GN28L96_gpon.bin -> must
	 * skip the corrupt file and select bob/bob_GN28L96_gpon.bin.
	 */
	snprintf(p_b, sizeof(p_b), "%s/bob_GN28L96_gpon.bin", dir_m0);
	write_bosa_blob(p_b, "GN28L97", false, 0x00ddU, true, true);
	{
		FILE *cfp = fopen(p_b, "r+b");
		uint8_t bad = 0;
		assert(cfp != NULL);
		assert(fseek(cfp, 1027L, SEEK_SET) == 0);
		assert(fread(&bad, 1, 1, cfp) == 1U);
		bad ^= 0xffU;
		assert(fseek(cfp, 1027L, SEEK_SET) == 0);
		assert(fwrite(&bad, 1, 1, cfp) == 1U);
		fclose(cfp);
	}
	assert(zte_pon_calibrate_main(3, argv_cal) == 0);
	read_file_all(st_path, state_buf, sizeof(state_buf));
	assert(strstr(state_buf, "bob/bob_GN28L96_gpon.bin") != NULL);
	assert(strstr(state_buf, "calib_mode_fallback=1\n") != NULL);
	(void)unlink(p_b);
	(void)unlink(p_e);
	(void)unlink(p_a);

	/*
	 * Case 10: Generic untagged calibrated bob.bin fallback when mode-tagged
	 * bobdefault_epon.bin is flat (unknown PN).
	 */
	snprintf(p_a, sizeof(p_a), "%s/bobdefault_epon.bin", dir_m0);
	snprintf(p_b, sizeof(p_b), "%s/bob.bin", dir_m0);
	write_bosa_blob(p_a, "", true, 0x004aU, true, false);
	write_bosa_blob(p_b, "GN28L97", false, 0x00ddU, true, true);
	assert(zte_pon_calibrate_main(3, argv_cal) == 0);
	read_file_all(st_path, state_buf, sizeof(state_buf));
	assert(strstr(state_buf, "/m0/bob.bin\n") != NULL);
	assert(strstr(state_buf, "calib_mode_fallback=1\n") != NULL);

	unsetenv("ZTE_CALIB_MOCK_DIR");
	unsetenv("ZTE_CORE_MOCK_ROOT");
	(void)unlink(p_a);
	(void)unlink(p_b);
	(void)unlink(st_path);
	(void)unlink(uci_path);
	(void)rmdir(dir_ovr);
	(void)rmdir(dir_m1);
	(void)rmdir(dir_m0_bob);
	(void)rmdir(dir_m0);
	(void)rmdir(dir_lock);
	(void)rmdir(dir_run);
	(void)rmdir(dir_var);
	(void)rmdir(dir_cfg);
	(void)rmdir(dir_etc);
	(void)rmdir(root);
}

int main(void)
{
	test_bug_g100_pon_01_paramtag();
	test_bug_g100_pon_02_gn28l96_eeprom();
	test_gn28l96_flat_apd_lut_fallback();
	printf("test_g100_pon: ALL PASS\n");
	return 0;
}
