// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-ip6-mtu - measure the IPv6 path MTU of an uplink and apply it.
 *
 * The MTU the PPPoE setup applies is fixed and measured on one link; where
 * the provider clamps the path, that value is too large, long TCP segments
 * are dropped silently and transfers stall until the retransmission timer
 * fires.  This tool measures the real path MTU (TCP handshake with a
 * reduced MSS, falling back to ICMPv6 echo) and can store the result on
 * the configured logical network interface.
 *
 * Probe endpoints (IPv6 literals), the TCP port and the UCI logical
 * interface to adjust are read from /etc/config/zte_ip6_mtu.  No probe
 * target or interface name is compiled into the binary.
 *
 * Usage:
 *   zte-ip6-mtu status [--iface IF] [--json]
 *   zte-ip6-mtu probe  [--iface IF] [--json]
 *   zte-ip6-mtu apply  [--iface IF] [--value MTU]
 */

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* The PPPoE header costs 8 bytes. pppd's "mtu" option carries the
 * on-wire value including that header, and the kernel derives the netdev
 * MTU from it, so the operator visible number is 8 larger than the MTU
 * the kernel should use for IP. */
#define PPPOE_HDR 8

/* The scan has to reach past the usual 1440 boundary, otherwise a link
 * that really carries more than 1440 looks exactly like one that stops
 * there. The ceiling is the interface MTU minus the TCP and IPv6 headers,
 * so a 1500 byte link is probed up to 1460. */
#define MSS_MIN 1200
#define MSS_STEP 4

#define CFG_PATH "/etc/config/zte_ip6_mtu"
#define MAX_IFNAME 32
#define MAX_TARGETS 4
#define TARGET_LEN 64

struct mtu_cfg {
	char iface[MAX_IFNAME];		/* UCI logical interface, from config */
	unsigned int port;
	unsigned int timeout;
	unsigned int ntargets;
	char targets[MAX_TARGETS][TARGET_LEN];
};

struct probe_result {
	int ifindex;
	char iface[MAX_IFNAME];
	char global_addr[64];
	unsigned int current_mtu;
	unsigned int best_mss;
	unsigned int tcp_mss;
	unsigned int icmp_mss;
	unsigned int kernel_mtu;
	unsigned int uci_mtu;
	const char *method;
	int measured;
};

static void usage(void)
{
	fprintf(stderr,
		"Usage: zte-ip6-mtu <probe|apply|status> [--iface IF] [--value MTU] [--json]\n");
	exit(2);
}

/* Check a netdev or UCI section name against a strict allow-list so it can
 * never be parsed as an option, a path or a shell token. */
static bool name_valid(const char *name)
{
	size_t n;

	if (!name || !*name)
		return false;
	n = strlen(name);
	if (n >= MAX_IFNAME)
		return false;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)name[i];

		if (!(isalnum(c) || c == '.' || c == '_' || c == '-'))
			return false;
	}
	return name[0] != '-';
}

static bool iface_dev_valid(const char *name)
{
	return name_valid(name) && if_nametoindex(name) > 0;
}

/* ------------------------------ config ---------------------------------- */

static char *strip_quotes(char *val)
{
	size_t n = strlen(val);

	if (n >= 2U && ((val[0] == '\'' && val[n - 1] == '\'') ||
			(val[0] == '"' && val[n - 1] == '"'))) {
		val[n - 1] = '\0';
		val++;
	}
	return val;
}

static void parse_option_line(char *line, bool is_list, struct mtu_cfg *c)
{
	char *p = line, *key, *val;

	/* cfg_load() passes the text after "option"/"list", so line starts at
	 * the option key; skipping a token here would discard every setting. */
	while (*p == ' ' || *p == '\t')
		p++;
	if (!*p)
		return;
	key = p;
	while (*p && *p != ' ' && *p != '\t')
		p++;
	if (!*p)
		return;
	*p++ = '\0';
	while (*p == ' ' || *p == '\t')
		p++;
	val = strip_quotes(p);

	if (!strcmp(key, "iface")) {
		snprintf(c->iface, sizeof(c->iface), "%s", val);
	} else if (!strcmp(key, "port")) {
		char *end = NULL;
		unsigned long v = strtoul(val, &end, 10);

		if (end && *end == '\0' && v >= 1U && v <= 65535U)
			c->port = (unsigned int)v;
	} else if (!strcmp(key, "timeout")) {
		char *end = NULL;
		unsigned long v = strtoul(val, &end, 10);

		if (end && *end == '\0' && v >= 1U && v <= 30U)
			c->timeout = (unsigned int)v;
	} else if (is_list && !strcmp(key, "target")) {
		struct in6_addr addr;

		if (c->ntargets >= MAX_TARGETS)
			return;
		if (inet_pton(AF_INET6, val, &addr) != 1)
			return;
		snprintf(c->targets[c->ntargets], TARGET_LEN, "%s", val);
		c->ntargets++;
	}
}

static int cfg_load(struct mtu_cfg *c)
{
	FILE *f;
	char line[512];
	bool in_sec = false;

	memset(c, 0, sizeof(*c));
	c->port = 443;
	c->timeout = 5;

	f = fopen(CFG_PATH, "r");
	if (!f)
		return -1;

	while (fgets(line, sizeof(line), f)) {
		char *p = line, *kw, *end;

		while (*p == ' ' || *p == '\t')
			p++;
		end = p + strlen(p);
		while (end > p && (end[-1] == '\n' || end[-1] == '\r' ||
				   end[-1] == ' ' || end[-1] == '\t'))
			*--end = '\0';
		if (!*p || *p == '#')
			continue;

		kw = p;
		while (*p && *p != ' ' && *p != '\t')
			p++;
		if (*p)
			*p++ = '\0';
		while (*p == ' ' || *p == '\t')
			p++;

		if (!strcmp(kw, "config")) {
			in_sec = !strncmp(p, "zte_ip6_mtu", 11);
			continue;
		}
		if (!in_sec)
			continue;
		if (!strcmp(kw, "option"))
			parse_option_line(p, false, c);
		else if (!strcmp(kw, "list"))
			parse_option_line(p, true, c);
	}
	fclose(f);
	return 0;
}

/* ------------------------------- helpers -------------------------------- */

static int run_cmd(char *const argv[])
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

static int read_int_file(const char *path, int *out)
{
	FILE *f = fopen(path, "r");

	if (!f)
		return -1;
	if (fscanf(f, "%d", out) != 1) {
		fclose(f);
		return -1;
	}
	fclose(f);
	return 0;
}

static int iface_mtu(const char *name, unsigned int *mtu)
{
	char path[128];
	int v;

	snprintf(path, sizeof(path), "/sys/class/net/%s/mtu", name);
	if (read_int_file(path, &v) < 0)
		return -1;
	*mtu = (unsigned int)v;
	return 0;
}

/* Find the interface that carries the default IPv6 route. */
static int find_wan_iface(char *out, size_t outlen)
{
	FILE *f = fopen("/proc/net/ipv6_route", "r");
	char line[512];

	if (!f)
		return -1;

	while (fgets(line, sizeof(line), f)) {
		unsigned long dest_prefix = 0, dest_plen = 0, src_prefix = 0, src_plen = 0;
		unsigned long next_prefix = 0, next_plen = 0;
		unsigned long metric = 0, ref = 0, flags = 0;
		char iface[MAX_IFNAME] = "";

		if (sscanf(line, "%lx %lx %lx %lx %lx %lx %lx %lx %lx %31s",
			   &dest_prefix, &dest_plen, &src_prefix, &src_plen,
			   &next_prefix, &next_plen, &metric, &ref, &flags,
			   iface) < 10)
			continue;
		if (dest_plen != 0)
			continue;
		if (!iface[0] || !strcmp(iface, "lo"))
			continue;
		if (flags & 0x0200)
			continue;

		if (!name_valid(iface))
			continue;
		snprintf(out, outlen, "%s", iface);
		fclose(f);
		return 0;
	}
	fclose(f);
	return -1;
}

/* Read the first global IPv6 address of an interface. */
static int iface_global_addr(const char *name, char *out, size_t outlen)
{
	struct ifaddrs *ifa, *p;
	int found = -1;

	out[0] = '\0';
	if (getifaddrs(&ifa) != 0)
		return -1;

	for (p = ifa; p; p = p->ifa_next) {
		if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET6)
			continue;
		if (strcmp(p->ifa_name, name) != 0)
			continue;
		if (!(p->ifa_flags & IFF_UP))
			continue;
		if (IN6_IS_ADDR_LINKLOCAL(&((struct sockaddr_in6 *)p->ifa_addr)->sin6_addr))
			continue;
		if (inet_ntop(AF_INET6, &((struct sockaddr_in6 *)p->ifa_addr)->sin6_addr,
			      out, (socklen_t)outlen))
			found = 0;
		break;
	}
	freeifaddrs(ifa);
	return found;
}

/* ------------------------------- probes --------------------------------- */

/* Returns 0 when the handshake completes, 1 when it fails, -1 when the
 * socket option itself is rejected (the target cannot be probed at all). */
static int tcp_mss_ok(const char *host, unsigned int port, unsigned int mss,
		      unsigned int timeout)
{
	struct sockaddr_in6 sa;
	struct timeval tv;
	int fd, rc = 1;

	fd = socket(AF_INET6, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;

	memset(&sa, 0, sizeof(sa));
	sa.sin6_family = AF_INET6;
	sa.sin6_port = htons((uint16_t)port);
	if (inet_pton(AF_INET6, host, &sa.sin6_addr) != 1) {
		close(fd);
		return -1;
	}

	tv.tv_sec = (time_t)timeout;
	tv.tv_usec = 0;
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	if (setsockopt(fd, IPPROTO_TCP, TCP_MAXSEG, &mss, sizeof(mss)) < 0) {
		close(fd);
		return -1;
	}
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0)
		rc = 0;
	close(fd);
	return rc;
}

/* Scan the MSS range against the configured targets and report the largest
 * value that still connects. */
static unsigned int tcp_mss_scan(const struct mtu_cfg *c, unsigned int lo,
				 unsigned int hi, unsigned int *found)
{
	unsigned int t;

	for (t = 0; t < c->ntargets; t++) {
		unsigned int mss = lo, best = 0;

		while (mss <= hi) {
			int rc = tcp_mss_ok(c->targets[t], c->port, mss, c->timeout);

			if (rc == 0) {
				best = mss;
				mss += MSS_STEP;
			} else {
				break;
			}
		}
		if (best) {
			*found = best;
			return best;
		}
	}
	return 0;
}

/* ICMPv6 echo of a given payload size towards a configured target, bound to
 * the interface.  No shell is involved: ping is spawned with fork/execvp. */
static int icmp_size_ok(const char *iface, const char *target,
			unsigned int size, unsigned int timeout)
{
	char sizebuf[16], waitbuf[16];
	char *argv[12];
	unsigned int n = 0, wait;

	wait = timeout > 3U ? 3U : (timeout ? timeout : 1U);
	snprintf(sizebuf, sizeof(sizebuf), "%u", size);
	snprintf(waitbuf, sizeof(waitbuf), "%u", wait);

	argv[n++] = (char *)"ping";
	argv[n++] = (char *)"-6";
	argv[n++] = (char *)"-c";
	argv[n++] = (char *)"1";
	argv[n++] = (char *)"-W";
	argv[n++] = waitbuf;
	argv[n++] = (char *)"-s";
	argv[n++] = sizebuf;
	argv[n++] = (char *)"-I";
	argv[n++] = (char *)iface;
	argv[n++] = (char *)target;
	argv[n] = NULL;
	return run_cmd(argv) == 0 ? 0 : -1;
}

static unsigned int icmp_mss_scan(const struct mtu_cfg *c, const char *iface,
				  unsigned int lo, unsigned int hi)
{
	unsigned int t;

	for (t = 0; t < c->ntargets; t++) {
		unsigned int size, best = 0;

		for (size = lo; size <= hi; size += 16) {
			if (icmp_size_ok(iface, c->targets[t], size, c->timeout) != 0)
				break;
			best = size;
		}
		if (best)
			return best;
	}
	return 0;
}

/* ---------------------------- main actions ------------------------------ */

static int run_probe(const struct mtu_cfg *c, struct probe_result *r,
		     bool use_iface_arg)
{
	char iface[MAX_IFNAME] = "";
	unsigned int cur = 0, hi;
	unsigned int tcp_mss = 0, icmp_mss = 0, best_mss = 0;
	const char *method = "link";

	if (use_iface_arg && r->iface[0]) {
		unsigned int test_mtu = 0;

		if (!name_valid(r->iface)) {
			fprintf(stderr, "zte-ip6-mtu: invalid interface name: %s\n",
				r->iface);
			return -1;
		}
		/* The UI passes UCI logical names (e.g. "wan"); accept both a
		 * kernel device and the logical WAN mapped to its kernel device. */
		if (iface_mtu(r->iface, &test_mtu) == 0 && test_mtu > 0U)
			snprintf(iface, sizeof(iface), "%s", r->iface);
		else if (!strcmp(r->iface, c->iface) &&
			 find_wan_iface(iface, sizeof(iface)) == 0)
			;
		else {
			fprintf(stderr, "zte-ip6-mtu: invalid interface name: %s\n",
				r->iface);
			return -1;
		}
	} else if (find_wan_iface(iface, sizeof(iface)) < 0) {
		fprintf(stderr, "zte-ip6-mtu: no IPv6 capable interface found\n");
		return -1;
	}
	snprintf(r->iface, sizeof(r->iface), "%s", iface);

	if (iface_mtu(iface, &cur) < 0) {
		fprintf(stderr, "zte-ip6-mtu: cannot read the MTU of %s\n", iface);
		return -1;
	}
	r->current_mtu = cur;
	(void)iface_global_addr(iface, r->global_addr, sizeof(r->global_addr));
	r->ifindex = (int)if_nametoindex(iface);

	hi = (cur > 40U) ? (cur - 40U) : MSS_MIN;
	if (hi < MSS_MIN)
		hi = MSS_MIN;

	if (c->ntargets == 0U) {
		fprintf(stderr,
			"zte-ip6-mtu: no probe target configured in %s (add list target '...')\n",
			CFG_PATH);
	} else {
		tcp_mss = tcp_mss_scan(c, MSS_MIN, hi, &tcp_mss);
		if (tcp_mss) {
			best_mss = tcp_mss;
			method = "tcp";
		}
		if (!best_mss) {
			unsigned int payload = icmp_mss_scan(c, iface,
							     MSS_MIN - 8U,
							     hi > 40U ? hi - 40U : MSS_MIN - 8U);

			if (payload) {
				icmp_mss = payload + 8U;
				best_mss = icmp_mss;
				method = "icmp";
			}
		}
	}

	if (!best_mss) {
		best_mss = (cur > 40U) ? (cur - 40U) : MSS_MIN;
		method = "link";
		r->measured = 0;
	} else {
		r->measured = 1;
	}

	r->tcp_mss = tcp_mss;
	r->icmp_mss = icmp_mss;
	r->best_mss = best_mss;
	r->method = method;
	r->kernel_mtu = best_mss + 40U;
	r->uci_mtu = r->kernel_mtu + PPPOE_HDR;
	return 0;
}

static void print_result(const struct probe_result *r, int json)
{
	if (json) {
		printf("{\"ok\":true,\"iface\":\"%s\",\"current_mtu\":%u,\"method\":\"%s\","
		       "\"mss\":%u,\"kernel_mtu\":%u,\"uci_mtu\":%u,\"tcp_mss\":%u,"
		       "\"icmp_mss\":%u,\"global_ipv6\":\"%s\",\"measured\":%d}\n",
		       r->iface, r->current_mtu, r->method, r->best_mss, r->kernel_mtu,
		       r->uci_mtu, r->tcp_mss, r->icmp_mss, r->global_addr, r->measured);
	} else {
		printf("iface=%s\n", r->iface);
		printf("current_mtu=%u\n", r->current_mtu);
		printf("method=%s\n", r->method);
		printf("mss=%u\n", r->best_mss);
		printf("kernel_mtu=%u\n", r->kernel_mtu);
		printf("uci_mtu=%u\n", r->uci_mtu);
		printf("tcp_mss=%u\n", r->tcp_mss);
		printf("icmp_mss=%u\n", r->icmp_mss);
		printf("global_ipv6=%s\n", r->global_addr);
		printf("measured=%d\n", r->measured);
	}
}

static int uci_set_mtu(const char *iface, unsigned int value)
{
	char spec[160];
	char *argv_set[] = { (char *)"uci", (char *)"set", spec, NULL };
	char *argv_commit[] = { (char *)"uci", (char *)"commit", (char *)"network", NULL };

	snprintf(spec, sizeof(spec), "network.%s.mtu=%u", iface, value);
	if (run_cmd(argv_set) != 0)
		return -1;
	if (run_cmd(argv_commit) != 0)
		return -1;
	return 0;
}

static int link_restart(const char *iface)
{
	char *argv_down[] = { (char *)"ifdown", (char *)iface, NULL };
	char *argv_up[] = { (char *)"ifup", (char *)iface, NULL };

	(void)run_cmd(argv_down);
	sleep(2);
	return run_cmd(argv_up) == 0 ? 0 : -1;
}

static int run_apply(const struct mtu_cfg *c, struct probe_result *r,
		     unsigned int value, bool have_value)
{
	char iface[MAX_IFNAME];
	unsigned int i;

	/* --iface selects the target logical interface; only fall back to the
	 * configured one when the caller did not pass an explicit interface. */
	if (r->iface[0]) {
		if (!name_valid(r->iface)) {
			fprintf(stderr, "zte-ip6-mtu: invalid interface name\n");
			return -1;
		}
		snprintf(iface, sizeof(iface), "%s", r->iface);
	} else {
		if (!c->iface[0]) {
			fprintf(stderr,
				"zte-ip6-mtu: no logical interface configured in %s\n",
				CFG_PATH);
			return -1;
		}
		if (!name_valid(c->iface)) {
			fprintf(stderr, "zte-ip6-mtu: unsafe configured iface name\n");
			return -1;
		}
		snprintf(iface, sizeof(iface), "%s", c->iface);
	}

	if (!have_value) {
		if (run_probe(c, r, r->iface[0] != '\0') < 0)
			return -1;
		if (!r->measured) {
			fprintf(stderr,
				"zte-ip6-mtu: the path did not answer, so no MTU could be measured.\n"
				"zte-ip6-mtu: refusing to guess, the current MTU stays in place.\n");
			return -1;
		}
		value = r->uci_mtu;
	}

	if (value < 576U || value > 9000U) {
		fprintf(stderr, "zte-ip6-mtu: refusing an out of range MTU: %u\n",
			value);
		return -1;
	}

	if (uci_set_mtu(iface, value) != 0) {
		fprintf(stderr, "zte-ip6-mtu: could not store the MTU\n");
		return -1;
	}

	if (link_restart(iface) != 0)
		fprintf(stderr, "zte-ip6-mtu: the link did not restart cleanly\n");

	for (i = 0; i < 40U; i++) {
		/* A UCI logical interface (e.g. "wan") is not necessarily a
		 * kernel device (e.g. "pppoe-wan"), and that device may come
		 * back only after ifup: resolve it on every poll. */
		char check_iface[MAX_IFNAME];
		unsigned int now = 0;

		sleep(1);
		if (r->iface[0] && iface_mtu(r->iface, &now) == 0 && now > 0U)
			snprintf(check_iface, sizeof(check_iface), "%s", r->iface);
		else if (r->iface[0] && !strcmp(r->iface, c->iface) &&
			 find_wan_iface(check_iface, sizeof(check_iface)) == 0)
			; /* configured logical WAN -> its kernel device */
		else
			snprintf(check_iface, sizeof(check_iface), "%s",
				 r->iface[0] ? r->iface : iface);

		if (iface_mtu(check_iface, &now) == 0 && now > 0U) {
			r->current_mtu = now;
			printf("applied=%u\n", value);
			printf("kernel_mtu=%u\n", now);
			printf("iface=%s\n", check_iface);
			return 0;
		}
	}

	fprintf(stderr, "zte-ip6-mtu: the interface did not come back\n");
	return -1;
}

static int run_status(struct mtu_cfg *c, struct probe_result *r, bool json)
{
	unsigned int cur = 0;

	if (r->iface[0]) {
		if (!iface_dev_valid(r->iface)) {
			fprintf(stderr, "zte-ip6-mtu: invalid interface name: %s\n",
				r->iface);
			return -1;
		}
	} else if (find_wan_iface(r->iface, sizeof(r->iface)) < 0) {
		/* fall back to the configured logical interface name */
		if (c->iface[0] && iface_dev_valid(c->iface))
			snprintf(r->iface, sizeof(r->iface), "%s", c->iface);
	}
	if (r->iface[0])
		(void)iface_mtu(r->iface, &cur);
	r->current_mtu = cur;
	(void)iface_global_addr(r->iface, r->global_addr, sizeof(r->global_addr));

	if (json) {
		printf("{\"ok\":true,\"iface\":\"%s\",\"kernel_mtu\":%u,"
		       "\"global_ipv6\":\"%s\",\"logical_iface\":\"%s\"}\n",
		       r->iface, cur, r->global_addr, c->iface);
		return 0;
	}
	printf("iface=%s\n", r->iface);
	printf("kernel_mtu=%u\n", cur);
	printf("global_ipv6=%s\n", r->global_addr);
	printf("logical_iface=%s\n", c->iface);
	return 0;
}

int main(int argc, char **argv)
{
	struct mtu_cfg cfg;
	struct probe_result r;
	const char *cmd = NULL;
	const char *iface_opt = NULL;
	unsigned int value = 0;
	bool have_value = false;
	bool json = false;
	int i;

	memset(&r, 0, sizeof(r));

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--iface") && i + 1 < argc) {
			iface_opt = argv[++i];
		} else if (!strcmp(argv[i], "--value") && i + 1 < argc) {
			char *end = NULL;
			unsigned long v = strtoul(argv[++i], &end, 10);

			if (!end || *end != '\0' || v > 65535U) {
				fprintf(stderr, "zte-ip6-mtu: invalid --value\n");
				return 2;
			}
			value = (unsigned int)v;
			have_value = true;
		} else if (!strcmp(argv[i], "--json")) {
			json = true;
		} else if (!cmd) {
			cmd = argv[i];
		} else {
			usage();
		}
	}

	if (!cmd)
		usage();
	if (iface_opt) {
		if (!name_valid(iface_opt)) {
			fprintf(stderr, "zte-ip6-mtu: invalid interface name\n");
			return 2;
		}
		snprintf(r.iface, sizeof(r.iface), "%s", iface_opt);
	}

	if (cfg_load(&cfg) != 0) {
		fprintf(stderr, "zte-ip6-mtu: cannot read %s\n", CFG_PATH);
		return 1;
	}

	if (!strcmp(cmd, "status"))
		return run_status(&cfg, &r, json) < 0 ? 1 : 0;

	if (!strcmp(cmd, "probe")) {
		if (run_probe(&cfg, &r, true) < 0)
			return 1;
		print_result(&r, json);
		return 0;
	}

	if (!strcmp(cmd, "apply")) {
		if (run_apply(&cfg, &r, value, have_value) < 0)
			return 1;
		return 0;
	}

	usage();
	return 2;
}
