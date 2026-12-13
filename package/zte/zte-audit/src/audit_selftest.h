/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * audit_selftest.h - deterministic self test for the audit daemon core
 *
 * Shared by "zte-auditd --selftest", the host unit tests in
 * the package self-test build and (optionally) field diagnostics on the router, so
 * the code shipped in the binary is the code that got tested.
 */
#ifndef ZTE_AUDIT_SELFTEST_H
#define ZTE_AUDIT_SELFTEST_H

#include <stdio.h>

/*
 * Run the self test.  workdir must be a writable directory ("/tmp" in the
 * daemon, a mkdtemp() directory in the host tests).  A human readable report
 * is written to out (may be NULL).  Returns 0 when every check passed, -1
 * otherwise.
 */
int zam_selftest_run(const char *workdir, FILE *out);

#endif /* ZTE_AUDIT_SELFTEST_H */
