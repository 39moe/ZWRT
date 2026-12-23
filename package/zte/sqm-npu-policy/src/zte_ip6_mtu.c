/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * zte-ip6-mtu - discover and apply the best IPv6 path MTU.
 *
 * The PPPoE setup used a fixed 1492 for every deployment. That number is
 * only correct on a link that carries a 1500 byte Ethernet frame plus the
 * PPPoE header. Operators behind PPPoA, a bridged uplink or a provider
 * that clamps the path end up with an MTU that is too large, and the
 * symptom is silent: large TCP segments vanish and connections stall
 * until the retransmission timer fires.
 *
 * The probe prefers TCP because ICMPv6 echo is filtered by a large share
 * of upstream networks, which would make an ICMP-only probe report a
 * false boundary.
 *
 * Usage:
 *   zte-ip6-mtu probe  [--iface IF]
 *   zte-ip6-mtu apply  [--iface IF] [--value MTU]
 *   zte-ip6-mtu status [--iface IF]
 *
 * The output is a single line of "key=value" pairs so that the LuCI
 * frontend can parse it without a JSON dependency, plus a machine
 * readable variant behind --json.
 */

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/ip6.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <linux/if.h>
#include <sys/ioctl.h>

/* The PPPoE header costs 8 bytes. pppd's "mtu" option carries the
 * on-wire value including that header, and the kernel derives the netdev
 * MTU from it, so the operator visible number is 8 larger than the MTU
 * the kernel should use for IP. */
#define PPPOE_HDR 8

/*
 * The scan has to reach past the usual 1440 boundary, otherwise a link
 * that really carries more than 1440 looks exactly like one that stops
 * there. The ceiling is the interface MTU minus the TCP and IPv6 headers,
 * so a 1500 byte link is probed up to 1460.
 */
#define MSS_MIN 1200
#define MSS_STEP 4

#define MAX_IFNAME 32
#define MAX_ADDR 64

struct probe_result {
	int ifindex;
	char iface[MAX_IFNAME];
	char global_addr[MAX_ADDR];
	unsigned int current_mtu;
	unsigned int current_link_mtu;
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

	/*
	 * /proc/net/ipv6_route columns:
	 *   dest destlen src srclen next nextrlen metric ref flags dev
	 * A default route has destlen 0. The source scoped routes the
	 * provider hands out carry a prefix length, so those are accepted
	 * as well as a plain default.
	 */
	while (fgets(line, sizeof(line), f)) {
		unsigned long dest_prefix = 0, dest_plen = 0, src_prefix = 0, src_plen = 0;
		unsigned long next_prefix = 0, next_plen = 0;
		unsigned long metric = 0, ref = 0, flags = 0;
		char iface[MAX_IFNAME] = "";

		/* ten columns: dest destlen src srclen next nextrlen
		 * metric ref flags dev */
		if (sscanf(line, "%lx %lx %lx %lx %lx %lx %lx %lx %lx %31s",
			   &dest_prefix, &dest_plen, &src_prefix, &src_plen,
			   &next_prefix, &next_plen, &metric, &ref, &flags,
			   iface) < 10)
			continue;

		if (dest_plen != 0)
			continue;
		if (iface[0] == '\0' || !strcmp(iface, "lo"))
			continue;
		/* an unreachable route carries the reject flag */
		if (flags & 0x0200)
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
		inet_ntop(AF_INET6, &((struct sockaddr_in6 *)p->ifa_addr)->sin6_addr,
			  out, (socklen_t)outlen);
		found = 0;
		break;
	}
	freeifaddrs(ifa);
	return found;
}

/*
 * Open a TCP connection to a public IPv6 endpoint while advertising a
 * specific MSS. When the advertised MSS exceeds what the path can carry
 * the handshake never completes, so the largest MSS that still connects
 * bounds the path MTU.
 */
static int tcp_mss_ok(const char *host, unsigned short port, unsigned int mss)
{
	struct sockaddr_in6 sa;
	int fd, rc = -1;
	struct timeval tv;

	fd = socket(AF_INET6, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;

	memset(&sa, 0, sizeof(sa));
	sa.sin6_family = AF_INET6;
	sa.sin6_port = htons(port);
	if (inet_pton(AF_INET6, host, &sa.sin6_addr) != 1) {
		close(fd);
		return -1;
	}

	tv.tv_sec = 5;
	tv.tv_usec = 0;
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	if (setsockopt(fd, IPPROTO_TCP, TCP_MAXSEG, &mss, sizeof(mss)) < 0) {
		if (getenv("ZTE_IP6_MTU_DEBUG"))
			fprintf(stderr, "zte-ip6-mtu: TCP_MAXSEG(%u) refused: %s\n",
				mss, strerror(errno));
		close(fd);
		return -1;
	}

	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0)
		rc = 0;

	close(fd);
	return rc;
}

/* Scan the MSS range and report the largest value that still connects. */
static unsigned int tcp_mss_scan(unsigned int lo, unsigned int hi, unsigned int *found)
{
	static const char *targets[] = {
		"2409:8c54:870:187:0:ff:b0d9:bb1c",
		"2400:3200::1",
		"2606:4700:4700::1111",
		"240c::6666",
	};
	unsigned int t, best = 0;

	for (t = 0; t < sizeof(targets) / sizeof(targets[0]); t++) {
		unsigned int mss = lo;

		best = 0;
		while (mss <= hi) {
			int rc = tcp_mss_ok(targets[t], 443, mss);

			if (rc == 0) {
				best = mss;
				mss += MSS_STEP;
			} else if (rc < 0) {
				/* the socket option was rejected: stop trying
				 * this target entirely */
				break;
			} else {
				break;
			}
		}
		if (getenv("ZTE_IP6_MTU_DEBUG"))
			fprintf(stderr, "zte-ip6-mtu: target %s best mss %u (ceiling %u)\n",
				targets[t], best, hi);
		if (best) {
			*found = best;
			return best;
		}
	}
	return 0;
}

/*
 * ICMPv6 echo probe towards the next hop, bound to the WAN source
 * address. The default route on this platform is scoped to the provider
 * prefix, so a probe without an explicit source is rejected by the
 * kernel before it ever reaches the wire.
 */
static unsigned int icmp_mtu_scan(const char *iface, const char *src,
				   unsigned int lo, unsigned int hi)
{
	char cmd[512];
	unsigned int size, best = 0;
	char out[256];

	for (size = lo; size <= hi; size += 16) {
		int n;

		if (src && *src)
			snprintf(cmd, sizeof(cmd),
				 "ping -6 -c 1 -W 2 -s %s -I %s 240c::6666 2>&1",
				 src, iface);
		else
			snprintf(cmd, sizeof(cmd),
				 "ping -6 -c 1 -W 2 -I %s 240c::6666 2>&1", iface);

		n = snprintf(out, sizeof(out), "%s", cmd);
		if (n <= 0)
			break;
		if (system(out) != 0)
			break;
		best = size;
	}
	return best;
}

static int run_probe(struct probe_result *r, int want_iface)
{
	char iface[MAX_IFNAME] = "";
	unsigned int cur = 0;
	unsigned int tcp_mss = 0, icmp_mss = 0, best_mss = 0;
	unsigned int hi;
	const char *method = "link";

	if (want_iface && *r->iface)
		snprintf(iface, sizeof(iface), "%s", r->iface);
	else if (find_wan_iface(iface, sizeof(iface)) < 0) {
		fprintf(stderr, "zte-ip6-mtu: no IPv6 capable interface found\n");
		return -1;
	}
	snprintf(r->iface, sizeof(r->iface), "%s", iface);

	if (iface_mtu(iface, &cur) < 0) {
		fprintf(stderr, "zte-ip6-mtu: cannot read the MTU of %s\n", iface);
		return -1;
	}
	r->current_mtu = cur;

	iface_global_addr(iface, r->global_addr, sizeof(r->global_addr));

	/* The path can never carry more than the local link allows. */
	hi = (cur > 40) ? (cur - 40) : MSS_MIN;

	tcp_mss = tcp_mss_scan(MSS_MIN, hi, &tcp_mss);
	if (tcp_mss) {
		best_mss = tcp_mss;
		method = "tcp";
	}

	if (!best_mss) {
		/* ICMP towards the next hop. The payload size that still
		 * arrives implies the MSS. */
		unsigned int payload = icmp_mtu_scan(iface, r->global_addr,
						      MSS_MIN - 8, hi - 40);
		if (payload) {
			icmp_mss = payload + 8;
			best_mss = icmp_mss;
			method = "icmp";
		}
	}

	if (!best_mss) {
		/*
		 * Nothing answered. The link MTU is the only value we can
		 * infer, and it is the value that is already in use, so
		 * reporting it is safe. The caller can tell the difference
		 * through the "link" method and must not treat it as a
		 * measurement.
		 */
		best_mss = (cur > 40) ? (cur - 40) : MSS_MIN;
		method = "link";
		r->measured = 0;
	} else {
		r->measured = 1;
	}

	r->tcp_mss = tcp_mss;
	r->icmp_mss = icmp_mss;
	r->best_mss = best_mss;
	r->method = method;
	r->kernel_mtu = best_mss + 40;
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

static int set_uci_int(const char *section, const char *option, unsigned int value)
{
	char cmd[256];
	int rc;

	snprintf(cmd, sizeof(cmd), "uci set network.%s.%s=%u", section, option, value);
	rc = system(cmd);
	if (rc != 0)
		return -1;
	snprintf(cmd, sizeof(cmd), "uci commit network");
	return system(cmd);
}

static int run_apply(struct probe_result *r, unsigned int value, int have_value)
{
	char cmd[256];
	unsigned int i;

	if (!have_value) {
		if (run_probe(r, 0) < 0)
			return -1;
		if (!r->measured) {
			fprintf(stderr,
				"zte-ip6-mtu: the path did not answer, so no MTU could be measured.\n"
				"zte-ip6-mtu: refusing to guess, the current MTU stays in place.\n");
			return -1;
		}
		value = r->uci_mtu;
	}

	if (value < 576 || value > 9000) {
		fprintf(stderr, "zte-ip6-mtu: refusing an out of range MTU: %u\n", value);
		return -1;
	}

	if (set_uci_int("wan", "mtu", value) < 0) {
		fprintf(stderr, "zte-ip6-mtu: could not store the MTU\n");
		return -1;
	}

	/* Bring the link down and up so pppd picks the value up. */
	snprintf(cmd, sizeof(cmd), "ifdown wan >/dev/null 2>&1; sleep 2; ifup wan >/dev/null 2>&1");
	if (system(cmd) != 0)
		fprintf(stderr, "zte-ip6-mtu: the link did not restart cleanly\n");

	for (i = 0; i < 40; i++) {
		unsigned int now = 0;

		sleep(1);
		if (iface_mtu(r->iface, &now) == 0 && now > 0) {
			r->current_mtu = now;
			printf("applied=%u\n", value);
			printf("kernel_mtu=%u\n", now);
			printf("iface=%s\n", r->iface);
			return 0;
		}
	}

	fprintf(stderr, "zte-ip6-mtu: the interface did not come back\n");
	return -1;
}

static int run_status(struct probe_result *r)
{
	unsigned int cur = 0;
	char addr[MAX_ADDR] = "";

	if (r->iface[0]) {
		iface_mtu(r->iface, &cur);
		iface_global_addr(r->iface, addr, sizeof(addr));
	} else if (find_wan_iface(r->iface, sizeof(r->iface)) == 0) {
		iface_mtu(r->iface, &cur);
		iface_global_addr(r->iface, addr, sizeof(addr));
	}

	r->current_mtu = cur;
	snprintf(r->global_addr, sizeof(r->global_addr), "%s", addr);
	printf("iface=%s\n", r->iface);
	printf("kernel_mtu=%u\n", cur);
	printf("global_ipv6=%s\n", addr);
	return 0;
}

int main(int argc, char **argv)
{
	struct probe_result r;
	const char *cmd = NULL;
	const char *iface_opt = NULL;
	unsigned int value = 0;
	int have_value = 0;
	int json = 0;
	int i;

	memset(&r, 0, sizeof(r));

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--iface") && i + 1 < argc) {
			iface_opt = argv[++i];
		} else if (!strcmp(argv[i], "--value") && i + 1 < argc) {
			value = (unsigned int)atoi(argv[++i]);
			have_value = 1;
		} else if (!strcmp(argv[i], "--json")) {
			json = 1;
		} else if (!cmd) {
			cmd = argv[i];
		} else {
			usage();
		}
	}

	if (!cmd)
		usage();

	if (iface_opt)
		snprintf(r.iface, sizeof(r.iface), "%s", iface_opt);

	if (!strcmp(cmd, "probe")) {
		if (run_probe(&r, 1) < 0)
			return 1;
		print_result(&r, json);
		return 0;
	}
	if (!strcmp(cmd, "apply")) {
		if (run_apply(&r, value, have_value) < 0)
			return 1;
		return 0;
	}
	if (!strcmp(cmd, "status")) {
		run_status(&r);
		return 0;
	}

	usage();
	return 2;
}
