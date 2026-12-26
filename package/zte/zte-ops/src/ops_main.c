// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-ops - read-only on-device diagnostics for ZX279133/ZX279132.
 *
 * Subcommands:
 *   flow        NPU acceleration path diagnosis (hardware flow table + conntrack)
 *   usage       hardware-accounted per-client traffic ledger (tmpfs, optional sample)
 *   bundle      sanitized diagnostics bundle
 */
#include "ops_common.h"

static void ops_usage_help(void)
{
	fprintf(stderr,
		"Usage: zte-ops <command> [options]\n"
		"  flow   [--json] [--top N] [--filter STR] [--not-offloaded]\n"
		"  usage  [--json] [--days N] | usage sample\n"
		"  bundle [--out FILE]\n");
}

int ops_ensure_dir(void)
{
	(void)mkdir("/tmp/run", 0755);
	if (mkdir(OPS_RUN_DIR, 0755) != 0 && errno != EEXIST)
		return -1;
	return 0;
}

int ops_write_file(const char *path, const char *data, size_t len, bool append)
{
	size_t off = 0;
	int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC |
			      (append ? O_APPEND : O_TRUNC),
		      0600);

	if (fd < 0)
		return -errno;
	while (off < len) {
		ssize_t n = write(fd, data + off, len - off);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			int e = errno;

			close(fd);
			return -e;
		}
		off += (size_t)n;
	}
	if (close(fd) != 0)
		return -errno;
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
		ops_usage_help();
		return argc < 2 ? 2 : 0;
	}
	if (!argv[1][0])
		return 2;
	if (!strcmp(argv[1], "flow"))
		return ops_cmd_flow(argc - 1, argv + 1);
	if (!strcmp(argv[1], "usage"))
		return ops_cmd_usage(argc - 1, argv + 1);
	if (!strcmp(argv[1], "bundle"))
		return ops_cmd_bundle(argc - 1, argv + 1);

	ops_usage_help();
	return 2;
}
