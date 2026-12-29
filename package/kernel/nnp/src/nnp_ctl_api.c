/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_ctl_api.c — Firmware Relative-Path Validation
 *
 * Enforces FG-W3-004: rejects path traversal (".."), absolute paths ("/"),
 * control/newline injection, and legacy foreign extensions before touching
 * request_firmware().
 */
#include "nnp_ctl_api.h"
#ifdef __KERNEL__
#include <linux/kernel.h>
#include <linux/string.h>
#else
#include <stdio.h>
#include <string.h>
#endif

static bool nnp_ends_with(const char *s, size_t slen, const char *suf)
{
	size_t suflen = strlen(suf);

	if (slen < suflen)
		return false;
	return memcmp(s + slen - suflen, suf, suflen) == 0;
}

int nnp_leg_validate_fw_relpath(const char *relpath, bool is_base_image)
{
	size_t len, i;
	const char *base;
	size_t blen;

	if (!relpath)
		return -EINVAL;
	len = strlen(relpath);
	if (len == 0U || len >= 128U)
		return -EINVAL;
	if (relpath[0] == '/' || relpath[0] == '.')
		return -EINVAL;

	for (i = 0U; i < len; i++) {
		unsigned char c = (unsigned char)relpath[i];
		/* Ban newline, whitespace, shell/debugfs metacharacters */
		if (c <= 0x20U || c >= 0x7fU || c == ';' || c == ':' || c == '\\')
			return -EINVAL;
		if (relpath[i] == '.' && i + 1U < len && relpath[i + 1U] == '.')
			return -EINVAL;
	}

	base = strrchr(relpath, '/');
	base = base ? (base + 1) : relpath;
	blen = strlen(base);
	if (blen == 0U)
		return -EINVAL;

	/* Hard reject legacy / foreign extensions */
	if (nnp_ends_with(base, blen, ".nnp") ||
	    nnp_ends_with(base, blen, ".znp2") ||
	    nnp_ends_with(base, blen, ".znp"))
		return -ENOEXEC;

	if (is_base_image) {
		if (strncmp(base, "fw-", 3U) == 0)
			return -ENOEXEC;
		if (strcmp(base, "nnp.bin") != 0 &&
		    !(blen > 8U && nnp_ends_with(base, blen, "-nnp.bin")))
			return -ENOEXEC;
	} else {
		if (blen <= 4U || !nnp_ends_with(base, blen, ".nnp"))
			return -ENOEXEC;
	}
	return 0;
}
