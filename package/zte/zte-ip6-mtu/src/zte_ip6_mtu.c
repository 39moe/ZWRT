// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-ip6-mtu - measure the IPv6 path MTU of an uplink and apply it.
 *
 * The MTU the PPPoE setup applies is fixed and measured on one link; where
 * the provider clamps the path, that value is too large, long TCP segments
 * are dropped silently and transfers stall until the retransmission timer
 * fires.  This tool measures the real path MTU using ICMPv6 echo probes
 * with IPV6_DONTFRAG bound to the uplink interface and stores the result
 * on the configured UCI logical network interface.
 *
 * Probe endpoints (IPv6 literals), the probe timeout and the UCI logical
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
#include <netinet/icmp6.h>
#include <netinet/in.h>
#include <netinet/ip6.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* The PPPoE header costs 8 bytes. pppd's "mtu" option carries the
 * on-wire value including that header, and the kernel derives the netdev
 * MTU from it, so the operator visible number is 8 larger than the MTU
 * the kernel should use for IP. */
#define PPPOE_HDR 8

/* IPv6/ICMPv6 overhead: an ICMPv6 echo with payload P needs P + 48 bytes
 * on the wire (40B IPv6 + 8B ICMPv6).  The largest payload that succeeds
 * therefore corresponds to path MTU = P + 48 and TCP MSS = P + 8. */
#define IPV6_HDR 40U
#define ICMPV6_HDR 8U
#define IPV6_MIN_MTU 1280U
#define MSS_MIN (IPV6_MIN_MTU - IPV6_HDR)
#define PROBE_MAX_SEC 12U
#define LINK_WAIT_MS 18000ULL

#define CFG_PATH "/etc/config/zte_ip6_mtu"
#define MAX_IFNAME 32
#define MAX_TARGETS 4
#define TARGET_LEN 64

struct mtu_cfg {
	char iface[MAX_IFNAME];		/* UCI logical interface, from config */
	unsigned int timeout;
	unsigned int ntargets;
	char targets[MAX_TARGETS][TARGET_LEN];
};

struct probe_result {
	int ifindex;
	char iface[MAX_IFNAME];
	char logical[MAX_IFNAME];
	char global_addr[64];
	unsigned int current_mtu;
	unsigned int best_mss;
	unsigned int tcp_mss;		/* always 0: SYN-only probing removed */
	unsigned int icmp_mss;
	unsigned int kernel_mtu;
	unsigned int pppoe_overhead;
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

/* --------------------------- UCI line parsing ---------------------------- */

#define UCI_TOK_LEN 160

/* Split one UCI line into tokens.  Accepts unquoted, single- and
 * double-quoted values (the writer may emit any of them) and strips the
 * line terminator, so callers never depend on a particular quoting style. */
static int uci_split(char *line, char tok[][UCI_TOK_LEN], int maxtok)
{
	char *p = line;
	int n = 0;

	while (*p && n < maxtok) {
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
			p++;
		if (!*p)
			break;
		if (*p == '#')
			break;
		size_t o = 0;
		char *d = tok[n];

		if (*p == '\'' || *p == '"') {
			char q = *p++;

			while (*p && *p != q) {
				if (o + 1U < UCI_TOK_LEN)
					d[o++] = *p;
				p++;
			}
			if (*p == q)
				p++;
		} else {
			while (*p && *p != ' ' && *p != '\t' && *p != '\r' &&
			       *p != '\n') {
				if (o + 1U < UCI_TOK_LEN)
					d[o++] = *p;
				p++;
			}
		}
		d[o] = '\0';
		n++;
	}
	return n;
}

struct net_iface_info {
	bool found;
	bool defaultroute;
	char proto[32];
};

/* Look up a static `config interface '<name>'` section in
 * /etc/config/network.  Returns 0 when the section exists, 1 otherwise. */
static int network_iface_lookup(const char *name, struct net_iface_info *info)
{
	char line[512];
	bool in_sec = false;
	FILE *f = fopen("/etc/config/network", "r");

	memset(info, 0, sizeof(*info));
	if (!f)
		return 1;
	while (fgets(line, sizeof(line), f)) {
		char tok[8][UCI_TOK_LEN];
		int n = uci_split(line, tok, 8);

		if (n < 2)
			continue;
		if (!strcmp(tok[0], "config")) {
			if (in_sec)
				break;
			if (n >= 3 && !strcmp(tok[1], "interface")) {
				in_sec = !strcmp(tok[2], name);
				if (in_sec)
					info->found = true;
			}
			continue;
		}
		if (!in_sec || strcmp(tok[0], "option") || n < 3)
			continue;
		if (!strcmp(tok[1], "proto")) {
			snprintf(info->proto, sizeof(info->proto), "%.*s",
				 (int)sizeof(info->proto) - 1, tok[2]);
		} else if (!strcmp(tok[1], "defaultroute")) {
			info->defaultroute = !strcmp(tok[2], "1");
		}
	}
	fclose(f);
	return info->found ? 0 : 1;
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

/* Find the interface carrying the lowest-metric default IPv6 route.
 * /proc/net/ipv6_route is sorted by prefix, not by metric, so taking the
 * first default route can pick a backup WAN.  The 128-bit prefix fields
 * must be parsed as strings: 32 hex digits overflow unsigned long. */
static int find_wan_iface(char *out, size_t outlen)
{
	FILE *f = fopen("/proc/net/ipv6_route", "r");
	char line[512], best[MAX_IFNAME] = "";
	unsigned long best_metric = ~0UL;

	if (!f)
		return -1;

	while (fgets(line, sizeof(line), f)) {
		char tok[10][UCI_TOK_LEN];
		int n = uci_split(line, tok, 10);
		unsigned long dest_plen, metric, flags;
		const char *iface;

		if (n < 10)
			continue;
		/* tokens: dest plen src plen gateway metric ref use flags iface */
		dest_plen = strtoul(tok[1], NULL, 16);
		metric = strtoul(tok[5], NULL, 16);
		flags = strtoul(tok[8], NULL, 16);
		iface = tok[9];
		if (dest_plen != 0UL)
			continue;
		if (!iface[0] || !strcmp(iface, "lo"))
			continue;
		if (flags & 0x0200UL)	/* RTF_REJECT */
			continue;
		if (!name_valid(iface))
			continue;
		if (metric < best_metric) {
			best_metric = metric;
			snprintf(best, sizeof(best), "%.*s",
				 (int)sizeof(best) - 1, iface);
		}
	}
	fclose(f);
	if (!best[0])
		return -1;
	snprintf(out, outlen, "%s", best);
	return 0;
}

/* Capture stdout of a fixed-argv command without invoking a shell. */
static int capture_cmd(char *const argv[], char *buf, size_t cap)
{
	int pfd[2];
	pid_t pid;
	size_t total = 0;

	if (pipe(pfd) != 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	if (pid == 0) {
		close(pfd[0]);
		dup2(pfd[1], STDOUT_FILENO);
		close(pfd[1]);
		execv(argv[0], argv);
		_exit(127);
	}
	close(pfd[1]);
	/* Always drain the pipe to EOF so the child never gets SIGPIPE when
	 * its output is larger than our buffer. */
	char scratch[256];

	for (;;) {
		size_t room = (total + 1 < cap) ? (cap - total - 1) : 0;
		ssize_t n = read(pfd[0], room ? buf + total : scratch,
				 room ? room : sizeof(scratch));

		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n == 0)
			break;
		if (room)
			total += (size_t)n;
	}
	close(pfd[0]);
	buf[total] = '\0';
	int status = -1;

	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -1;
	}
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

/* Resolve a UCI logical interface name (e.g. "wan") to its kernel L3 device
 * (e.g. "pppoe-wan") using ifstatus. */
static int resolve_l3_device(const char *logical, char *out, size_t outlen)
{
	char *argv[] = { "/sbin/ifstatus", (char *)logical, NULL };
	char buf[4096];
	const char *p, *s;

	out[0] = '\0';
	if (!name_valid(logical))
		return -1;
	if (capture_cmd(argv, buf, sizeof(buf)) != 0)
		return -1;
	p = strstr(buf, "\"l3_device\"");
	if (!p)
		return -1;
	p = strchr(p, ':');
	if (!p)
		return -1;
	p++;
	while (*p == ' ' || *p == '\t')
		p++;
	if (*p != '"')
		return -1;
	s = p + 1;
	p = strchr(s, '"');
	if (!p || (size_t)(p - s) >= outlen)
		return -1;
	size_t n = (size_t)(p - s);

	memcpy(out, s, n);
	out[n] = '\0';
	return name_valid(out) == true ? 0 : -1;
}

/* PPPoE adds 8 bytes of encapsulation on top of the kernel IP MTU; native
 * IPoE/DHCPv6 links have no such overhead.  Determine it from the UCI
 * interface proto (quote-style independent), falling back to the kernel
 * device name. */
static unsigned int pppoe_overhead(const char *logical, const char *ifname)
{
	struct net_iface_info info;

	if (logical && name_valid(logical) &&
	    network_iface_lookup(logical, &info) == 0)
		return !strcmp(info.proto, "pppoe") ? PPPOE_HDR : 0U;
	if (ifname && !strncmp(ifname, "pppoe-", 6U))
		return PPPOE_HDR;
	return 0U;
}

/* An --iface value must name a UCI logical WAN interface.  Kernel devices
 * (br-lan, pppoe-wan, ...) are rejected explicitly: relying on "uci set"
 * failing is fragile, and a device name that happens to exist as a UCI
 * section would silently change the wrong interface and ifdown it. */
static bool uci_wan_interface(const char *name)
{
	struct net_iface_info info;

	if (!name_valid(name) || !strcmp(name, "lan"))
		return false;
	if (network_iface_lookup(name, &info) != 0)
		return false;
	if (strstr(name, "wan") || info.defaultroute)
		return true;
	return !strcmp(info.proto, "pppoe") || !strcmp(info.proto, "dhcpv6") ||
	       !strcmp(info.proto, "dhcp");
}

/* Map a dynamic IPv6 interface (e.g. "wan_6", or "wan6" on older setups)
 * back to the static UCI logical WAN section it belongs to.  Returns true
 * and writes the static section name to out when one exists. */
static bool normalize_wan_logical(const char *in, char *out, size_t outlen)
{
	char base[MAX_IFNAME];
	size_t n;

	if (!in || !*in || !out || outlen == 0U)
		return false;
	if (uci_wan_interface(in)) {
		snprintf(out, outlen, "%s", in);
		return true;
	}
	n = strlen(in);
	if (n >= 3U && !strcmp(in + n - 2U, "_6") && n - 2U < sizeof(base)) {
		memcpy(base, in, n - 2U);
		base[n - 2U] = '\0';
		if (uci_wan_interface(base)) {
			snprintf(out, outlen, "%s", base);
			return true;
		}
	}
	if (n >= 2U && in[n - 1U] == '6' && n - 1U < sizeof(base)) {
		memcpy(base, in, n - 1U);
		base[n - 1U] = '\0';
		if (uci_wan_interface(base)) {
			snprintf(out, outlen, "%s", base);
			return true;
		}
	}
	return false;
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

#define MAX_ICMP_PAYLOAD 4096U

static uint64_t mono_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static uint16_t icmp6_checksum(const struct in6_addr *src,
			       const struct in6_addr *dst,
			       const uint8_t *pkt, size_t len)
{
	uint32_t sum = 0;

	for (size_t i = 0; i < 16U; i += 2U) {
		sum += ((uint32_t)src->s6_addr[i] << 8) | src->s6_addr[i + 1];
		sum += ((uint32_t)dst->s6_addr[i] << 8) | dst->s6_addr[i + 1];
	}
	sum += (uint32_t)(len & 0xffffU);
	sum += 58U; /* IPPROTO_ICMPV6 */
	for (size_t i = 0; i + 1U < len; i += 2U)
		sum += ((uint32_t)pkt[i] << 8) | pkt[i + 1];
	if (len & 1U)
		sum += (uint32_t)pkt[len - 1U] << 8;
	while (sum >> 16)
		sum = (sum & 0xffffU) + (sum >> 16);
	return (uint16_t)(~sum);
}

/* Send one ICMPv6 echo request with IPV6_DONTFRAG bound to the given
 * interface.  Unlike a SYN-only TCP connect(), this actually emits a
 * payload-sized datagram and therefore detects egress path-MTU limits.
 * An ICMP6_FILTER admits only echo replies and packet-too-big errors, and
 * the receive loop keeps draining until the reply arrives or the caller's
 * monotonic deadline expires, so stray RA/NA/NS traffic cannot make a
 * probe look failed. */
static int icmp_size_ok(const char *iface, const char *target,
			unsigned int payload, unsigned int timeout_ms,
			uint16_t ident)
{
	struct sockaddr_in6 sa, local;
	socklen_t local_len = sizeof(local);
	struct icmp6_filter filt;
	struct icmp6_hdr *ih;
	uint8_t pkt[ICMPV6_HDR + MAX_ICMP_PAYLOAD];
	uint8_t rbuf[ICMPV6_HDR + MAX_ICMP_PAYLOAD + 256U];
	struct pollfd pfd;
	char addrbuf[64];
	uint64_t deadline;
	int fd, on = 1, rc = -1;
	size_t total = ICMPV6_HDR + payload;

	if (payload > MAX_ICMP_PAYLOAD)
		return -1;
	memset(&sa, 0, sizeof(sa));
	sa.sin6_family = AF_INET6;
	if (inet_pton(AF_INET6, target, &sa.sin6_addr) != 1)
		return -1;
	fd = socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6);
	if (fd < 0)
		return -1;
	ICMP6_FILTER_SETBLOCKALL(&filt);
	ICMP6_FILTER_SETPASS(ICMP6_ECHO_REPLY, &filt);
	ICMP6_FILTER_SETPASS(ICMP6_PACKET_TOO_BIG, &filt);
	if (setsockopt(fd, IPPROTO_ICMPV6, ICMP6_FILTER, &filt,
		       sizeof(filt)) < 0 ||
	    setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, iface,
		       (socklen_t)strlen(iface) + 1U) < 0 ||
	    setsockopt(fd, IPPROTO_IPV6, IPV6_DONTFRAG, &on, sizeof(on)) < 0 ||
	    connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		return -1;
	}
	memset(&local, 0, sizeof(local));
	if (getsockname(fd, (struct sockaddr *)&local, &local_len) != 0 ||
	    local.sin6_family != AF_INET6 ||
	    IN6_IS_ADDR_UNSPECIFIED(&local.sin6_addr)) {
		if (iface_global_addr(iface, addrbuf, sizeof(addrbuf)) != 0 ||
		    inet_pton(AF_INET6, addrbuf, &local.sin6_addr) != 1) {
			close(fd);
			return -1;
		}
	}

	memset(pkt, 0, total);
	ih = (struct icmp6_hdr *)pkt;
	ih->icmp6_type = ICMP6_ECHO_REQUEST;
	ih->icmp6_code = 0;
	ih->icmp6_cksum = 0;
	ih->icmp6_id = ident;
	ih->icmp6_seq = htons((uint16_t)((payload & 0xffffU) + 1U));
	for (size_t i = ICMPV6_HDR; i < total; i++)
		pkt[i] = (uint8_t)((i * 31U + payload) & 0xffU);
	ih->icmp6_cksum = htons(icmp6_checksum(&local.sin6_addr, &sa.sin6_addr,
					       pkt, total));
	if (send(fd, pkt, total, 0) < 0) {
		close(fd);
		return -1;
	}

	deadline = mono_ms() + timeout_ms;
	for (;;) {
		uint64_t now = mono_ms();
		ssize_t n;
		struct icmp6_hdr *rh;
		int pr;

		if (now >= deadline)
			break;
		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		pr = poll(&pfd, 1, (int)(deadline - now));
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pr == 0)
			break;
		if (!(pfd.revents & POLLIN)) {
			if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
				break;
			continue;
		}
		n = recv(fd, rbuf, sizeof(rbuf), MSG_DONTWAIT);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN ||
			    errno == EWOULDBLOCK)
				continue;
			break;
		}
		if (n < (ssize_t)ICMPV6_HDR)
			continue;
		rh = (struct icmp6_hdr *)rbuf;
		if (rh->icmp6_type == ICMP6_PACKET_TOO_BIG) {
			if (n < (ssize_t)(ICMPV6_HDR + sizeof(struct ip6_hdr) + ICMPV6_HDR))
				continue;
			const struct ip6_hdr *in6 =
				(const struct ip6_hdr *)(rbuf + ICMPV6_HDR);
			const struct icmp6_hdr *in_ic =
				(const struct icmp6_hdr *)(rbuf + ICMPV6_HDR +
							   sizeof(struct ip6_hdr));
			if (in6->ip6_nxt != IPPROTO_ICMPV6 ||
			    memcmp(&in6->ip6_dst, &sa.sin6_addr,
				   sizeof(sa.sin6_addr)) != 0 ||
			    in_ic->icmp6_type != ICMP6_ECHO_REQUEST ||
			    in_ic->icmp6_id != ident ||
			    in_ic->icmp6_seq != ih->icmp6_seq)
				continue;
			break;	/* path is smaller than this probe */
		}
		if (rh->icmp6_type == ICMP6_ECHO_REPLY &&
		    rh->icmp6_id == ident &&
		    rh->icmp6_seq == ih->icmp6_seq &&
		    icmp6_checksum(&sa.sin6_addr, &local.sin6_addr,
				   rbuf, (size_t)n) == 0) {
			rc = 0;
			break;
		}
	}
	close(fd);
	return rc;
}

/* Binary-search the largest ICMPv6 payload that passes the path without
 * fragmentation.  A single monotonic deadline bounds the whole probe well
 * below the rpcd 30s exec limit. */
static unsigned int icmp_mss_scan(const struct mtu_cfg *c, const char *iface,
				  unsigned int lo, unsigned int hi,
				  uint64_t deadline)
{
	uint16_t ident = (uint16_t)(getpid() & 0xffff);
	unsigned int t;

	for (t = 0; t < c->ntargets; t++) {
		unsigned int low = lo, high = hi, best = 0;

		if (mono_ms() >= deadline)
			break;
		uint64_t left = deadline - mono_ms();
		unsigned int wait = left > 1500U ? 1500U : (unsigned int)left;

		if (!wait)
			break;
		if (icmp_size_ok(iface, c->targets[t], low, wait, ident) != 0)
			continue;
		best = low;
		while (low < high && mono_ms() < deadline) {
			unsigned int mid = low + (high - low + 1U) / 2U;
			uint64_t rem = deadline - mono_ms();
			unsigned int w = rem > 1500U ? 1500U : (unsigned int)rem;

			if (!w)
				break;
			if (icmp_size_ok(iface, c->targets[t], mid, w, ident) == 0) {
				low = mid;
				best = mid;
			} else {
				high = mid - 1U;
			}
		}
		if (best)
			return best + ICMPV6_HDR; /* TCP MSS equivalent */
	}
	return 0;
}

/* ---------------------------- main actions ------------------------------ */

static int run_probe(const struct mtu_cfg *c, struct probe_result *r,
		     bool use_iface_arg)
{
	char iface[MAX_IFNAME] = "";
	char logical[MAX_IFNAME] = "";
	char argname[MAX_IFNAME] = "";
	unsigned int cur = 0, hi, lo;
	unsigned int icmp_mss = 0, best_mss = 0;
	uint64_t deadline;
	uint32_t budget;

	if (use_iface_arg && r->iface[0]) {
		unsigned int test_mtu = 0;

		if (!name_valid(r->iface)) {
			fprintf(stderr, "zte-ip6-mtu: invalid interface name: %s\n",
				r->iface);
			return -1;
		}
		/* The UI can hand over a dynamic IPv6 companion such as
		 * "wan_6"; map it to its static logical WAN section ("wan")
		 * first.  Kernel device names are still accepted as-is. */
		if (normalize_wan_logical(r->iface, argname, sizeof(argname)))
			snprintf(r->iface, sizeof(r->iface), "%s", argname);
		else
			snprintf(argname, sizeof(argname), "%s", r->iface);
		if (resolve_l3_device(argname, iface, sizeof(iface)) == 0) {
			snprintf(logical, sizeof(logical), "%s", argname);
		} else if (iface_mtu(argname, &test_mtu) == 0 && test_mtu > 0U) {
			char wan_dev[MAX_IFNAME] = "";

			snprintf(iface, sizeof(iface), "%s", argname);
			/* Only inherit the configured logical name when the
			 * kernel device actually belongs to it. */
			if (c->iface[0] &&
			    resolve_l3_device(c->iface, wan_dev, sizeof(wan_dev)) == 0 &&
			    !strcmp(wan_dev, iface))
				snprintf(logical, sizeof(logical), "%s", c->iface);
		} else {
			fprintf(stderr, "zte-ip6-mtu: invalid interface name: %s\n",
				argname);
			return -1;
		}
	} else {
		if (find_wan_iface(iface, sizeof(iface)) < 0) {
			fprintf(stderr, "zte-ip6-mtu: no IPv6 capable interface found\n");
			return -1;
		}
		snprintf(logical, sizeof(logical), "%s", c->iface);
	}
	snprintf(r->iface, sizeof(r->iface), "%s", iface);
	snprintf(r->logical, sizeof(r->logical), "%s", logical);

	if (iface_mtu(iface, &cur) < 0) {
		fprintf(stderr, "zte-ip6-mtu: cannot read the MTU of %s\n", iface);
		return -1;
	}
	r->current_mtu = cur;
	(void)iface_global_addr(iface, r->global_addr, sizeof(r->global_addr));
	r->ifindex = (int)if_nametoindex(iface);
	r->pppoe_overhead = pppoe_overhead(logical, iface);

	lo = MSS_MIN > ICMPV6_HDR ? MSS_MIN - ICMPV6_HDR : 1U;
	hi = cur > IPV6_HDR + ICMPV6_HDR ? cur - IPV6_HDR - ICMPV6_HDR : lo;
	if (hi > MAX_ICMP_PAYLOAD)
		hi = MAX_ICMP_PAYLOAD;
	if (hi < lo)
		lo = hi;

	budget = c->timeout > PROBE_MAX_SEC ? PROBE_MAX_SEC : c->timeout;
	deadline = mono_ms() + (uint64_t)budget * 1000ULL;

	if (c->ntargets == 0U) {
		fprintf(stderr,
			"zte-ip6-mtu: no probe target configured in %s (add list target '...')\n",
			CFG_PATH);
	} else if (cur < IPV6_MIN_MTU) {
		fprintf(stderr,
			"zte-ip6-mtu: current MTU %u is below the IPv6 minimum %u\n",
			cur, IPV6_MIN_MTU);
	} else {
		icmp_mss = icmp_mss_scan(c, iface, lo, hi, deadline);
		if (icmp_mss) {
			best_mss = icmp_mss;
			r->method = "icmp";
			r->measured = 1;
		}
	}

	if (!best_mss) {
		best_mss = (cur > IPV6_HDR) ? (cur - IPV6_HDR) : MSS_MIN;
		r->method = "link";
		r->measured = 0;
	}

	r->tcp_mss = 0;
	r->icmp_mss = icmp_mss;
	r->best_mss = best_mss;
	r->kernel_mtu = best_mss + IPV6_HDR;
	r->uci_mtu = r->kernel_mtu + r->pppoe_overhead;
	return 0;
}

static void print_result(const struct probe_result *r, int json)
{
	if (json) {
		printf("{\"ok\":true,\"iface\":\"%s\",\"logical_iface\":\"%s\","
		       "\"current_mtu\":%u,\"method\":\"%s\","
		       "\"mss\":%u,\"kernel_mtu\":%u,\"pppoe_overhead\":%u,"
		       "\"uci_mtu\":%u,\"tcp_mss\":%u,"
		       "\"icmp_mss\":%u,\"global_ipv6\":\"%s\",\"measured\":%d}\n",
		       r->iface, r->logical, r->current_mtu, r->method,
		       r->best_mss, r->kernel_mtu, r->pppoe_overhead, r->uci_mtu,
		       r->tcp_mss, r->icmp_mss, r->global_addr, r->measured);
	} else {
		printf("iface=%s\n", r->iface);
		printf("logical_iface=%s\n", r->logical);
		printf("current_mtu=%u\n", r->current_mtu);
		printf("method=%s\n", r->method);
		printf("mss=%u\n", r->best_mss);
		printf("kernel_mtu=%u\n", r->kernel_mtu);
		printf("pppoe_overhead=%u\n", r->pppoe_overhead);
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
	return run_cmd(argv_up) == 0 ? 0 : -1;
}

static int run_apply(const struct mtu_cfg *c, struct probe_result *r,
		     unsigned int value, bool have_value)
{
	char raw[MAX_IFNAME], iface[MAX_IFNAME];
	unsigned int overhead, min_mtu, expected;
	uint64_t deadline;

	/* --iface selects the target logical interface; only fall back to the
	 * configured one when the caller did not pass an explicit interface. */
	if (r->iface[0]) {
		if (!name_valid(r->iface)) {
			fprintf(stderr, "zte-ip6-mtu: invalid interface name\n");
			return -1;
		}
		snprintf(raw, sizeof(raw), "%s", r->iface);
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
		snprintf(raw, sizeof(raw), "%s", c->iface);
	}

	/* Accept dynamic IPv6 companions (wan_6/wan6) by mapping them to the
	 * static UCI logical WAN section before changing any state. */
	if (!normalize_wan_logical(raw, iface, sizeof(iface)) ||
	    !uci_wan_interface(iface)) {
		fprintf(stderr,
			"zte-ip6-mtu: refusing to change %s: not a UCI logical WAN interface\n",
			raw);
		return -1;
	}
	if (!r->iface[0] || strcmp(r->iface, iface) != 0)
		snprintf(r->iface, sizeof(r->iface), "%s", iface);

	if (!have_value) {
		if (run_probe(c, r, true) < 0)
			return -1;
		if (!r->measured) {
			fprintf(stderr,
				"zte-ip6-mtu: the path did not answer, so no MTU could be measured.\n"
				"zte-ip6-mtu: refusing to guess, the current MTU stays in place.\n");
			return -1;
		}
		value = r->uci_mtu;
	}

	overhead = pppoe_overhead(iface, NULL);
	min_mtu = IPV6_MIN_MTU + overhead;
	if (value < min_mtu || value > 9000U) {
		fprintf(stderr,
			"zte-ip6-mtu: refusing MTU %u: IPv6 needs at least %u%s\n",
			value, min_mtu,
			overhead ? " (1280 kernel MTU + PPPoE overhead)" : "");
		return -1;
	}

	if (uci_set_mtu(iface, value) != 0) {
		fprintf(stderr, "zte-ip6-mtu: could not store the MTU\n");
		return -1;
	}

	expected = value - overhead;
	deadline = mono_ms() + LINK_WAIT_MS;
	if (link_restart(iface) != 0)
		fprintf(stderr, "zte-ip6-mtu: the link did not restart cleanly\n");

	for (;;) {
		/* The UCI logical interface ("wan") is not the kernel device
		 * ("pppoe-wan"); resolve l3_device on every poll until the
		 * restarted link reports the new kernel MTU or the bounded
		 * wait expires (kept well below the rpcd 30s exec limit). */
		char dev[MAX_IFNAME];
		unsigned int now = 0;

		if (resolve_l3_device(iface, dev, sizeof(dev)) == 0 &&
		    iface_mtu(dev, &now) == 0 && now == expected) {
			r->current_mtu = now;
			printf("applied=%u\n", value);
			printf("kernel_mtu=%u\n", now);
			printf("iface=%s\n", dev);
			return 0;
		}
		if (mono_ms() >= deadline)
			break;
		sleep(1);
	}

	fprintf(stderr, "zte-ip6-mtu: the interface did not come back\n");
	return -1;
}

static int run_status(struct mtu_cfg *c, struct probe_result *r, bool json)
{
	unsigned int cur = 0;

	if (r->iface[0]) {
		char want[MAX_IFNAME], dev[MAX_IFNAME];

		if (!name_valid(r->iface)) {
			fprintf(stderr, "zte-ip6-mtu: invalid interface name: %s\n",
				r->iface);
			return -1;
		}
		if (!normalize_wan_logical(r->iface, want, sizeof(want)))
			snprintf(want, sizeof(want), "%s", r->iface);
		if (resolve_l3_device(want, dev, sizeof(dev)) == 0 &&
		    iface_dev_valid(dev)) {
			snprintf(r->iface, sizeof(r->iface), "%s", dev);
		} else if (iface_dev_valid(want)) {
			snprintf(r->iface, sizeof(r->iface), "%s", want);
		} else {
			fprintf(stderr, "zte-ip6-mtu: invalid interface name: %s\n",
				r->iface);
			return -1;
		}
	} else if (find_wan_iface(r->iface, sizeof(r->iface)) < 0) {
		/* fall back to the configured logical interface name */
		if (c->iface[0] && resolve_l3_device(c->iface, r->iface,
						    sizeof(r->iface)) != 0 &&
		    iface_dev_valid(c->iface))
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
