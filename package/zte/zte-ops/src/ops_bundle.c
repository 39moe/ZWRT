// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-ops bundle: build a sanitized diagnostics archive for support.
 *
 * Collects the state an operator or maintainer needs to debug a device:
 * NPU flow table summary, audit metrics, SQM/NPU shaper status, PON optical
 * status, network tables and the tail of the logs.  Secrets in UCI config
 * copies are masked.  Nothing is uploaded; the archive stays local.
 */
#include "ops_common.h"

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define OPS_BUNDLE_MAX_CMD_OUT	(256U * 1024U)
#define OPS_BUNDLE_MAX_FILE	(128U * 1024U)

struct item {
	const char *name;
	char      **argv;
};

static bool ci_has(const char *hay, const char *needle)
{
	size_t n = strlen(needle);

	if (!n)
		return true;
	for (const char *p = hay; *p; p++)
		if (!strncasecmp(p, needle, n))
			return true;
	return false;
}

static bool secret_key(const char *key)
{
	static const char *const exact[] = {
		"sn",
	};
	static const char *const words[] = {
		"password", "passwd", "passphrase", "psk", "secret", "token",
		"credential", "key", "private_key", "preshared_key", "loid",
		"vssn", "pon_tag", "regid", "xgmac_sn_reg", "registration_id",
	};

	if (!key || !*key)
		return false;
	for (size_t i = 0; i < sizeof(exact) / sizeof(exact[0]); i++)
		if (!strcasecmp(key, exact[i]))
			return true;
	for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++)
		if (ci_has(key, words[i]))
			return true;
	return false;
}

/* Mask the value of sensitive UCI options (option <key> '<value>').
 * Lines are processed in place without a fixed-size copy so arbitrarily
 * long lines are neither truncated nor skipped. */
static void sanitize_config_lines(const char *in, size_t len, struct zc_buf *out)
{
	const char *p = in, *end = in + len;

	while (p < end) {
		const char *nl = memchr(p, '\n', (size_t)(end - p));
		size_t l = nl ? (size_t)(nl - p) : (size_t)(end - p);
		const char *q = p, *qe = p + l;
		bool masked = false;

		while (q < qe && (*q == ' ' || *q == '\t'))
			q++;
		if ((qe - q > 7 && !strncmp(q, "option ", 7)) ||
		    (qe - q > 5 && !strncmp(q, "list ", 5))) {
			const char *ks = q + (q[0] == 'o' ? 7 : 5);
			const char *ke = ks;
			char key[64];
			size_t klen;

			while (ke < qe && *ke != ' ' && *ke != '\t' &&
			       *ke != '\r')
				ke++;
			klen = (size_t)(ke - ks);
			if (klen > 0 && klen < sizeof(key)) {
				memcpy(key, ks, klen);
				key[klen] = '\0';
				if (secret_key(key) && ke < qe) {
					zc_buf_putn(out, p, (size_t)(ke - p));
					zc_buf_puts(out, " '***'\n");
					masked = true;
				}
			}
		}
		if (!masked) {
			zc_buf_putn(out, p, l);
			zc_buf_puts(out, "\n");
		}
		p = nl ? nl + 1 : end;
	}
}

/* Mask credential-bearing assignments in free-form logs (dmesg/logread)
 * and JSON status output (PON status, UCI-style option lines, key=value
 * pairs, HTTP headers and JSON fields).  Covers PON identifiers as well as
 * passwords/tokens; unknown operator secrets are never echoed verbatim. */
static bool log_secret_word(const char *p, size_t rem, size_t *wlen)
{
	static const char *const words[] = {
		"password", "passwd", "passphrase", "psk", "secret",
		"token", "credential", "sysauth_http", "sysauth",
		"ubus_rpc_session", "authorization", "cookie", "api_key",
		"private_key", "preshared_key", "factory_loid_password",
		"factory_regid", "pon_regid", "loid_passwd", "loid_password",
		"fttr_loid_passwd", "fttr_loid_password", "enh_sec_psk",
		"registration_id", "xgmac_sn_reg", "pon_tag", "vssn",
		"regid", "loid", "sn",
	};

	for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
		size_t n = strlen(words[i]);

		if (rem < n || strncasecmp(p, words[i], n) != 0)
			continue;
		/* Require a whole key/token: never mask a prefix of a longer
		 * identifier (e.g. "sn" inside "snmp", "loid" in a word). */
		if (rem > n) {
			unsigned char c = (unsigned char)p[n];

			if (isalnum(c) || c == '_' || c == '-')
				continue;
		}
		*wlen = n;
		return true;
	}
	return false;
}

static bool is_val_delim(char c)
{
	return c == '\0' || c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
	       c == '\'' || c == '"' || c == ',' || c == ';' || c == '}' ||
	       c == ']' || c == '{' || c == '[' || c == '=';
}

static bool is_hdr_secret(const char *p, size_t wlen)
{
	return (wlen == 13 && strncasecmp(p, "authorization", 13) == 0) ||
	       (wlen == 6 && strncasecmp(p, "cookie", 6) == 0);
}

/* logread can emit NUL-separated records; treat both '\n' and '\0' as record
 * boundaries.  Records are scanned in place, so a long single-line JSON
 * document is fully processed instead of being cut at a fixed line buffer. */
static void sanitize_log_lines(const char *in, size_t len, struct zc_buf *out)
{
	const char *p = in, *end = in + len;

	while (p < end) {
		const char *sep = p;
		size_t rl, i = 0, emitted = 0;

		while (sep < end && *sep != '\n' && *sep != '\0')
			sep++;
		rl = (size_t)(sep - p);
		while (i < rl) {
			size_t wlen = 0;
			bool boundary = (i == 0) ||
				!(isalnum((unsigned char)p[i - 1]) ||
				  p[i - 1] == '_');

			if (boundary && log_secret_word(p + i, rl - i, &wlen)) {
				size_t j = i + wlen;
				size_t val_start, val_end;
				bool key_quoted = false;
				char sep_ch = '\0';
				char val_quote = '\0';

				while (j < rl && (p[j] == ' ' || p[j] == '\t'))
					j++;
				if (j < rl && (p[j] == '"' || p[j] == '\'')) {
					key_quoted = (p[j] == '"');
					j++;
				}
				while (j < rl && (p[j] == ' ' || p[j] == '\t'))
					j++;
				if (j < rl && (p[j] == '=' || p[j] == ':')) {
					sep_ch = p[j];
					j++;
				}
				while (j < rl && (p[j] == ' ' || p[j] == '\t'))
					j++;
				if (j < rl && (p[j] == '"' || p[j] == '\'')) {
					val_quote = p[j];
					j++;
				}
				val_start = j;
				if (val_quote != '\0') {
					while (j < rl && p[j] != val_quote) {
						if (p[j] == '\\' && j + 1 < rl)
							j++;
						j++;
					}
				} else if (sep_ch == ':' &&
					   is_hdr_secret(p + i, wlen)) {
					while (j < rl && p[j] != '\r' &&
					       p[j] != '\n' && p[j] != '"' &&
					       p[j] != '\'' && p[j] != ',' &&
					       p[j] != '}' && p[j] != ']')
						j++;
				} else {
					while (j < rl && !is_val_delim(p[j]))
						j++;
				}
				val_end = j;
				if (val_end > val_start) {
					/* Keep the key and its separator/quotes,
					 * replace only the value; quote bare JSON
					 * scalar replacements so JSON stays valid. */
					zc_buf_putn(out, p + emitted,
						    val_start - emitted);
					if (key_quoted && sep_ch == ':' &&
					    val_quote == '\0')
						zc_buf_puts(out, "\"***\"");
					else
						zc_buf_puts(out, "***");
					i = val_end;
					emitted = i;
				} else {
					/* No value to mask: leave the text
					 * untouched and keep scanning. */
					i += wlen;
				}
				continue;
			}
			i++;
		}
		zc_buf_putn(out, p + emitted, rl - emitted);
		zc_buf_puts(out, "\n");
		p = (sep < end) ? sep + 1 : end;
	}
}

static void write_item_raw(const char *dir, const char *name,
			   const char *data, size_t len)
{
	char path[512];

	if (len > OPS_BUNDLE_MAX_CMD_OUT)
		len = OPS_BUNDLE_MAX_CMD_OUT;
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	(void)ops_write_file(path, data, len, false);
}

static void collect_cmd(const char *dir, const char *name, char *const argv[],
			bool sanitize)
{
	static const char no_out[] = "(no output or command unavailable)\n";
	struct zc_buf out;

	/* Never hard-call a tool from another package when it is absent. */
	if (!argv[0] || access(argv[0], X_OK) != 0) {
		write_item_raw(dir, name, no_out, sizeof(no_out) - 1U);
		return;
	}
	memset(&out, 0, sizeof(out));
	(void)zc_exec_capture(argv, &out);
	if (out.data && out.len) {
		if (sanitize) {
			struct zc_buf sb;

			zc_buf_init(&sb, out.len + 64);
			sanitize_log_lines(out.data, out.len, &sb);
			if (!sb.oom && sb.data)
				write_item_raw(dir, name, sb.data, sb.len);
			zc_buf_free(&sb);
		} else {
			write_item_raw(dir, name, out.data, out.len);
		}
	} else {
		write_item_raw(dir, name, no_out, sizeof(no_out) - 1U);
	}
	zc_buf_free(&out);
}

/* Create the archive with 0600 from the very first syscall and atomically
 * rename into place so concurrent runs or partial failures never corrupt or
 * expose an existing archive. */
static int create_private_archive(const char *out_path, const char *tmp)
{
	char tmp_out[512];
	int fd, status = -1;
	pid_t pid;

	if (snprintf(tmp_out, sizeof(tmp_out), "%s.tmp.XXXXXX", out_path) >=
	    (int)sizeof(tmp_out))
		return -1;
	fd = mkstemp(tmp_out);
	if (fd < 0)
		return -1;
	(void)fchmod(fd, 0600);
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	pid = fork();
	if (pid < 0) {
		close(fd);
		(void)unlink(tmp_out);
		return -1;
	}
	if (pid == 0) {
		char *argv[] = { "/bin/tar", "-czf", "-", "-C", (char *)tmp,
				 ".", NULL };

		if (dup2(fd, STDOUT_FILENO) < 0)
			_exit(127);
		close(fd);
		execv(argv[0], argv);
		_exit(127);
	}
	close(fd);
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR) {
			(void)unlink(tmp_out);
			return -1;
		}
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		(void)unlink(tmp_out);
		return -1;
	}
	if (rename(tmp_out, out_path) != 0) {
		(void)unlink(tmp_out);
		return -1;
	}
	return 0;
}

static void collect_file(const char *dir, const char *name, const char *path,
			 bool sanitize)
{
	FILE *f = fopen(path, "rb");
	char *buf;
	size_t rd = 0;
	const size_t cap = OPS_BUNDLE_MAX_FILE;

	if (!f)
		return;
	buf = malloc(cap + 1U);
	if (!buf) {
		fclose(f);
		return;
	}
	/* Read as a stream: /proc files report a zero size and reject lseek(). */
	while (rd < cap) {
		size_t n = fread(buf + rd, 1, cap - rd, f);

		if (n == 0)
			break;
		rd += n;
	}
	fclose(f);
	if (rd == 0) {
		free(buf);
		return;
	}
	if (sanitize) {
		struct zc_buf sb;

		zc_buf_init(&sb, rd + 64);
		sanitize_config_lines(buf, rd, &sb);
		if (!sb.oom && sb.data)
			write_item_raw(dir, name, sb.data, sb.len);
		zc_buf_free(&sb);
	} else {
		write_item_raw(dir, name, buf, rd);
	}
	free(buf);
}

static void rm_rf(const char *path)
{
	struct stat st;

	if (lstat(path, &st) != 0)
		return;
	if (S_ISDIR(st.st_mode)) {
		DIR *d = opendir(path);
		struct dirent *de;

		if (d) {
			while ((de = readdir(d))) {
				char sub[512];

				if (!strcmp(de->d_name, ".") ||
				    !strcmp(de->d_name, ".."))
					continue;
				snprintf(sub, sizeof(sub), "%s/%s", path,
					 de->d_name);
				rm_rf(sub);
			}
			closedir(d);
		}
		(void)rmdir(path);
	} else {
		(void)unlink(path);
	}
}

int ops_cmd_bundle(int argc, char **argv)
{
	const char *out_path = "/tmp/zte-ops-bundle.tar.gz";
	char dir[] = "/tmp/zte-ops-bundle-XXXXXX";
	char *tmp;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--out") && i + 1 < argc)
			out_path = argv[++i];
		else
			return 2;
	}
	/* Private temp dir (0700) and private archive creation (0600). */
	(void)umask(0077);
	tmp = mkdtemp(dir);
	if (!tmp) {
		fprintf(stderr, "zte-ops: mkdtemp failed: %s\n", strerror(errno));
		return 1;
	}

	/* Own read-only collectors */
	{
		char *av1[] = { "/usr/sbin/zte-ops", "flow", "--json", "--top",
				"20", NULL };
		char *av2[] = { "/usr/sbin/zte-ops", "usage", "--json", NULL };

		collect_cmd(tmp, "flow.json", av1, true);
		collect_cmd(tmp, "usage.json", av2, true);
	}
	/* Audit / SQM / NPU / PON (best effort, missing ones are skipped) */
	{
		char *av1[] = { "/bin/ubus", "call", "zte.audit", "status", NULL };
		char *av2[] = { "/bin/ubus", "call", "zte.audit", "metrics", NULL };
		char *av3[] = { "/usr/sbin/sqm-npu-ctl", "status", NULL };
		char *av4[] = { "/usr/sbin/npu-qos", "status", NULL };
		char *av5[] = { "/usr/sbin/zte-ponctl", "status-json", NULL };
		/* --json forces the read-only quick suite: bare invocation would
		 * enable LIVE_TRAFFIC + TOGGLE_TEST (reload sqm-npu, hot-swap the
		 * zfp-sqm microcode under live traffic) and emit non-JSON text. */
		char *av6[] = { "/usr/sbin/zwrt-ppu-selftest", "--json", NULL };
		char *av7[] = { "/bin/dmesg", NULL };
		char *av8[] = { "/sbin/logread", NULL };

		collect_cmd(tmp, "audit-status.json", av1, true);
		collect_cmd(tmp, "audit-metrics.txt", av2, true);
		collect_cmd(tmp, "sqm-status.json", av3, true);
		collect_cmd(tmp, "npu-qos-status.txt", av4, true);
		/* PON status carries sn/xgmac_sn_reg/loid/pon_tag/vssn/regid:
		 * always sanitize it as a single (possibly long) JSON line. */
		collect_cmd(tmp, "pon-status.json", av5, true);
		collect_cmd(tmp, "ppu-selftest.json", av6, false);
		collect_cmd(tmp, "dmesg.txt", av7, true);
		collect_cmd(tmp, "logread.txt", av8, true);
	}
	/* Kernel tables */
	collect_file(tmp, "proc-modules.txt", "/proc/modules", false);
	collect_file(tmp, "proc-net-dev.txt", "/proc/net/dev", false);
	collect_file(tmp, "proc-ipv6-route.txt", "/proc/net/ipv6_route", false);
	collect_file(tmp, "proc-loadavg.txt", "/proc/loadavg", false);
	/* Config copies (secrets masked) */
	collect_file(tmp, "config-zte_audit.txt", "/etc/config/zte_audit", true);
	collect_file(tmp, "config-sqm-npu.txt", "/etc/config/sqm-npu", true);

	/* Archive: created atomically with mode 0600 (umask 0077 above). */
	if (create_private_archive(out_path, tmp) != 0) {
		fprintf(stderr, "zte-ops: tar failed\n");
		rm_rf(tmp);
		return 1;
	}
	rm_rf(tmp);
	printf("bundle=%s\n", out_path);
	return 0;
}
