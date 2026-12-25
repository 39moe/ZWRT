/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZTE_OPS_COMMON_H
#define ZTE_OPS_COMMON_H

#include "zte_core.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <syslog.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define OPS_RUN_DIR		"/tmp/run/zte-ops"
#define OPS_CFG_PATH		"/etc/config/zte_ops"
#define OPS_SQM_PATH		"/etc/config/sqm-npu"
#define OPS_SQM_CTL		"/usr/sbin/sqm-npu-ctl"
#define OPS_PON_CTL		"/usr/sbin/zte-ponctl"
#define OPS_UCI			"/sbin/uci"

#define OPS_USAGE_DAY_FILE	OPS_RUN_DIR "/usage.tsv"
#define OPS_USAGE_LAST_FILE	OPS_RUN_DIR "/usage-last.tsv"
#define OPS_FIBER_FILE		OPS_RUN_DIR "/fiber.tsv"
#define OPS_FIBER_ALERT_FILE	OPS_RUN_DIR "/fiber-alert.tsv"
#define OPS_AUTO_FILE		OPS_RUN_DIR "/auto.tsv"
#define OPS_RULE_BASE_FILE	OPS_RUN_DIR "/rule-base.tsv"

/* Per-MAC accumulators for the usage ledger */
#define OPS_MAX_LEDGER_MACS	128U
#define OPS_USAGE_RETAIN_DAYS	60U

int ops_cmd_flow(int argc, char **argv);
int ops_cmd_usage(int argc, char **argv);
int ops_cmd_fiber(int argc, char **argv);
int ops_cmd_bundle(int argc, char **argv);
int ops_cmd_policy(int argc, char **argv);
int ops_cmd_policy_tick(int argc, char **argv);
int ops_cmd_daemon(int argc, char **argv);

int ops_ensure_dir(void);
uint64_t ops_now(void);
int ops_run(char *const argv[]);
const struct zc_uci_sec *ops_sec_first(const struct zc_uci_doc *doc,
				       const char *type);
const struct zc_uci_sec *ops_sec_named(const struct zc_uci_doc *doc,
				       const char *type, const char *name);
double ops_get_double(const struct zc_uci_sec *sec, const char *key,
		      double defval);
int ops_write_file(const char *path, const char *data, size_t len, bool append);

/* Usage sampling entry points used by the daemon loop. */
int ops_usage_sample(bool quiet);
int ops_fiber_sample(bool quiet);
bool ops_usage_month_bytes(const char *mac, uint64_t *rx, uint64_t *tx);
int ops_usage_json(struct zc_buf *jb, int days);
int ops_fiber_json(struct zc_buf *jb, int history);

#endif /* ZTE_OPS_COMMON_H */
