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
#define OPS_USAGE_DAY_FILE	OPS_RUN_DIR "/usage.tsv"
#define OPS_USAGE_LAST_FILE	OPS_RUN_DIR "/usage-last.tsv"

/* Per-MAC accumulators for the usage ledger */
#define OPS_MAX_LEDGER_MACS	128U
#define OPS_USAGE_RETAIN_DAYS	60U

int ops_cmd_flow(int argc, char **argv);
int ops_cmd_usage(int argc, char **argv);
int ops_cmd_bundle(int argc, char **argv);

int ops_ensure_dir(void);
int ops_write_file(const char *path, const char *data, size_t len, bool append);

/* Usage sampling / ledger (tmpfs only; no UCI or NPU configuration writes). */
int ops_usage_sample(bool quiet);
int ops_usage_json(struct zc_buf *jb, int days);

#endif /* ZTE_OPS_COMMON_H */
