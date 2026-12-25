// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-ops - ZWRT on-device operations toolkit for ZX279133/ZX279132.
 *
 * Subcommands:
 *   flow        NPU acceleration path diagnosis (hardware flow table + conntrack)
 *   usage       hardware-accounted per-client/app traffic ledger
 *   fiber       PON optical health sampling, trend and threshold alerts
 *   bundle      sanitized diagnostics bundle
 *   policy      automatic L7/admission policy loop (observation -> hardware shaper)
 *   policy-tick single policy iteration
 *   daemon      periodic sampler/enforcer (procd service)
 */
#include "ops_common.h"

#include <signal.h>

static void ops_usage_help(void)
{
	fprintf(stderr,
		"Usage: zte-ops <command> [options]\n"
		"  flow   [--json] [--top N] [--filter STR] [--not-offloaded]\n"
		"  usage  [--json] [--days N] | usage sample\n"
		"  fiber  [--json] [--history N] | fiber sample\n"
		"  bundle [--out FILE]\n"
		"  policy [--json] | policy tick | policy-tick [--json]\n"
		"  daemon\n");
}

int ops_ensure_dir(void)
{
	(void)mkdir("/tmp/run", 0755);
	if (mkdir(OPS_RUN_DIR, 0755) != 0 && errno != EEXIST)
		return -1;
	return 0;
}

uint64_t ops_now(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
		return (uint64_t)time(NULL);
	return (uint64_t)ts.tv_sec;
}

/* Simple spawn helpers: fixed argv, no shell.  Returns the exit status. */
int ops_run(char *const argv[])
{
	pid_t pid;
	int status;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		if (!getenv("PATH"))
			setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1);
		execvp(argv[0], argv);
		_exit(127);
	}
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -1;
	}
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	return -1;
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

const struct zc_uci_sec *ops_sec_first(const struct zc_uci_doc *doc,
				       const char *type)
{
	for (const struct zc_uci_sec *s = doc ? doc->secs : NULL; s; s = s->next) {
		if (s->type && !strcmp(s->type, type))
			return s;
	}
	return NULL;
}

const struct zc_uci_sec *ops_sec_named(const struct zc_uci_doc *doc,
				       const char *type, const char *name)
{
	for (const struct zc_uci_sec *s = doc ? doc->secs : NULL; s; s = s->next) {
		if (s->type && !strcmp(s->type, type) &&
		    s->name && !strcmp(s->name, name))
			return s;
	}
	return NULL;
}

double ops_get_double(const struct zc_uci_sec *sec, const char *key,
		      double defval)
{
	const char *s = zc_uci_get(sec, key, NULL);
	char *end = NULL;
	double v;

	if (!s || !*s)
		return defval;
	v = strtod(s, &end);
	if (!end || *end != '\0')
		return defval;
	return v;
}

static volatile sig_atomic_t g_stop;

static void ops_stop(int sig)
{
	(void)sig;
	g_stop = 1;
}

int ops_cmd_daemon(int argc, char **argv)
{
	struct sigaction sa;

	(void)argc;
	(void)argv;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = ops_stop;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	g_stop = 0;
	openlog("zte-ops", LOG_PID, LOG_DAEMON);

	while (!g_stop) {
		struct zc_uci_doc doc;
		unsigned int poll = 20U;
		bool run = true;

		if (zc_uci_load(OPS_CFG_PATH, &doc) == 0) {
			const struct zc_uci_sec *g = ops_sec_first(&doc, "ops");

			run = g ? zc_uci_get_bool(g, "enabled", true) : true;
			poll = zc_uci_get_u32(g, "poll_sec", 20U);
			if (poll < 5U)
				poll = 5U;
			if (poll > 3600U)
				poll = 3600U;
		} else {
			memset(&doc, 0, sizeof(doc));
		}
		ops_ensure_dir();
		if (run) {
			(void)ops_cmd_policy_tick(0, NULL);
			(void)ops_usage_sample(true);
			(void)ops_fiber_sample(true);
		}
		zc_uci_free(&doc);

		for (unsigned int i = 0; i < poll && !g_stop; i++)
			sleep(1);
	}
	closelog();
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
	if (!strcmp(argv[1], "fiber"))
		return ops_cmd_fiber(argc - 1, argv + 1);
	if (!strcmp(argv[1], "bundle"))
		return ops_cmd_bundle(argc - 1, argv + 1);
	if (!strcmp(argv[1], "policy"))
		return ops_cmd_policy(argc - 1, argv + 1);
	if (!strcmp(argv[1], "policy-tick"))
		return ops_cmd_policy_tick(argc - 1, argv + 1);
	if (!strcmp(argv[1], "daemon"))
		return ops_cmd_daemon(argc - 1, argv + 1);

	ops_usage_help();
	return 2;
}
